/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_isa_cache.h - Stage 3 Phase 16: atomic disk ISA cache warm-start for the opt-in
 * AIR -> NIR -> ACO loader (compute ABI v1 and graphics ABI v2 VS/PS).
 *
 * This module is a thin, bounded glue layer over nvmtl_native_isa_cache.{h,c}. It derives a collision-resistant
 * cache key over the full compilation identity, serializes the compiled reflection metadata into the native
 * cache's resource-table blob, and validates everything fail-closed on read.
 *
 * KEY IDENTITY ("NAIR-CB-V1" / native "NMIS-KEY-V1" preimage):
 *   air_nir_abi_version  NULLARC_AIR_NIR_ABI_VERSION (1) or GRAPHICS_ABI_VERSION (2)
 *   stage                NVMTL_ISA_STAGE_CS (1), _VS (2), _PS (3)
 *   gfx_ip               NVMTL_ISA_GFX_IP_GFX1103 (0x00110001)
 *   wave_size            32 (GFX11 Wave32 interlock)
 *   flags                request flags [7:0] | Phase 15 ext flags [11:8] | allow_textures [12] |
 *                        Wave 10 graphics binding limits [26:13] (max_buffers[3:0] | max_scalars[7:4] |
 *                        max_texture_slots[13:8], zero for compute)
 *   input_ir_sha256      SHA-256 of the AIR LLVM IR text bytes
 *   SHA-256(entry_name)  entry function name (parsed from !air.kernel / !air.vertex / !air.fragment)
 *   spec_constants_sha256
 *                        SHA-256 of the canonical specialization blob: compute workgroup tg[3], effective
 *                        homogeneous FC spec table (sorted by index, value bytes only), or the effective FC
 *                        spec string/env when no typed table was supplied
 *   compiler_build_fingerprint
 *                        SHA-256 of the loaded dylib fingerprint (path + stat + compiler tag) and the cache
 *                        payload/ABI format versions
 *
 * ENTRY PAYLOAD:
 *   code          the raw GFX11 Wave32 ISA bytes (native cache validates code_size % 4 and bounds)
 *   resource blob little-endian reflection struct (magic "NAIR", version 1, kind 1=compute / 2=graphics)
 *                 carrying every metadata field of nvmtl_air_nir_compiled / nullarc_air_nir_graphics_result_t
 *                 except pointers (isa, diagnostic); bounded length and exact-size validated on read.
 *
 * FAIL-CLOSED POLICY:
 *   Corrupt, truncated, out-of-bounds, or stale-version entries are rejected (the native cache unlinks
 *   corrupt/stale files and counts them), never returned to the caller; the loader then recompiles through
 *   the dylib and overwrites the key atomically. Cache I/O failures never fail a compile: they degrade to a
 *   normal compile. NVMTL_AIR_NIR_CACHE=0 is the explicit kill-switch; NVMTL_AIR_NIR_CACHE_DIR overrides the
 *   cache directory (tests); the default is $HOME/Library/Caches/nullarc/air-nir-isa-v1.
 */
#ifndef NVMTL_AIR_NIR_ISA_CACHE_H
#define NVMTL_AIR_NIR_ISA_CACHE_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_isa_cache.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_NIR_CACHE_ENV              "NVMTL_AIR_NIR_CACHE"
#define NVMTL_AIR_NIR_CACHE_DIR_ENV          "NVMTL_AIR_NIR_CACHE_DIR"
#define NVMTL_AIR_NIR_CACHE_MAX_BYTES_ENV    "NVMTL_AIR_NIR_CACHE_MAX_BYTES"
#define NVMTL_AIR_NIR_CACHE_MAX_ENTRIES_ENV  "NVMTL_AIR_NIR_CACHE_MAX_ENTRIES"

#define NVMTL_AIR_NIR_CACHE_DEFAULT_MAX_BYTES   (64ULL * 1024ULL * 1024ULL)
#define NVMTL_AIR_NIR_CACHE_MAX_BYTES_LIMIT     (1024ULL * 1024ULL * 1024ULL)
#define NVMTL_AIR_NIR_CACHE_DEFAULT_MAX_ENTRIES 4096u
#define NVMTL_AIR_NIR_CACHE_MAX_ENTRIES_LIMIT   NVMTL_ISA_MAX_ENTRIES

