/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_gateway.h - Item 317: standalone AIR cold/warm byte-to-text
 * gateway (isolated versioned C ABI).
 *
 * This module is a standalone, pure-C byte-to-text boundary over the original
 * LLVM-free semantic decoder in nvmtl_air_decode.{h,c}. It has no runtime
 * caller in the driver, no device/IOKit/Vulkan/LLVM dependency, no subprocess
 * or dynamic-loader fallback, and no environment-variable or system-state
 * access. Callers hand it raw or wrapped AIR bitcode bytes, an expected stage
 * and entry name, and a cache root directory.
 *
 * Supported request subset (deliberately narrow, fail-closed):
 *   - container: raw LLVM bitcode or version-0 wrapper, as accepted by the
 *     existing semantic decoder; input is bounded to 64 MiB;
 *   - stage: compute (NVMTL_AIR_GATEWAY_STAGE_COMPUTE) or fragment
 *     (NVMTL_AIR_GATEWAY_STAGE_FRAGMENT). Vertex input is refused before any
 *     cache hit because the current text frontend cannot compile the emitted
 *     void-return vertex subset (Item 312);
 *   - entry name: bare identifier [A-Za-z_][A-Za-z0-9_]{0,62}; it must match
 *     the decoded function name and the AIR stage metadata;
 *   - module guard: only the lossless text subset demonstrated by Item 312 is
 *     accepted: i32/void/opaque-pointer(addrspace 0 or 1) types, exactly one
 *     defined function with a void return, no non-void return operand, and
 *     one reachable metadata graph of the demonstrated scalar/buffer compute
 *     argument descriptor shapes (buffers are `uint` with exact
 *     air.arg_type_size == 4 and air.arg_type_align_size == 4) or the
 *     demonstrated RT0-only single-render-target empty-arg fragment shape.
 *     Unsupported metadata keys/sizes/alignments/render targets, stages,
 *     widths, names and return operands fail closed with a guard reason. The
 *     text emitter is the existing nvmtl_air_decode_to_text() canonical
 *     subset printer.
 *
 * Cache behavior:
 *   - Distinct namespace: <cache_dir>/air-cache-gateway-v1/<key>.airgw.
 *     Legacy AIR text (.cll, contract a1, cache kind 3) and ISA cache entries
 *     are never read, written or removed.
 *   - Key identity (SHA-256) binds the gateway format/ABI version, decoder
 *     identity (decoder contract version + gateway decoder revision),
 *     options, stage, entry name, exact source length and SHA-256 of the
 *     source bytes. Decoder revision 2 narrows the accepted buffer metadata
 *     to the demonstrated uint 4/4 shape, so revision-1 gateway entries are
 *     unreachable and stale.
 *   - On-disk record reuses the established NVC1 header/checksum encoder and
 *     the same-directory atomic temp-file + rename writer, with a gateway-
 *     private payload kind (NVMTL_AIR_GATEWAY_RECORD_KIND) and a versioned
 *     payload header carrying the same identity plus text length and text
 *     SHA-256. Reads are bounded; every record is checksum- and identity-
 *     validated and its cached text is structurally checked before use.
 *   - A corrupt, truncated, oversized, foreign or stale record is rejected
 *     as a miss (reason reported in diagnostics), removed best-effort, and
 *     regenerated from the source bytes, so accidental corruption or
 *     stale/foreign swaps do not change the returned text. A valid warm
 *     record is returned without invoking the decoder.
 *   - Trusted local cache boundary: records are not authenticated against an
 *     adversarial local writer. Anyone able to write the cache root and
 *     compute a matching key identity, NVC1 checksum, text digest and
 *     canonical-looking text can change a warm result; the gateway's checks
 *     target corruption, torn/truncated/oversized files, foreign/stale
 *     records and malformed cached text, not local cache poisoning.
 *   - Cache I/O failures (missing/unwritable root or namespace, store error)
 *     degrade to a correct cold decode; they do not change the output text.
 *     Write failure cleans up its temporary file through the established
 *     atomic writer.
 *
 * Options: v1 accepts only NVMTL_AIR_GATEWAY_OPTIONS_V1 (0). Options are
 * part of the cache identity; any non-zero value fails closed.
 *
 * ABI versioning: nullarc_air_gateway_abi_version() reports
 * NVMTL_AIR_GATEWAY_ABI_VERSION. Bump the ABI version for any incompatible
 * struct, enum or function change; bump NVMTL_AIR_GATEWAY_DECODER_REVISION
 * when guarded decoder semantics change without a decoder contract bump.
 */
