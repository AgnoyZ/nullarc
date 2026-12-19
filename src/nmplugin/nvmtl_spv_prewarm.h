/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_spv_prewarm.h - Cross-version persistent 3D pipeline / SPIR-V disk
 * cache index, integrity verifier, bounded LRU evictor, and async prewarm queue.
 *
 * Pure C11, zero external library dependencies (self-contained CRC32C,
 * FNV-1a 64-bit, and FIPS 180-4 SHA-256; POSIX file I/O + pthreads).
 *
 * Design invariants:
 *   1. Strict namespace & key isolation:
 *      (driver_abi_version, wave_size, contract_version, mesa_radv_fingerprint,
 *       backend_tag ["radv" | "native-nb" | "air-nir"], shader_stage [VS/PS/CS],
 *       profile_tag, air_sha256[32]).
 *      Guarantees `-nb` Native Compute Set-0 entries, RADV bindless-all 3D
 *      entries, and Stage 3 AIR-NIR entries never collide across upgrades or
 *      backend switches, and Wave32 vs Wave64 entries never cross-contaminate.
 *   2. Fail-closed on-disk integrity:
 *      Both the binary manifest (`nvmtl_prewarm_index.bin`) and payload records
 *      are updated atomically via same-directory temp file + rename(2), bounded
 *      before allocation, and verified via magic, format version, exact length,
 *      CRC32C, FNV-1a 64-bit, and optional SHA-256. Any corruption quarantines
 *      the bad file and returns a clean cache miss (never crashes the app).
 *   3. Strict path safety:
 *      All payload leaf names are validated against path traversal, separators,
 *      `..`, control characters, and symlink escapes (O_NOFOLLOW + lstat).
 *   4. Bounded LRU eviction & per-app hot-set prewarm:
 *      Enforces a configurable byte cap (default 512 MiB) and ranks per-app
 *      hot 3D VS/PS/CS shaders for low-priority async background prewarm.
 */
#ifndef NVMTL_SPV_PREWARM_H
#define NVMTL_SPV_PREWARM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Format & Limit Constants -------------------------------------------- */

#define NVMTL_PREWARM_INDEX_FILENAME        "nvmtl_prewarm_index.bin"
#define NVMTL_PREWARM_INDEX_MAGIC           "NVPI"
#define NVMTL_PREWARM_PAYLOAD_MAGIC         "NVPP"
#define NVMTL_PREWARM_FORMAT_VERSION        1u

#define NVMTL_PREWARM_INDEX_HEADER_BYTES    96u
#define NVMTL_PREWARM_INDEX_RECORD_BYTES    480u
#define NVMTL_PREWARM_PAYLOAD_HEADER_BYTES  64u

#define NVMTL_PREWARM_MAX_ENTRIES           65536u
#define NVMTL_PREWARM_DEFAULT_MAX_BYTES     (512ULL * 1024ULL * 1024ULL)
#define NVMTL_PREWARM_MAX_PAYLOAD_BYTES     (64ULL * 1024ULL * 1024ULL)

#define NVMTL_PREWARM_CONTRACT_MAX          16u
#define NVMTL_PREWARM_FINGERPRINT_MAX       64u
#define NVMTL_PREWARM_PROFILE_MAX           48u
#define NVMTL_PREWARM_APP_ID_MAX            96u
#define NVMTL_PREWARM_LEAF_MAX              96u
#define NVMTL_PREWARM_SHA256_BYTES          32u

#define NVMTL_PREWARM_DEFAULT_CONTRACT      "a1"
#define NVMTL_PREWARM_DEFAULT_WAVE_SIZE     32u

/* Matches NVMTL_XLATE_TAG_NO_BINDLESS_SUFFIX in nvmtl_compute_backend.h. */
#define NVMTL_PREWARM_XLATE_NB_SUFFIX       "-nb"

/* ---- Status Codes -------------------------------------------------------- */