#define NVMTL_AIR_NIR_CACHE_REFL_MAGIC   0x4E414952u /* "NAIR" */
#define NVMTL_AIR_NIR_CACHE_REFL_VERSION 1u
#define NVMTL_AIR_NIR_CACHE_KIND_COMPUTE 1u
#define NVMTL_AIR_NIR_CACHE_KIND_GRAPHICS 2u

/* Compiler identity tag folded into the dylib fingerprint. Bump when loader-side compile semantics change in a
 * way the loaded dylib file alone cannot capture. */
#define NVMTL_AIR_NIR_CACHE_COMPILER_TAG "nullarc-air-nir-phase16"

/* Full compilation identity for one compile request. All pointers are borrowed for the call duration. */
typedef struct {
    const char *ll;                   /* AIR LLVM IR text */
    size_t ll_len;                    /* explicit byte length (0 is treated as empty, not strlen) */
    uint32_t abi_version;             /* NULLARC_AIR_NIR_ABI_VERSION or NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION */
    uint32_t stage;                   /* NVMTL_ISA_STAGE_CS / _VS / _PS */
    uint32_t wave_size;               /* 32 */
    uint32_t request_flags;           /* caller opts->flags (compute NVMTL_AIR_NIR_FLAG_* or graphics GFX_FLAG_*) */
    uint32_t ext_flags;               /* effective NULLARC_AIR_NIR_EXT_FLAG_* capability bits */
    uint32_t allow_textures;          /* effective loader texture gate */
    uint32_t tg[3];                   /* compute workgroup size; zero for graphics */
    const nullarc_air_nir_fc_spec_t *fc_specs; /* typed FC table (may be NULL) */
    uint32_t fc_spec_count;
    const char *fc_spec_str;          /* explicit FC spec string (may be NULL) */
    uint32_t gfx_binding_opts;        /* Wave 10: packed effective graphics binding limits (0 for compute) */
    const uint8_t *dylib_fingerprint; /* 32 bytes; from nvmtl_air_nir_cache_dylib_fingerprint() */
    const char *entry_name;            /* optional explicit entry name; empty uses parsed AIR metadata */
} nvmtl_air_nir_cache_id_t;

/* Wave 10 graphics binding option packing: 14 bits (max_buffers[3:0] | max_scalars[7:4] |
 * max_texture_slots[13:8]) folded into nvmtl_isa_entry_meta_t.flags bits [26:13]. */
#define NVMTL_AIR_NIR_CACHE_FLAG_GFX_BIND_SHIFT 13u
#define NVMTL_AIR_NIR_CACHE_FLAG_GFX_BIND_MASK  0x3FFFu
#define NVMTL_AIR_NIR_CACHE_GFX_BIND_PACK(max_b, max_s, max_t) \
    ((((uint32_t)(max_b)) & 0xFu) | ((((uint32_t)(max_s)) & 0xFu) << 4) | \
     ((((uint32_t)(max_t)) & 0x3Fu) << 8))

/* ---- Pure selection / identity helpers (no cache I/O) -------------------- */

/* Pure selector: returns 0 only for exact "0" (explicit kill-switch); unset/""/"1" enable. */
int nvmtl_air_nir_cache_selected(const char *cache_env);
int nvmtl_air_nir_cache_enabled(void);

/* Resolve the cache directory. NVMTL_AIR_NIR_CACHE_DIR when non-empty (clamped to NVMTL_ISA_CACHE_DIR_MAX-1),
 * else $HOME/Library/Caches/nullarc/air-nir-isa-v1. Returns 1 and writes out when a directory is available,
 * 0 otherwise. Never creates the directory. */
int nvmtl_air_nir_cache_resolve_dir(char *out, size_t out_len);

/* Compute a 32-byte dylib fingerprint from the compiler path, its stat (size, mtime), compiler_tag and ABI
 * format versions. Returns 0 on success, -1 when the path cannot be stat'd. */
int nvmtl_air_nir_cache_dylib_fingerprint(const char *dylib_path, const char *compiler_tag,
                                          uint8_t out[32]);

/* Derive the entry function name ("@name" stripped of the leading '@') from AIR metadata. Always writes a
 * NUL-terminated string (fallback "air.nir.entry"); returns 1 when a metadata entry was found, 0 otherwise. */