#ifndef NVMTL_AIR_GATEWAY_H
#define NVMTL_AIR_GATEWAY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define NVMTL_AIR_GATEWAY_API __attribute__((visibility("default")))
#else
#define NVMTL_AIR_GATEWAY_API
#endif

#define NVMTL_AIR_GATEWAY_ABI_VERSION      1u
#define NVMTL_AIR_GATEWAY_DECODER_REVISION 2u
/* Composition of decoder contract version 1 with gateway decoder revision 2
 * (revision 2 narrows accepted buffer descriptors to demonstrated uint 4/4). */
#define NVMTL_AIR_GATEWAY_DECODER_ID_V1    0x00010002u

#define NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES  (64u * 1024u * 1024u)
#define NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES   4095u
#define NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME   63u

#define NVMTL_AIR_GATEWAY_OPTIONS_V1       0u

#define NVMTL_AIR_GATEWAY_STAGE_COMPUTE    1u
#define NVMTL_AIR_GATEWAY_STAGE_VERTEX     2u
#define NVMTL_AIR_GATEWAY_STAGE_FRAGMENT   3u

/* Distinct versioned cache namespace and record identity. */
#define NVMTL_AIR_GATEWAY_CACHE_NAMESPACE  "air-cache-gateway-v1"
#define NVMTL_AIR_GATEWAY_CACHE_EXT        ".airgw"
#define NVMTL_AIR_GATEWAY_RECORD_KIND      0x4757u /* "GW", distinct from cache kinds 1..9 */
#define NVMTL_AIR_GATEWAY_PAYLOAD_MAGIC    "AGW1"
#define NVMTL_AIR_GATEWAY_PAYLOAD_VERSION  1u
#define NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES 168u
#define NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES \
    (NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES + NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES)
#define NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES (48u + NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES)

typedef enum {
    NVMTL_AIR_GATEWAY_OK                   =  0,
    NVMTL_AIR_GATEWAY_ERR_ARG              = -1,
    NVMTL_AIR_GATEWAY_ERR_OVERSIZE         = -2,
    NVMTL_AIR_GATEWAY_ERR_CONTAINER        = -3,
    NVMTL_AIR_GATEWAY_ERR_DECODE           = -4,
    NVMTL_AIR_GATEWAY_ERR_GUARD            = -5,
    NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE   = -6,
    NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS = -7,
    NVMTL_AIR_GATEWAY_ERR_NOMEM            = -8,
    NVMTL_AIR_GATEWAY_ERR_INTERNAL         = -9
} nvmtl_air_gateway_status_t;

typedef enum {
    NVMTL_AIR_GATEWAY_SOURCE_NONE = 0,
    NVMTL_AIR_GATEWAY_SOURCE_COLD = 1,
    NVMTL_AIR_GATEWAY_SOURCE_WARM = 2
} nvmtl_air_gateway_source_t;

typedef enum {
    NVMTL_AIR_GATEWAY_GUARD_OK = 0,
    NVMTL_AIR_GATEWAY_GUARD_NAME,
    NVMTL_AIR_GATEWAY_GUARD_STAGE,
    NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH,
    NVMTL_AIR_GATEWAY_GUARD_RETURN,
    NVMTL_AIR_GATEWAY_GUARD_TYPE,
    NVMTL_AIR_GATEWAY_GUARD_FUNCTION,
    NVMTL_AIR_GATEWAY_GUARD_METADATA,
    NVMTL_AIR_GATEWAY_GUARD_STRING
} nvmtl_air_gateway_guard_reason_t;

typedef enum {
    NVMTL_AIR_GATEWAY_CACHE_LOOKUP_DISABLED = 0,
    NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT,
    NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS,
    NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED,
    NVMTL_AIR_GATEWAY_CACHE_LOOKUP_READ_FAILED,
    NVMTL_AIR_GATEWAY_CACHE_LOOKUP_UNAVAILABLE
} nvmtl_air_gateway_cache_lookup_t;