typedef enum {
    NVMTL_PREWARM_OK               =  0,
    NVMTL_PREWARM_ERR_ARG          = -1,
    NVMTL_PREWARM_ERR_MISS         = -2,
    NVMTL_PREWARM_ERR_CORRUPT      = -3,
    NVMTL_PREWARM_ERR_VERSION      = -4,
    NVMTL_PREWARM_ERR_PATH         = -5,
    NVMTL_PREWARM_ERR_OVERSIZE     = -6,
    NVMTL_PREWARM_ERR_IO           = -7,
    NVMTL_PREWARM_ERR_OOM          = -8,
    NVMTL_PREWARM_ERR_QUEUE_FULL   = -9,
    NVMTL_PREWARM_ERR_STOPPED      = -10
} nvmtl_prewarm_status_t;

/* ---- Backend & Shader Stage Namespaces ----------------------------------- */

typedef enum {
    NVMTL_PREWARM_BACKEND_INVALID   = 0,
    NVMTL_PREWARM_BACKEND_RADV      = 1, /* "radv"      - default RADV bindless-all */
    NVMTL_PREWARM_BACKEND_NATIVE_NB = 2, /* "native-nb" - Set-0 non-bindless (-nb)  */
    NVMTL_PREWARM_BACKEND_AIR_NIR   = 3  /* "air-nir"   - Stage 3 AIR->NIR->ACO ISA */
} nvmtl_prewarm_backend_t;

typedef enum {
    NVMTL_PREWARM_STAGE_INVALID = 0,
    NVMTL_PREWARM_STAGE_VS      = 1, /* Vertex shader   ("vs" / "vertex")   */
    NVMTL_PREWARM_STAGE_PS      = 2, /* Fragment shader ("ps" / "fragment") */
    NVMTL_PREWARM_STAGE_CS      = 3  /* Compute shader  ("cs" / "kernel")   */
} nvmtl_prewarm_stage_t;

enum {
    NVMTL_PREWARM_STAGE_MASK_VS  = (1u << 0),
    NVMTL_PREWARM_STAGE_MASK_PS  = (1u << 1),
    NVMTL_PREWARM_STAGE_MASK_CS  = (1u << 2),
    NVMTL_PREWARM_STAGE_MASK_ALL = (NVMTL_PREWARM_STAGE_MASK_VS |
                                    NVMTL_PREWARM_STAGE_MASK_PS |
                                    NVMTL_PREWARM_STAGE_MASK_CS)
};

/* ---- Config & Entry Flags ------------------------------------------------ */

enum {
    /* Compute & verify payload SHA-256 in addition to CRC32C and FNV-1a 64. */
    NVMTL_PREWARM_CFG_VERIFY_SHA256    = (1u << 0),
    /* Move corrupt index/payload files to .quarantine/ before returning miss. */
    NVMTL_PREWARM_CFG_QUARANTINE_BAD   = (1u << 1),
    /* Automatically run LRU eviction on store when total bytes exceed max_bytes. */
    NVMTL_PREWARM_CFG_AUTO_EVICT       = (1u << 2),
    /* Flush index atomically after every store / eviction / corruption cleanup. */
    NVMTL_PREWARM_CFG_SYNC_INDEX       = (1u << 3),
    /* Call fsync(2) on temp files before rename(2) (strict durability mode;
     * off by default in driver runtime to avoid short-lived exit races). */
    NVMTL_PREWARM_CFG_FSYNC            = (1u << 4)
};

enum {
    NVMTL_PREWARM_ENTRY_HAS_SHA256 = (1u << 0),
    NVMTL_PREWARM_ENTRY_PREWARMED  = (1u << 1)
};

/* ---- Cache Key & Index Entry Structures ---------------------------------- */

