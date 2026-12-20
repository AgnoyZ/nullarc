/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_isa_cache.h - Standalone Native Metal GFX11 ISA disk persistence
 * cache and atomic prewarm engine.
 *
 * Pure C11, zero external library dependencies (self-contained FIPS 180-4
 * SHA-256 and IEEE CRC-32; POSIX file I/O + pthreads).
 *
 * This module decouples Native Metal (AIR -> NIR -> ACO -> GFX11 ISA) from
 * RADV's pipeline cache. It persists compiled GFX11 ISA binaries together with
 * the program resource metadata (rsrc1..4, LDS/scratch bytes, SPI_PS_INPUT_*,
 * SGPR/VGPR counts and the resource binding table) keyed by a deterministic
 * 256-bit SHA-256 cache key.
 *
 * Key preimage ("NMIS-KEY-V1", 160 bytes, little-endian integers):
 *   domain tag "NMIS-KEY-V1\0"        12 bytes
 *   air_nir_abi_version               u32
 *   stage                             u32 (CS=1, VS=2, PS=3)
 *   gfx_ip                            u32 (0x00110001 = GFX1103)
 *   wave_size                         u32 (32 or 64)
 *   flags                             u32
 *   input_ir_sha256                   32 bytes
 *   SHA-256(entry_name)               32 bytes
 *   spec_constants_sha256             32 bytes
 *   compiler_build_fingerprint        32 bytes
 * -> SHA-256(preimage) = nvmtl_isa_cache_key_t (32 bytes).
 *
 * On-disk entry (<cache_dir>/<64 lowercase hex key>.nmisa), 320-byte fixed
 * header followed by GFX11 ISA code and resource binding metadata:
 *   off  size  field
 *     0     4  magic "NMIS"
 *     4     4  format_version (1)
 *     8     4  header_size (320)
 *    12     4  flags
 *    16    32  key_sha256
 *    48     4  air_nir_abi_version
 *    52     4  stage
 *    56     4  gfx_ip
 *    60     4  wave_size
 *    64     4  rsrc1
 *    68     4  rsrc2
 *    72     4  rsrc3
 *    76     4  rsrc4
 *    80     4  lds_bytes
 *    84     4  scratch_bytes
 *    88     4  spi_ps_input_ena
 *    92     4  spi_ps_input_addr
 *    96     4  num_sgprs
 *   100     4  num_vgprs
 *   104     4  code_size
 *   108     4  resource_table_size
 *   112    32  input_ir_sha256
 *   144    32  spec_constants_sha256
 *   176    32  compiler_build_fingerprint
 *   208    32  entry_name_sha256
 *   240    64  entry_name (NUL-padded)
 *   304     4  header_crc32 (CRC-32 over bytes 0..319 with this field zeroed)
 *   308     4  payload_crc32 (CRC-32 over code || resource_table)
 *   312     8  reserved (zero)
 *   320   ...  code_size bytes of GFX11 ISA, then resource_table_size bytes
 *
 * Fail-closed validation on read rejects truncated or over-long files, bad
 * magic/format version, ABI/GFX IP/fingerprint mismatches, CRC-32 corruption,
 * absurd ISA sizes (> 16 MiB), and invalid GFX11 invariants (Wave64 under a
 * Wave32 pin, zero SPI_PS_INPUT_ENA for PS, out-of-range LDS/scratch/register
 * counts). Rejected corrupt entries are unlinked/quarantined and counted in
 * telemetry rather than ever being returned to the caller.
 */
#ifndef NVMTL_NATIVE_ISA_CACHE_H
#define NVMTL_NATIVE_ISA_CACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Format & Limit Constants -------------------------------------------- */

#define NVMTL_ISA_ENTRY_MAGIC               "NMIS"
#define NVMTL_ISA_ENTRY_FORMAT_VERSION      1u
#define NVMTL_ISA_ENTRY_HEADER_BYTES        320u
#define NVMTL_ISA_ENTRY_EXT                 ".nmisa"
#define NVMTL_ISA_ENTRY_HEX_LEN             64u
#define NVMTL_ISA_ENTRY_FILENAME_LEN        70u /* 64 hex chars + ".nmisa" */

#define NVMTL_ISA_PREWARM_INDEX_FILENAME    "nmisa_prewarm_index.bin"
#define NVMTL_ISA_PREWARM_INDEX_MAGIC       "NMIX"
#define NVMTL_ISA_PREWARM_INDEX_VERSION     1u
#define NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES 32u
#define NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES 40u /* key[32] + last_used_ns u64 */
#define NVMTL_ISA_PREWARM_MAX_KEYS          256u
#define NVMTL_ISA_DEFAULT_PREWARM_KEYS      64u

