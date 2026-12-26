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
 * Supported AIR semantic records: none yet. Only BLOCKINFO structural records
 * (SETBID=1, BLOCKNAME=2, SETRECORDNAME=3) are accepted. Any record in any
 * other block (including MODULE_BLOCK/TYPE/CONSTANTS/FUNCTION/METADATA) and
 * any unknown BLOCKINFO record returns NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD
 * with the exact block id and record code. This is intentional fail-closed
 * rejection, not a semantic decoder.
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
    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD = -17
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

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_DECODE_H */
