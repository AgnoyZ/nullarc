/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_gateway.h - Item 317/318: standalone and production-wired AIR
 * cold/warm byte-to-text gateway (isolated versioned C ABI).
 *
 * This module is a standalone, pure-C byte-to-text boundary over the original
 * LLVM-free semantic decoder in nvmtl_air_decode.{h,c}. It has no LLVM,
 * Vulkan, IOKit, Metal, device, environment-variable, subprocess or dynamic
 * loader dependency. Callers hand it raw or wrapped AIR bitcode bytes, an
 * expected stage and entry name, and a cache root directory.
 *
 * Supported request subset (deliberately narrow, fail-closed):
 *   - container: raw LLVM bitcode or version-0 wrapper, as accepted by the
 *     existing semantic decoder; input is bounded to 64 MiB;
 *   - compute (NVMTL_AIR_GATEWAY_STAGE_COMPUTE): the existing Item 312 2C
 *     guarded subset, decoded through nvmtl_air_decode_semantic() (unchanged
 *     default decoder interface): i32/void/opaque-pointer(addrspace 0 or 1)
 *     types, one defined void-return function, one reachable metadata graph of
 *     demonstrated scalar/buffer compute descriptors with uint 4/4 buffers;
 *   - vertex (NVMTL_AIR_GATEWAY_STAGE_VERTEX) and fragment
 *     (NVMTL_AIR_GATEWAY_STAGE_FRAGMENT): the constant VS/PS shapes proven
 *     through the Item 316 real Mesa frontend, plus (Item 326) the guarded
 *     vertex-buffer VS, decoded through nvmtl_air_decode_semantic_ex() with
 *     NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR (and, on the vertex retry path,
 *     NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO):
 *       * constant shapes: one defined function returning a `<4 x float>`
 *         constant vector (aggregate/data/zeroinitializer) from a single basic
 *         block; vertex has no arguments and one output leaf
 *         `{!"air.arg_type_name", !"float4", !"air.position"}`; fragment has
 *         either no arguments or one `ptr addrspace(1)` float4 buffer arg and
 *         one RT0 output leaf;
 *       * Item 326 vertex-buffer VS: `define <4 x float> @entry(ptr
 *         addrspace(1) %0, i32 %1)` with exactly `zext i32 %1 to i64`,
 *         `getelementptr inbounds <4 x float>, ptr addrspace(1) %0, i64`,
 *         `load <4 x float>, ..., align 16` and `ret` of the loaded value;
 *         inputs are one canonical 16-operand `air.buffer` descriptor
 *         (air.read, address_space 1, 16/16, float4, Metal location 0..30) and
 *         the 6-operand `air.vertex_id` descriptor (`uint`). This shape emits
 *         `vertex_id`-indexed clip-space positions; it is still a hand-authored
 *         AIR-text subset, not a general compiler;
 *       * types restricted to void, i32, (vertex-buffer VS) i64, f32,
 *         `<4 x float>`, opaque pointer(addrspace 1 for the buffer) and
 *         function; constants restricted to i32, f32 and `<4 x float>`
 *         vector/zeroinitializer; all metadata records must belong to the
 *         reachable graph.
 *   - compute BUFFER_OPS (Item 323): !air.kernel single-block void kernel with
 *     exact uint 4/4 buffer descriptors (read/write/read_write), at most one
 *     thread_position_in_grid descriptor, CAST/GEP/LOAD/ADD/STORE instructions
 *     with load+store, every declared buffer accessed and GEP indices proven to
 *     come from a 32->64 cast of thread_position_in_grid; decoded via the Item
 *     319 NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS opt-in. The guarded summary
 *     records buffer/scalar bindings, access and thread-extent flags for the
 *     strict compile/NVSC capture path.
 *     Other stages, return types (including the old synthetic void-return
 *     fragment), widths, vectors, constants, descriptors, render targets,
 *     names and metadata keys fail closed with a guard reason. The text emitter
 *     is the existing nvmtl_air_decode_to_text() canonical subset printer.
 *
 * Auto (source-identity) mode:
 *   nullarc_air_gateway_bytes_to_text_auto() discovers the stage and entry from
 *   the decoded module (or validates caller-supplied expected values) without
 *   requiring the caller to know them in advance, which is what the production
 *   NVMTLLibraryLoad.m extraction/lazy paths need. Its cache key is bound to
 *   the gateway ABI/decoder identity, options, exact source length and source
 *   SHA-256; the payload still stores and validates the concrete stage and
 *   entry name plus the full text digest/format. A valid warm record is
 *   returned without invoking the decoder (full cold/warm decode bypass).
 *
 * Cache behavior:
 *   - Distinct namespace: <cache_dir>/air-cache-gateway-v3/<key>.airgw.
 *     Legacy AIR text (.cll, contract a1, cache kind 3), the Item 317 v1 and
 *     Item 318 v2 gateway namespaces and ISA cache entries are never read,
 *     written or removed.
 *   - Key identity (SHA-256): gateway ABI version 3, decoder identity (decoder
 *     contract version 1 + gateway decoder revision 4, 0x00010004), options,
 *     stage, entry name (keyed mode), exact source length and source bytes
 *     SHA-256 (and no stage/entry in auto mode; stored in the payload). The
 *     decoder revision bump makes v1/v2 revision entries unreachable and stale
 *     without touching them.
 *   - On-disk record reuses the established NVC1 header/checksum encoder and
 *     the same-directory atomic temp-file + rename writer, with a gateway-
 *     private payload kind (NVMTL_AIR_GATEWAY_RECORD_KIND 0x4759), payload
 *     magic "AGW3", version 3, the fixed 512-byte header carrying ABI/decoder/
 *     stage/options/source length/source SHA-256/text length/text SHA-256/
 *     NUL-padded entry plus the guarded compute summary (offset 168, 320 B)
 *     and canonical text. Reads are bounded; every record is checksum- and
 *     identity-validated, summary-validated and its cached text is structurally
 *     checked before use.
 *   - A corrupt, truncated, oversized, foreign or stale record is rejected as
 *     a miss (reason reported in diagnostics), removed best-effort, and
 *     regenerated from the source bytes. Trusted local cache boundary: records
 *     are integrity checks, not authentication; a writer able to write the
 *     cache root can forge a matching record.
 *   - Cache I/O failures degrade to a correct cold decode; they do not change
 *     the output text and rejected input never creates the namespace.
 *
 * Options: only NVMTL_AIR_GATEWAY_OPTIONS_V1 (0) is accepted; options are part
 * of the cache identity; non-zero values fail closed.
 *
 * ABI versioning: nullarc_air_gateway_abi_version() reports
 * NVMTL_AIR_GATEWAY_ABI_VERSION (3). Track G20-B extends the graphics decode
 * and guard surface without changing the ABI version, decoder revision,
 * payload identity or cache namespace: multi-definition modules (a static
 * initializer at definition index 0 with the named entry at index 1, plus
 * bounded pure helper definitions) and vertex static-init/scalable-CFG modules
 * decode, resolve the requested entry by name across all definitions and emit
 * canonical text. Missing/duplicate entry names and out-of-range entry indices
 * fail closed. Existing single-definition inputs keep identical text and cache
 * records. Version 2 added constant VS/PS via the
 * Item 316 FLOAT_VECTOR decoder opt-in, the auto source-identity entry point,
 * the entry_name result field and the isolated v2 cache namespace/identity.
 * Version 3 (Item 323) adds the guarded compute BUFFER_OPS uint buffer
 * read/add/write subset (Item 319 decoder opt-in), the structured compute
 * summary carried in the result/payload (vertex/fragment/classic unchanged as
 * before) and the isolated v3 cache namespace/identity. Item 326 extends the
 * already-versioned vertex subset with the guarded float4 vertex-buffer VS
 * without changing the ABI version, decoder revision, payload magic/version or
 * cache namespace identity (all previously accepted source bytes keep the same
 * canonical text and all previously rejected inputs stay rejected; the new
 * source bytes have distinct source SHA-256 cache keys).
 * Result text is caller-owned and released with nullarc_air_gateway_free().
 */