typedef struct {
    uint32_t                 driver_abi_version;
    uint32_t                 wave_size; /* 32 (required for RDNA3 NN/MPS) or 64 */
    nvmtl_prewarm_backend_t  backend;
    nvmtl_prewarm_stage_t    stage;
    char                     contract_version[NVMTL_PREWARM_CONTRACT_MAX];
    char                     mesa_radv_fingerprint[NVMTL_PREWARM_FINGERPRINT_MAX];
    char                     profile_tag[NVMTL_PREWARM_PROFILE_MAX];
    char                     app_bundle_id[NVMTL_PREWARM_APP_ID_MAX];
    uint8_t                  air_sha256[NVMTL_PREWARM_SHA256_BYTES];
} nvmtl_spv_prewarm_key_t;

typedef struct {
    uint8_t                  key_id[NVMTL_PREWARM_SHA256_BYTES];
    nvmtl_spv_prewarm_key_t  key;
    char                     leaf_name[NVMTL_PREWARM_LEAF_MAX];
    uint64_t                 payload_bytes;
    uint64_t                 created_ns;
    uint64_t                 last_access_ns;
    uint64_t                 hit_count;
    uint32_t                 payload_crc32c;
    uint64_t                 payload_fnv1a64;
    uint8_t                  payload_sha256[NVMTL_PREWARM_SHA256_BYTES];
    uint32_t                 entry_flags;
} nvmtl_spv_prewarm_entry_t;

/* ---- Telemetry, Eviction Report & Hot-Set Ranking ------------------------ */

typedef struct {
    uint64_t hits;
    uint64_t misses;
    uint64_t stores;
    uint64_t prewarmed_entries;
    uint64_t prewarm_failures;
    uint64_t prewarm_dropped;
    uint64_t corrupt_rejections;
    uint64_t path_rejections;
    uint64_t evicted_entries;
    uint64_t evicted_bytes;
    uint64_t index_loads;
    uint64_t index_saves;
    uint64_t index_corrupt_recoveries;
} nvmtl_spv_prewarm_telemetry_t;

typedef struct {
    uint64_t bytes_before;
    uint64_t bytes_after;
    uint64_t evicted_entries;
    uint64_t evicted_bytes;
    uint64_t skipped_unsafe;
    uint64_t unlink_errors;
} nvmtl_spv_prewarm_evict_report_t;

typedef struct {
    nvmtl_spv_prewarm_key_t key;
    uint8_t                 key_id[NVMTL_PREWARM_SHA256_BYTES];
    char                    leaf_name[NVMTL_PREWARM_LEAF_MAX];
    uint64_t                payload_bytes;
    uint64_t                hit_count;
    uint64_t                last_access_ns;
    uint64_t                priority_score;
} nvmtl_spv_prewarm_hotset_item_t;

typedef struct {
    const char             *app_bundle_id;         /* NULL or "" matches any app */
    const char             *mesa_radv_fingerprint; /* NULL or "" matches any */
    uint32_t                driver_abi_version;    /* 0 matches any ABI version */
    uint32_t                wave_size;             /* 0 matches any wave size */
    nvmtl_prewarm_backend_t backend;               /* INVALID (0) matches any */
    uint32_t                stage_mask;            /* 0 defaults to STAGE_MASK_ALL */
} nvmtl_spv_prewarm_hotset_filter_t;

/* ---- Store Configuration & Opaque Handles -------------------------------- */

typedef uint64_t (*nvmtl_spv_prewarm_clock_fn)(void *ctx);

typedef struct {
    uint64_t                    max_bytes;         /* 0 -> NVMTL_PREWARM_DEFAULT_MAX_BYTES */
    uint64_t                    max_payload_bytes; /* 0 -> NVMTL_PREWARM_MAX_PAYLOAD_BYTES */
    uint32_t                    flags;             /* NVMTL_PREWARM_CFG_* */
    nvmtl_spv_prewarm_clock_fn  clock_fn;          /* NULL -> wall-clock ns */
    void                       *clock_ctx;
} nvmtl_spv_prewarm_config_t;

typedef struct nvmtl_spv_prewarm_store nvmtl_spv_prewarm_store_t;
typedef struct nvmtl_spv_prewarm_queue nvmtl_spv_prewarm_queue_t;