#define NVMTL_ISA_DEFAULT_MAX_BYTES         (128ULL * 1024ULL * 1024ULL)
#define NVMTL_ISA_DEFAULT_MAX_ENTRIES       4096u
#define NVMTL_ISA_MAX_ENTRIES               65536u
#define NVMTL_ISA_MAX_CODE_BYTES            (16u * 1024u * 1024u)
#define NVMTL_ISA_MAX_RESOURCE_TABLE_BYTES  (4u * 1024u * 1024u)
#define NVMTL_ISA_MAX_LDS_BYTES             65536u
#define NVMTL_ISA_MAX_SCRATCH_BYTES         (16u * 1024u * 1024u)
#define NVMTL_ISA_MAX_SGPRS                 128u
#define NVMTL_ISA_MAX_VGPRS                 256u
#define NVMTL_ISA_ENTRY_NAME_MAX            64u
#define NVMTL_ISA_SHA256_BYTES              32u
#define NVMTL_ISA_CACHE_DIR_MAX             1024u

/* AIR -> NIR -> ACO ABI versions that may own a cached GFX11 binary. */
#define NVMTL_ISA_ABI_COMPUTE_V1            1u
#define NVMTL_ISA_ABI_GRAPHICS_V2           2u

/* Shader stages. Compute ABI v1 only owns CS; Graphics ABI v2 owns VS/PS. */
#define NVMTL_ISA_STAGE_CS                  1u
#define NVMTL_ISA_STAGE_VS                  2u
#define NVMTL_ISA_STAGE_PS                  3u

/* GFX11 IP identity: RDNA 3 IGP GFX1103 (as stored in GFX_IP key preimage). */
#define NVMTL_ISA_GFX_IP_GFX1103            0x00110001u

/* ---- Status Codes -------------------------------------------------------- */

typedef enum {
    NVMTL_ISA_OK               =  0,
    NVMTL_ISA_ERR_ARG          = -1,
    NVMTL_ISA_ERR_MISS         = -2,
    NVMTL_ISA_ERR_CORRUPT      = -3,
    NVMTL_ISA_ERR_VERSION      = -4,
    NVMTL_ISA_ERR_INVARIANT    = -5,
    NVMTL_ISA_ERR_OVERSIZE     = -6,
    NVMTL_ISA_ERR_IO           = -7,
    NVMTL_ISA_ERR_OOM          = -8,
    NVMTL_ISA_ERR_SYMLINK      = -9,
    NVMTL_ISA_ERR_QUOTA        = -10
} nvmtl_isa_status_t;

/* ---- Deterministic 256-bit Cache Key ------------------------------------- */

typedef struct {
    uint8_t bytes[NVMTL_ISA_SHA256_BYTES];
} nvmtl_isa_cache_key_t;

/*
 * Full key preimage plus GFX11 program resource metadata.
 *
 * The key-preimage fields (air_nir_abi_version .. compiler_build_fingerprint)
 * feed nvmtl_isa_cache_compute_key(). The program fields (rsrc1 .. num_vgprs)
 * are persisted in the entry header; code_size / resource_table_size are
 * populated from the actual payload lengths on store and load.
 */
typedef struct {
    /* Key preimage fields */
    uint32_t air_nir_abi_version;
    uint32_t stage;
    uint32_t gfx_ip;
    uint32_t wave_size;
    uint32_t flags;
    char     entry_name[NVMTL_ISA_ENTRY_NAME_MAX];
    uint8_t  input_ir_sha256[NVMTL_ISA_SHA256_BYTES];
    uint8_t  spec_constants_sha256[NVMTL_ISA_SHA256_BYTES];
    uint8_t  compiler_build_fingerprint[NVMTL_ISA_SHA256_BYTES];

    /* GFX11 program resource metadata */
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t rsrc4;
    uint32_t lds_bytes;
    uint32_t scratch_bytes;
    uint32_t spi_ps_input_ena;
    uint32_t spi_ps_input_addr;
    uint32_t num_sgprs;
    uint32_t num_vgprs;
    uint32_t code_size;
    uint32_t resource_table_size;
} nvmtl_isa_entry_meta_t;

/* ---- Configuration & Telemetry ------------------------------------------- */

typedef struct {
    char     cache_dir[NVMTL_ISA_CACHE_DIR_MAX];
    uint64_t max_bytes;         /* on-disk quota; 0 -> default 128 MiB       */
    uint32_t max_entries;       /* on-disk entry cap; 0 -> default 4096      */
    uint32_t require_wave32;    /* 1 -> reject Wave64 (GFX1103 interlock)    */
    uint32_t fsync_writes;      /* 1 -> fsync temp file before atomic rename */
    uint32_t prewarm_max_keys;  /* top-N prewarm index; 0 -> default 64      */
} nvmtl_isa_cache_config_t;

typedef struct {
    uint64_t lookups;
    uint64_t hits;
    uint64_t misses;
    uint64_t stores;
    uint64_t corrupt_rejects;
    uint64_t version_mismatches;
    uint64_t evictions;
    uint64_t prewarm_planned;
    uint64_t prewarm_loaded;
    uint64_t tmp_cleaned;
} nvmtl_isa_cache_stats_t;

typedef struct nvmtl_isa_cache nvmtl_isa_cache_t;

typedef struct {
    uint32_t planned;
    uint32_t loaded;
    uint32_t missing;
    uint32_t rejected;
    uint64_t bytes_loaded;
} nvmtl_isa_prewarm_report_t;