#ifndef NVMTL_AIR_GATEWAY_H
#define NVMTL_AIR_GATEWAY_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_nir_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define NVMTL_AIR_GATEWAY_API __attribute__((visibility("default")))
#else
#define NVMTL_AIR_GATEWAY_API
#endif

#define NVMTL_AIR_GATEWAY_ABI_VERSION      3u
#define NVMTL_AIR_GATEWAY_DECODER_REVISION 4u
/* Historical identities retained so audits and migration tests can prove old
 * namespaces/entries are stale and unreachable. */
#define NVMTL_AIR_GATEWAY_DECODER_ID_V1    0x00010002u
#define NVMTL_AIR_GATEWAY_DECODER_ID_V2    0x00010003u
/* Composition of decoder contract version 1 with gateway decoder revision 4. */
#define NVMTL_AIR_GATEWAY_DECODER_ID_V3    0x00010004u

#define NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES  (64u * 1024u * 1024u)
/* Track G20-D2: specialized QuartzCore compositor fragment text (entry +
 * reachable helper definitions + metadata) reaches ~56 KiB; keep bounded
 * headroom for richer multi-feature specializations. */
#define NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES   131071u
#define NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME   63u

#define NVMTL_AIR_GATEWAY_OPTIONS_V1       0u
#define NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI 0x100u
#define NVMTL_AIR_GATEWAY_OPTION_TEX_CALL           0x200u
#define NVMTL_AIR_GATEWAY_OPTIONS_KNOWN (NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI | NVMTL_AIR_GATEWAY_OPTION_TEX_CALL)