/* Callback invoked on a background prewarm worker thread once a cached payload
 * is loaded and verified. Return 0 on success, non-zero on failure. */
typedef int (*nvmtl_spv_prewarm_callback_fn)(const nvmtl_spv_prewarm_key_t *key,
                                             const uint8_t *payload,
                                             size_t payload_len,
                                             void *user_ctx);

/* ---- Pure Crypto / Hash & Naming Helpers --------------------------------- */

uint32_t nvmtl_spv_prewarm_crc32c(const void *data, size_t len);
uint64_t nvmtl_spv_prewarm_fnv1a64(const void *data, size_t len);
void     nvmtl_spv_prewarm_sha256(const void *data, size_t len,
                                  uint8_t out[NVMTL_PREWARM_SHA256_BYTES]);

const char *nvmtl_spv_prewarm_status_str(nvmtl_prewarm_status_t st);
const char *nvmtl_spv_prewarm_backend_tag(nvmtl_prewarm_backend_t backend);
const char *nvmtl_spv_prewarm_stage_tag(nvmtl_prewarm_stage_t stage);
const char *nvmtl_spv_prewarm_xlate_suffix(nvmtl_prewarm_backend_t backend);

/* Validate that `leaf` is a strictly safe single filename component (no `/`,
 * no `\`, no `..`, no leading dot/dash, printable `[A-Za-z0-9._-]` only). */
int nvmtl_spv_prewarm_is_safe_leaf(const char *leaf);

/* Validate that `leaf` resolves strictly inside `cache_dir` and is not a
 * traversal attempt or symlink escaping the cache root. Writes joined path
 * into `out_path` if non-NULL. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_resolve_safe_path(const char *cache_dir,
                                                           const char *leaf,
                                                           char *out_path,
                                                           size_t out_cap);

/* Initialize a key with safe defaults (`contract_version="a1"`, `wave_size=32`). */
void nvmtl_spv_prewarm_key_init(nvmtl_spv_prewarm_key_t *key);

/* Validate key fields and derive canonical 32-byte namespace-isolated key ID. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_derive_key_id(
    const nvmtl_spv_prewarm_key_t *key,
    uint8_t out_key_id[NVMTL_PREWARM_SHA256_BYTES]);

/* Format the canonical safe payload leaf filename for a validated key. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_format_leaf(
    const nvmtl_spv_prewarm_key_t *key,
    char *out_leaf,
    size_t out_cap);

/* Remove orphaned `*.tmp.<pid>.<seq>` files left behind by crashed or
 * abruptly terminated processes inside `cache_dir` (never traverses outside
 * `cache_dir`, never removes live-PID temp files unless `min_age_sec == 0`
 * and the PID is no longer alive). Returns count of removed files via
 * `out_removed` if non-NULL. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_cleanup_stale_temps(
    const char *cache_dir,
    uint64_t min_age_sec,
    size_t *out_removed);

/* ---- Store Lifecycle, Put/Get, Persistence & Telemetry ------------------- */

void nvmtl_spv_prewarm_config_default(nvmtl_spv_prewarm_config_t *cfg);

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_open(
    const char *cache_dir,
    const nvmtl_spv_prewarm_config_t *cfg,
    nvmtl_spv_prewarm_store_t **out_store);

void nvmtl_spv_prewarm_store_close(nvmtl_spv_prewarm_store_t *store);

/* Reload and verify `nvmtl_prewarm_index.bin` from disk (fail-closed). */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_reload(
    nvmtl_spv_prewarm_store_t *store);