typedef enum {
    NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED = 0,
    NVMTL_AIR_GATEWAY_CACHE_STORE_STORED,
    NVMTL_AIR_GATEWAY_CACHE_STORE_FAILED,
    NVMTL_AIR_GATEWAY_CACHE_STORE_UNAVAILABLE
} nvmtl_air_gateway_cache_store_t;

typedef enum {
    NVMTL_AIR_GATEWAY_CACHE_REASON_NONE = 0,
    NVMTL_AIR_GATEWAY_CACHE_REASON_RECORD_FORMAT,
    NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT,
    NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY,
    NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_HASH,
    NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT
} nvmtl_air_gateway_cache_reason_t;

/*
 * Returned text is owned by the caller and must be released with
 * nullarc_air_gateway_free(). On any failure the result is zeroed.
 */
typedef struct {
    char    *text;          /* NUL-terminated canonical AIR LLVM IR text */
    size_t   text_len;      /* bytes excluding the trailing NUL */
    uint32_t source;        /* NVMTL_AIR_GATEWAY_SOURCE_COLD or _WARM */
    uint32_t stage;
    uint32_t decoder_id;
    uint8_t  source_sha256[32];
    uint8_t  text_sha256[32];
} nvmtl_air_gateway_result_t;

/* Optional structured diagnostics; zeroed on entry and filled on every call. */
typedef struct {
    int32_t  status;              /* nvmtl_air_gateway_status_t */
    uint32_t source;              /* NVMTL_AIR_GATEWAY_SOURCE_* */
    uint32_t cache_lookup;        /* nvmtl_air_gateway_cache_lookup_t */
    uint32_t cache_store;         /* nvmtl_air_gateway_cache_store_t */
    uint32_t cache_reason;        /* nvmtl_air_gateway_cache_reason_t */
    uint32_t guard_reason;        /* nvmtl_air_gateway_guard_reason_t */
    int32_t  decode_status;       /* nvmtl_air_decode_status_t */
    uint32_t decode_block_id;
    uint32_t decode_record_code;
    size_t   decode_byte_offset;
    uint32_t stage;
    uint32_t options;
    uint32_t decoder_id;
    uint8_t  source_sha256[32];
    uint8_t  text_sha256[32];
} nvmtl_air_gateway_diag_t;

/* Versioned ABI entry points; all return values are stable for this version. */
NVMTL_AIR_GATEWAY_API uint32_t nullarc_air_gateway_abi_version(void);
NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_status_str(int status);
NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_guard_reason_str(int reason);
NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_cache_lookup_str(int lookup);
NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_cache_store_str(int store);
NVMTL_AIR_GATEWAY_API const char *nullarc_air_gateway_cache_reason_str(int reason);

/*
 * Convert AIR bytes to the canonical guarded text using the optional on-disk
 * cache rooted at cache_dir. cache_dir == NULL or "" disables caching (cold
 * only). Returns NVMTL_AIR_GATEWAY_OK and a caller-owned result on success.
 * On failure result is zeroed and no cache record is written.
 */
NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_bytes_to_text(
    const uint8_t *air, size_t air_size,
    uint32_t stage, const char *entry_name,
    const char *cache_dir, uint32_t options,
    nvmtl_air_gateway_result_t *result,
    nvmtl_air_gateway_diag_t *diag);

NVMTL_AIR_GATEWAY_API void nullarc_air_gateway_free(nvmtl_air_gateway_result_t *result);

/*
 * Pure cache-key helper: lowercase 64-hex + NUL into out_hex[65]. This hashes
 * the exact request identity (ABI, decoder revision, options, stage, entry,
 * source length and source SHA-256) without validating stage/options support
 * and without performing any I/O. Used by callers/tests to locate or audit a
 * namespace entry. Returns OK or ERR_ARG/ERR_OVERSIZE.
 */
NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_cache_key(
    const uint8_t *air, size_t air_size,
    uint32_t stage, const char *entry_name,
    uint32_t options, char out_hex[65]);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_GATEWAY_H */