#define NVMTL_AIR_GATEWAY_STAGE_COMPUTE    1u
#define NVMTL_AIR_GATEWAY_STAGE_VERTEX     2u
#define NVMTL_AIR_GATEWAY_STAGE_FRAGMENT   3u

/* Distinct versioned cache namespace and record identity. */
#define NVMTL_AIR_GATEWAY_CACHE_NAMESPACE  "air-cache-gateway-v3"
#define NVMTL_AIR_GATEWAY_CACHE_EXT        ".airgw"
#define NVMTL_AIR_GATEWAY_RECORD_KIND      0x4759u /* private, not cache kinds 1..9 */
#define NVMTL_AIR_GATEWAY_PAYLOAD_MAGIC    "AGW3"
#define NVMTL_AIR_GATEWAY_PAYLOAD_VERSION  3u
#define NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES 512u
#define NVMTL_AIR_GATEWAY_COMPUTE_SUMMARY_OFFSET 168u
#define NVMTL_AIR_GATEWAY_COMPUTE_SUMMARY_BYTES 320u
#define NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES \
    (NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES + NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES)
#define NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES (48u + NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES)

/* Guarded compute summary (Item 323 BUFFER_OPS + classic compute). It is
 * produced on cold decode and persisted/validated in the isolated v3 payload
 * so warm cache hits need no decoder call yet still expose the exact binding,
 * access and bounds contract to the strict compile/NVSC capture path. */
#define NVMTL_AIR_GATEWAY_MAX_BUFFERS 8u
#define NVMTL_AIR_GATEWAY_MAX_SCALARS 8u
#define NVMTL_AIR_GATEWAY_COMPUTE_MODE_CLASSIC    0u
#define NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS 1u
#define NVMTL_AIR_GATEWAY_BUFFER_FLAG_ACCESSED      1u
#define NVMTL_AIR_GATEWAY_BUFFER_FLAG_THREAD_EXTENT 2u