/* Atomically flush the in-memory index to `nvmtl_prewarm_index.bin`. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_flush(
    nvmtl_spv_prewarm_store_t *store);

/* Store a shader/pipeline payload atomically and update the disk index. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_put(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key,
    const void *payload,
    size_t payload_len);

/* Load and integrity-verify a cached payload. On NVMTL_PREWARM_OK, `*out_buf`
 * is a heap-allocated buffer the caller frees with `free(3)`. On corruption,
 * the bad file is quarantined/removed and NVMTL_PREWARM_ERR_CORRUPT is returned. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_load(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key,
    uint8_t **out_buf,
    size_t *out_len);

/* Look up index metadata for a key without reading the payload file. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_stat(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key,
    nvmtl_spv_prewarm_entry_t *out_entry);

/* Remove a single key and its payload file if present. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_remove(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key);

size_t   nvmtl_spv_prewarm_store_entry_count(nvmtl_spv_prewarm_store_t *store);
uint64_t nvmtl_spv_prewarm_store_total_bytes(nvmtl_spv_prewarm_store_t *store);

void nvmtl_spv_prewarm_store_get_telemetry(
    nvmtl_spv_prewarm_store_t *store,
    nvmtl_spv_prewarm_telemetry_t *out_telemetry);

void nvmtl_spv_prewarm_store_reset_telemetry(nvmtl_spv_prewarm_store_t *store);

/* ---- Bounded LRU Eviction ------------------------------------------------ */

/* Evict oldest entries in an open store until total bytes <= `max_bytes`. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_evict_lru(
    nvmtl_spv_prewarm_store_t *store,
    uint64_t max_bytes,
    nvmtl_spv_prewarm_evict_report_t *out_report);

/* Standalone directory-level bounded LRU evictor (opens index in `dir`,
 * evicts oldest entries cleanly to stay under `max_bytes`, never touches
 * paths outside `dir`, and commits updated index atomically). */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_evict_lru(
    const char *dir,
    uint64_t max_bytes,
    nvmtl_spv_prewarm_evict_report_t *out_report);

/* ---- Per-App Hot-Set Prewarm Planner ------------------------------------- */

/* Rank top-N most-frequently-used entries matching `filter` (NULL matches all).
 * Writes up to `max_items` sorted items into `out_items` and sets `*out_count`. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_plan_hotset(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_hotset_filter_t *filter,
    nvmtl_spv_prewarm_hotset_item_t *out_items,
    size_t max_items,
    size_t *out_count);

/* ---- Async Background Prewarm Queue -------------------------------------- */

nvmtl_prewarm_status_t nvmtl_spv_prewarm_queue_create(
    nvmtl_spv_prewarm_store_t *store,
    size_t queue_capacity,
    size_t num_workers,
    nvmtl_spv_prewarm_callback_fn callback,
    void *user_ctx,
    nvmtl_spv_prewarm_queue_t **out_queue);

/* Non-blocking enqueue of a single key for background prewarm. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_queue_enqueue(
    nvmtl_spv_prewarm_queue_t *queue,
    const nvmtl_spv_prewarm_key_t *key);

/* Plan and enqueue up to `max_items` hot-set entries for background prewarm. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_queue_enqueue_hotset(
    nvmtl_spv_prewarm_queue_t *queue,
    const nvmtl_spv_prewarm_hotset_filter_t *filter,
    size_t max_items,
    size_t *out_enqueued);

/* Block until all currently queued prewarm items finish executing. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_queue_drain(
    nvmtl_spv_prewarm_queue_t *queue);

/* Gracefully stop workers, join threads, and free queue resources. */
void nvmtl_spv_prewarm_queue_destroy(nvmtl_spv_prewarm_queue_t *queue);

/* ---- Phase 2 Driver Wiring Helpers (NVMTLLibraryLoad.m Integration) ------ */

#define NVMTL_PREWARM_DRIVER_ABI_VERSION      1u
#define NVMTL_PREWARM_DEFAULT_MAX_MIB         512ULL
#define NVMTL_PREWARM_MIN_MAX_MIB             16ULL
#define NVMTL_PREWARM_MAX_MAX_MIB             (16ULL * 1024ULL)
#define NVMTL_PREWARM_DEFAULT_HOTSET_LIMIT    64u
#define NVMTL_PREWARM_MAX_HOTSET_LIMIT        256u
#define NVMTL_PREWARM_SUBDIR_NAME             "prewarm"