/* Borrowed pointers are valid only for the duration of the callback. */
typedef void (*nvmtl_isa_prewarm_cb_fn)(const nvmtl_isa_cache_key_t *key,
                                        const nvmtl_isa_entry_meta_t *meta,
                                        const uint8_t *code, size_t code_size,
                                        const uint8_t *resource_table,
                                        size_t resource_table_size,
                                        void *user_ctx);

/* ---- Pure Key Helpers ---------------------------------------------------- */

/* Initialize cfg with default quota/policy values and copy cache_dir. */
void nvmtl_isa_cache_config_init(nvmtl_isa_cache_config_t *cfg,
                                 const char *cache_dir);

/* Deterministically compute the 256-bit cache key from the key-preimage fields
 * of `meta`. Returns NVMTL_ISA_ERR_ARG when meta/out_key is NULL or entry_name
 * is not NUL-terminated within NVMTL_ISA_ENTRY_NAME_MAX bytes. */
nvmtl_isa_status_t nvmtl_isa_cache_compute_key(
    const nvmtl_isa_entry_meta_t *meta,
    nvmtl_isa_cache_key_t *out_key);

/* Lowercase 64-hex-character rendering + NUL into out_hex[65]. */
void nvmtl_isa_cache_key_to_hex(const nvmtl_isa_cache_key_t *key,
                                char out_hex[NVMTL_ISA_ENTRY_HEX_LEN + 1u]);

/* Phase 16: public SHA-256 (FIPS 180-4) and CRC-32 (IEEE 802.3) helpers built
 * on the same self-contained implementations the cache uses for key preimages
 * and entry integrity, so the AIR->NIR disk-cache glue shares one crypto core.
 * `out_sha256` receives 32 bytes; returns 0 on success, -1 on NULL output. */
int nvmtl_isa_sha256_bytes(const uint8_t *data, size_t len,
                           uint8_t out_sha256[NVMTL_ISA_SHA256_BYTES]);
uint32_t nvmtl_isa_crc32(const uint8_t *data, size_t len);

const char *nvmtl_isa_status_name(nvmtl_isa_status_t status);

/* ---- Cache Lifecycle ----------------------------------------------------- */

/* Open (creating if needed) cache_dir, clean stale .tmp.<pid>.<seq>.nmisa
 * files, scan existing entries, load the atomic prewarm index, and enforce
 * quota via LRU eviction. Fails closed on symlinked/non-directory paths. */
nvmtl_isa_status_t nvmtl_isa_cache_open(const nvmtl_isa_cache_config_t *cfg,
                                        nvmtl_isa_cache_t **out_cache);

/* Flush prewarm index (best effort) and release cache resources. */
void nvmtl_isa_cache_close(nvmtl_isa_cache_t *cache);

/* ---- Store / Load -------------------------------------------------------- */

/* Validate invariants, atomically write temp file + rename to
 * <dir>/<hex_key>.nmisa, update LRU/prewarm index and enforce quota. */
nvmtl_isa_status_t nvmtl_isa_cache_store(nvmtl_isa_cache_t *cache,
                                         const nvmtl_isa_entry_meta_t *meta,
                                         const uint8_t *code,
                                         size_t code_size,
                                         const uint8_t *resource_table,
                                         size_t resource_table_size);

/* Load and validate the cached entry for `expected` (key-preimage fields are
 * compared; program metadata is returned in *out_meta). On success allocates
 * *out_code and *out_resources (free with nvmtl_isa_cache_free_buffers).
 * Corrupt / version-mismatched / invariant-violating entries are unlinked
 * automatically and counted in telemetry. */
nvmtl_isa_status_t nvmtl_isa_cache_load(
    nvmtl_isa_cache_t *cache,
    const nvmtl_isa_entry_meta_t *expected,
    nvmtl_isa_entry_meta_t *out_meta,
    uint8_t **out_code, size_t *out_code_size,
    uint8_t **out_resources, size_t *out_resource_size);

void nvmtl_isa_cache_free_buffers(uint8_t *code, uint8_t *resources);

/* ---- Prewarm & Telemetry ------------------------------------------------- */

/* Walk the top-`max_items` (0 -> cfg.prewarm_max_keys) recent keys from the
 * prewarm index, verify each on-disk entry, and invoke `cb` (outside the cache
 * lock) for every validated entry. Missing keys are pruned from the index. */
nvmtl_isa_status_t nvmtl_isa_cache_prewarm(nvmtl_isa_cache_t *cache,
                                           uint32_t max_items,
                                           nvmtl_isa_prewarm_cb_fn cb,
                                           void *user_ctx,
                                           nvmtl_isa_prewarm_report_t *out_report);

/* Atomically persist the prewarm index now (store/load/prewarm already persist
 * best-effort; explicit flush is provided for cold-shutdown paths and tests). */
nvmtl_isa_status_t nvmtl_isa_cache_flush_index(nvmtl_isa_cache_t *cache);

void nvmtl_isa_cache_get_stats(nvmtl_isa_cache_t *cache,
                               nvmtl_isa_cache_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_ISA_CACHE_H */