typedef struct {
    uint32_t present;                    /* 1 for compute, 0 for graphics */
    uint32_t mode;                       /* CLASSIC or BUFFER_OPS */
    uint32_t param_count;
    uint32_t n_buffers;
    uint32_t n_scalars;
    uint32_t has_thread_position;
    uint32_t thread_position_param_index;
    uint32_t reserved0;
    uint32_t buffer_param_index[NVMTL_AIR_GATEWAY_MAX_BUFFERS];
    uint32_t buffer_binding[NVMTL_AIR_GATEWAY_MAX_BUFFERS];
    uint32_t buffer_access[NVMTL_AIR_GATEWAY_MAX_BUFFERS];
    uint32_t buffer_type_size[NVMTL_AIR_GATEWAY_MAX_BUFFERS];
    uint32_t buffer_type_align[NVMTL_AIR_GATEWAY_MAX_BUFFERS];
    uint32_t buffer_flags[NVMTL_AIR_GATEWAY_MAX_BUFFERS];
    uint32_t scalar_param_index[NVMTL_AIR_GATEWAY_MAX_SCALARS];
    uint32_t scalar_binding[NVMTL_AIR_GATEWAY_MAX_SCALARS];
    uint32_t scalar_bytes[NVMTL_AIR_GATEWAY_MAX_SCALARS];
} nvmtl_air_gateway_compute_t;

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
    NVMTL_AIR_GATEWAY_GUARD_STRING,
    NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION,
    /* Appended (Track G20-B): the requested entry name resolves to more than
     * one decoded module definition; duplicated/ambiguous entries fail closed. */
    NVMTL_AIR_GATEWAY_GUARD_ENTRY_AMBIGUOUS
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
    char     entry_name[NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME + 1u];
    nvmtl_air_gateway_compute_t compute; /* guarded compute summary (0 for graphics) */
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

/*
 * Source-identity auto mode. When expected_entry == NULL and expected_stage
 * == 0, the stage and entry are discovered from the guarded decoded module.
 * When expected_entry != NULL, expected_stage must be compute/vertex/fragment
 * and both must match the guarded module (and any cached record). On mismatch
 * the call fails closed with ERR_GUARD and does not write a cache record.
 * A valid warm record returns without invoking the decoder.
 */
NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_bytes_to_text_auto(
    const uint8_t *air, size_t air_size,
    uint32_t expected_stage, const char *expected_entry,
    const char *cache_dir, uint32_t options,
    nvmtl_air_gateway_result_t *result,
    nvmtl_air_gateway_diag_t *diag);

NVMTL_AIR_GATEWAY_API void nullarc_air_gateway_free(nvmtl_air_gateway_result_t *result);

/* Specialize a guarded static-initializer vertex or fragment shader module
 * from its source AIR (Track G20-B supports multi-definition modules whose
 * entry is at definition index 1 or later, the static constructor at a
 * separate definition index, and bounded pure helper definitions). */
int nvmtl_air_gateway_specialize_fragment(const uint8_t *air, size_t air_size,
                                          const uint32_t *indices, const uint32_t *values,
                                          uint32_t count, nvmtl_air_gateway_result_t *result);

/* Typed form used by MTLFunctionConstantValues. Static-init functions accept
 * only the scalar/vector types admitted by their checked AIR metadata. */
int nvmtl_air_gateway_specialize_fragment_fc(
    const uint8_t *air, size_t air_size,
    const nullarc_air_nir_fc_spec_t *specs, uint32_t count,
    nvmtl_air_gateway_result_t *result);

/*
 * Pure cache-key helpers: lowercase 64-hex + NUL into out_hex[65]. They hash
 * the exact request identity without validating stage/options support and
 * without performing any I/O. Used by callers/tests to locate or audit a
 * namespace entry. Returns OK or ERR_ARG/ERR_OVERSIZE.
 */
NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_cache_key(
    const uint8_t *air, size_t air_size,
    uint32_t stage, const char *entry_name,
    uint32_t options, char out_hex[65]);

NVMTL_AIR_GATEWAY_API int nullarc_air_gateway_cache_key_auto(
    const uint8_t *air, size_t air_size,
    uint32_t options, char out_hex[65]);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_GATEWAY_H */