/* Opt-in gate for `NVMTL_SPV_PREWARM`: fail-closed default 0; returns 1 ONLY
 * when env_val is exactly "1", "true", "yes", or "on". */
int nvmtl_spv_prewarm_env_enabled(const char *env_val);

/* Parse `NVMTL_SPV_CACHE_MAX_MIB` into bytes (default 512 MiB, clamped to
 * [16 MiB, 16384 MiB]; NULL/empty/invalid falls back to 512 MiB). */
uint64_t nvmtl_spv_prewarm_parse_max_bytes(const char *env_val);

/* Map Metal stage string ("vertex"/"vs", "fragment"/"ps", "kernel"/"cs") to
 * nvmtl_prewarm_stage_t. Returns NVMTL_PREWARM_STAGE_INVALID for unknown stages. */
nvmtl_prewarm_stage_t nvmtl_spv_prewarm_stage_from_str(const char *stage);

/* Determine prewarm backend namespace from `gXlateTag` and bindless-all disable
 * state: returns NVMTL_PREWARM_BACKEND_NATIVE_NB whenever `-nb` is active or
 * `bindless_all_disabled != 0`, otherwise NVMTL_PREWARM_BACKEND_RADV. */
nvmtl_prewarm_backend_t nvmtl_spv_prewarm_backend_from_xlate(
    const char *xlate_tag,
    int bindless_all_disabled);

/* Resolve effective wave size for prewarm keys from `NVMTL_COMPUTE_WAVE_SIZE`:
 * "64" -> 64, everything else (including "32", "auto", NULL) -> 32 (preserves
 * the RDNA 3 Wave32 interlock default). */
uint32_t nvmtl_spv_prewarm_wave_size_from_env(const char *wave_env);

/* Build a validated prewarm key from NVMTLLibraryLoad metadata.
 * `mesa_radv_fp` falls back to `xlate_tag` (or "radv-default") when unset so
 * keys are always non-empty and isolated across translator/Mesa builds.
 * `app_id` and `profile_tag` are sanitized into safe key tokens. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_build_library_key(
    uint32_t driver_abi_version,
    uint32_t wave_size,
    const char *contract_version,
    const char *mesa_radv_fp,
    const char *xlate_tag,
    int bindless_all_disabled,
    const char *stage_str,
    const char *profile_tag,
    const char *app_id,
    const uint8_t air_sha256[NVMTL_PREWARM_SHA256_BYTES],
    nvmtl_spv_prewarm_key_t *out_key);

/* Record a spvcache hit or store in the prewarm store.
 * - On `is_hit != 0`: increments hit_count and updates last_access_ns on an
 *   existing record (and backfills payload if missing from the prewarm store).
 * - On `is_hit == 0` (store): atomically writes payload and index metadata
 *   with bounded LRU enforcement.
 * Never crashes on corrupt index or disk errors; returns status for telemetry. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_record_event(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key,
    const void *payload,
    size_t payload_len,
    int is_hit);

typedef struct {
    size_t   planned;
    size_t   warmed;
    size_t   verified_corrupt;
    size_t   failed;
    uint64_t bytes_warmed;
    nvmtl_spv_prewarm_evict_report_t evict;
} nvmtl_spv_prewarm_pass_report_t;

/* Run a single conservative hot-set prewarm + checksum verification + bounded
 * LRU maintenance pass (intended for a QOS_CLASS_BACKGROUND queue).
 * Plans top-`max_items` hot entries matching `filter`, loads & integrity-verifies
 * each payload (warming the OS page cache and invoking `callback` if non-NULL),
 * quarantines any corrupt entries fail-closed, and enforces `max_bytes` LRU cap. */
nvmtl_prewarm_status_t nvmtl_spv_prewarm_run_hotset_pass(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_hotset_filter_t *filter,
    size_t max_items,
    uint64_t max_bytes,
    nvmtl_spv_prewarm_callback_fn callback,
    void *user_ctx,
    nvmtl_spv_prewarm_pass_report_t *out_report);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_SPV_PREWARM_H */