int nvmtl_air_nir_cache_entry_name(const char *ll, size_t ll_len, uint32_t stage,
                                   char out[NVMTL_ISA_ENTRY_NAME_MAX]);

/* Build the native cache key preimage from `id`. Returns NVMTL_ISA_OK or an error. */
nvmtl_isa_status_t nvmtl_air_nir_cache_build_meta(const nvmtl_air_nir_cache_id_t *id,
                                                  nvmtl_isa_entry_meta_t *out_meta);

/* Convenience: build_meta + nvmtl_isa_cache_compute_key(). */
nvmtl_isa_status_t nvmtl_air_nir_cache_compute_key(const nvmtl_air_nir_cache_id_t *id,
                                                   nvmtl_isa_cache_key_t *out_key);

/* ---- Cache handle -------------------------------------------------------- */

typedef struct nvmtl_air_nir_isa_cache nvmtl_air_nir_isa_cache_t;

typedef struct {
    char dir[NVMTL_ISA_CACHE_DIR_MAX];
    uint64_t max_bytes;
    uint32_t max_entries;
} nvmtl_air_nir_isa_cache_config_t;

typedef struct {
    uint64_t hits;
    uint64_t misses;
    uint64_t stores;
    uint64_t corrupt_rejects;
    uint64_t store_failures;
} nvmtl_air_nir_isa_cache_stats_t;

/* Default configuration (dir empty; 64 MiB / 4096 entries; Wave32 required). */
void nvmtl_air_nir_isa_cache_config_init(nvmtl_air_nir_isa_cache_config_t *cfg);

/* Fill cfg from the environment (NVMTL_AIR_NIR_CACHE_DIR / _MAX_BYTES / _MAX_ENTRIES). Returns 1 when a usable
 * directory was resolved, 0 when no directory is available. */
int nvmtl_air_nir_isa_cache_config_from_env(nvmtl_air_nir_isa_cache_config_t *cfg);

/* Open (creating if needed) the cache directory. Fails closed on symlinked/non-directory paths or bad config. */
nvmtl_isa_status_t nvmtl_air_nir_isa_cache_open(const nvmtl_air_nir_isa_cache_config_t *cfg,
                                                nvmtl_air_nir_isa_cache_t **out_cache);
void nvmtl_air_nir_isa_cache_close(nvmtl_air_nir_isa_cache_t *cache);
void nvmtl_air_nir_isa_cache_stats(nvmtl_air_nir_isa_cache_t *cache,
                                   nvmtl_air_nir_isa_cache_stats_t *out_stats);

/* Look up a cached compute/graphics compile result. On NVMTL_ISA_OK, `out` is fully populated and owns
 * out->isa (release with free()/nvmtl_air_nir_compiled_free / nvmtl_air_nir_graphics_result_free). On any other
 * status `out` is zeroed. NVMTL_ISA_ERR_MISS is a clean miss; NVMTL_ISA_ERR_CORRUPT/_VERSION/_INVARIANT mean a
 * bad on-disk entry was rejected (the native cache unlinks it). */
nvmtl_isa_status_t nvmtl_air_nir_isa_cache_get_compute(nvmtl_air_nir_isa_cache_t *cache,
                                                       const nvmtl_isa_entry_meta_t *meta,
                                                       nvmtl_air_nir_compiled *out);
nvmtl_isa_status_t nvmtl_air_nir_isa_cache_put_compute(nvmtl_air_nir_isa_cache_t *cache,
                                                       const nvmtl_isa_entry_meta_t *meta,
                                                       const nvmtl_air_nir_compiled *c);

nvmtl_isa_status_t nvmtl_air_nir_isa_cache_get_graphics(nvmtl_air_nir_isa_cache_t *cache,
                                                        const nvmtl_isa_entry_meta_t *meta,
                                                        nullarc_air_nir_graphics_result_t *out);
nvmtl_isa_status_t nvmtl_air_nir_isa_cache_put_graphics(nvmtl_air_nir_isa_cache_t *cache,
                                                        const nvmtl_isa_entry_meta_t *meta,
                                                        const nullarc_air_nir_graphics_result_t *r);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_NIR_ISA_CACHE_H */
