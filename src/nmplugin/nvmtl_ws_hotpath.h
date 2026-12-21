/*
 * NullMoth NVIDIA driver for macOS — WindowServer 120Hz CPU Hot-Path Module
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Pure C11, bounded, thread-safe hot-path optimizations targeting the top
 * NVMTLDriver WindowServer CPU bottlenecks documented in
 * docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md:
 *   1. IOSurface fast-key 4-way set-associative lookup cache (bounded 256 slots)
 *      with strict full-key validation (ID, plane, dims, pitch, alloc size,
 *      surface/Metal pixel formats, resource options, usage, FBO, seed, epoch).
 *   2. Normalized sampler descriptor fast-key cache (bounded 64 slots).
 *   3. Render command encoder inline shadow state for O(1) redundancy elision
 *      (pipeline, viewport, scissor, cull, topology, textures, samplers, buffers).
 *   4. Bounded thread-safe encoder-state object pool (max 64) and inline
 *      4 KiB scratch bump allocator with automatic heap overflow fallback.
 *   5. Lightweight relaxed-atomic telemetry counters.
 *
 * Kill-switch: set NVMTL_WS_HOTPATH_OPT=0 (or "off"/"false") to disable all
 * fast-path caches, state elision, and inline pools immediately.
 */

#ifndef NVMTL_WS_HOTPATH_H
#define NVMTL_WS_HOTPATH_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

#ifdef __APPLE__
#include <os/lock.h>
#else
#include <pthread.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Bounded Capacity Constants ---- */
#define NVMTL_WS_SURF_CACHE_SETS       64u
#define NVMTL_WS_SURF_CACHE_WAYS       4u
#define NVMTL_WS_SURF_CACHE_CAP        (NVMTL_WS_SURF_CACHE_SETS * NVMTL_WS_SURF_CACHE_WAYS)

#define NVMTL_WS_SAMPLER_CACHE_SETS    16u
#define NVMTL_WS_SAMPLER_CACHE_WAYS    4u
#define NVMTL_WS_SAMPLER_CACHE_CAP     (NVMTL_WS_SAMPLER_CACHE_SETS * NVMTL_WS_SAMPLER_CACHE_WAYS)

#define NVMTL_WS_STAGE_VERTEX          0u
#define NVMTL_WS_STAGE_FRAGMENT        1u
#define NVMTL_WS_ENC_STAGES            2u
#define NVMTL_WS_ENC_TEX_SLOTS         16u
#define NVMTL_WS_ENC_SAMPLER_SLOTS     16u
#define NVMTL_WS_ENC_BUF_SLOTS         32u

#define NVMTL_WS_ENC_POOL_CAP          64u
#define NVMTL_WS_SCRATCH_INLINE_BYTES  4096u

/* ---- Portable Fast Lock ---- */
typedef struct nvmtl_ws_hotpath_lock {
#ifdef __APPLE__
    os_unfair_lock unfair;
#else
    pthread_mutex_t mu;
#endif
} nvmtl_ws_hotpath_lock;

/* ---- Runtime Kill-Switch (NVMTL_WS_HOTPATH_OPT) ---- */

/* Parse a raw NVMTL_WS_HOTPATH_OPT env value: returns 0 for explicit disable
 * ("0", "off", "false", "no", case-insensitive), 1 otherwise (default ON). */
int nvmtl_ws_hotpath_parse_env(const char *val);

/* Returns 1 when hot-path optimizations are enabled, 0 when disabled. */
int nvmtl_ws_hotpath_enabled(void);

/* Test/benchmark override: -1 = defer to env, 0 = force OFF, 1 = force ON. */
void nvmtl_ws_hotpath_set_enabled_override(int mode);

/* ---- Atomic Telemetry ---- */
typedef struct nvmtl_ws_hotpath_stats {
    /* IOSurface fast-key cache */
    uint64_t surf_lookups;
    uint64_t surf_hits;
    uint64_t surf_misses;
    uint64_t surf_inserts;
    uint64_t surf_evictions;
    uint64_t surf_invalidations;
    uint64_t surf_epoch_flushes;
    uint64_t surf_stale_rejects;
    uint64_t surf_identity_aliases;

    /* Sampler fast-key cache */
    uint64_t sampler_lookups;
    uint64_t sampler_hits;
    uint64_t sampler_misses;
    uint64_t sampler_inserts;
    uint64_t sampler_evictions;

    /* Render encoder redundancy elision */
    uint64_t pipe_calls;
    uint64_t pipe_elided;
    uint64_t viewport_calls;
    uint64_t viewport_elided;
    uint64_t scissor_calls;
    uint64_t scissor_elided;
    uint64_t cull_calls;
    uint64_t cull_elided;
    uint64_t topo_calls;
    uint64_t topo_elided;
    uint64_t tex_calls;
    uint64_t tex_elided;
    uint64_t sampler_bind_calls;
    uint64_t sampler_bind_elided;
    uint64_t buf_bind_calls;
    uint64_t buf_bind_elided;
    uint64_t buf_off_calls;
    uint64_t buf_off_elided;

    /* Scratch allocator & object pool */
    uint64_t scratch_inline_allocs;
    uint64_t scratch_heap_allocs;
    uint64_t scratch_bytes_inline;
    uint64_t scratch_bytes_heap;
    uint64_t pool_acquires;
    uint64_t pool_hits;
    uint64_t pool_misses;
    uint64_t pool_releases;
    uint64_t pool_drops;
} nvmtl_ws_hotpath_stats;

void nvmtl_ws_hotpath_stats_snapshot(nvmtl_ws_hotpath_stats *out);
void nvmtl_ws_hotpath_stats_reset(void);
void nvmtl_ws_hotpath_note_identity_alias(void);
void nvmtl_ws_hotpath_note_stale_reject(void);

/* Rate-limited, opt-in telemetry formatting (Wave 8B RC2). The caller owns the
 * cadence (NVMTL_WS_HOTPATH_STATS_MS, default 0 = off) and passes the current
 * nvmtl_surface_keep entry count / unique bytes / evictions so a live Phase A/B
 * can attribute surface-cache miss and eviction drops quantitatively.
 *
 * nvmtl_ws_hotpath_stats_interval_ms parses the raw env value: absent/invalid/
 * negative/non-numeric -> 0 (off); otherwise clamped to [1, 600000]. */
unsigned nvmtl_ws_hotpath_stats_interval_ms(const char *value);

/* Formats one stable, parseable line into out[cap]. Returns 1 when the whole
 * line fit, 0 otherwise (out is always NUL-terminated when cap > 0). */
int nvmtl_ws_hotpath_stats_format(const nvmtl_ws_hotpath_stats *st,
                                  uint64_t keep_entries, uint64_t keep_unique_bytes,
                                  uint64_t keep_evictions, char *out, size_t cap);

/* ---- 1. Bounded Thread-Safe IOSurface Fast-Key Cache ---- */
typedef struct nvmtl_ws_surf_key {
    uint32_t surface_id;
    uint32_t plane;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_row;
    uint32_t surf_pixel_format;
    uint32_t mtl_pixel_format;
    uint32_t resource_options;
    uint32_t usage_flags;
    uint32_t fbo;
    uint32_t surf_seed;
    uint32_t _reserved;
    uint64_t alloc_size;
    uint64_t epoch;
} nvmtl_ws_surf_key;

typedef struct nvmtl_ws_surf_entry {
    nvmtl_ws_surf_key key;
    uint64_t key_hash;
    uint64_t generation;
    uint64_t last_used;
    uint64_t user_tag;
    uint8_t valid;
} nvmtl_ws_surf_entry;

typedef struct nvmtl_ws_surf_cache {
    nvmtl_ws_hotpath_lock lock;
    nvmtl_ws_surf_entry entries[NVMTL_WS_SURF_CACHE_CAP];
    uint64_t tick;
    uint64_t next_gen;
    uint64_t epoch;
    uint32_t count;
    uint8_t epoch_valid;
    _Atomic uint64_t atomic_epoch;
    _Atomic uint32_t atomic_epoch_valid;
} nvmtl_ws_surf_cache;

uint64_t nvmtl_ws_surf_key_hash(const nvmtl_ws_surf_key *k);
int nvmtl_ws_surf_key_equal(const nvmtl_ws_surf_key *a, const nvmtl_ws_surf_key *b);

void nvmtl_ws_surf_cache_init(nvmtl_ws_surf_cache *c);
void nvmtl_ws_surf_cache_destroy(nvmtl_ws_surf_cache *c);

/* Fast lock-free check: returns 1 if the cache has already synced to `epoch`. */
int nvmtl_ws_surf_cache_epoch_matches(const nvmtl_ws_surf_cache *c, uint64_t epoch);

/* Lookup key. Returns 1 on exact hit (filling out_slot/out_gen/out_tag), 0 on miss or OPT=0. */
int nvmtl_ws_surf_cache_lookup(nvmtl_ws_surf_cache *c,
                               const nvmtl_ws_surf_key *key,
                               uint32_t *out_slot,
                               uint64_t *out_gen,
                               uint64_t *out_tag);

/* Insert or update key. Returns 1 if inserted (filling out_slot/out_gen and optional
 * eviction info), 0 if disabled or invalid arguments. */
int nvmtl_ws_surf_cache_insert(nvmtl_ws_surf_cache *c,
                               const nvmtl_ws_surf_key *key,
                               uint64_t user_tag,
                               uint32_t *out_slot,
                               uint64_t *out_gen,
                               int *out_evicted,
                               uint64_t *out_evicted_tag);

/* Invalidate a specific slot only if its generation still matches expected_gen.
 * Returns 1 if invalidated, 0 if slot was already empty or replaced. */
int nvmtl_ws_surf_cache_invalidate_slot(nvmtl_ws_surf_cache *c,
                                        uint32_t slot,
                                        uint64_t expected_gen);

/* Invalidate all entries matching surface_id. Returns number of entries removed. */
uint32_t nvmtl_ws_surf_cache_invalidate_surface(nvmtl_ws_surf_cache *c, uint32_t surface_id);

/* Retire all entries from prior epochs and record new_epoch. Returns entries cleared. */
uint32_t nvmtl_ws_surf_cache_invalidate_epoch(nvmtl_ws_surf_cache *c, uint64_t new_epoch);

/* Returns current valid entry count (always <= NVMTL_WS_SURF_CACHE_CAP). */
uint32_t nvmtl_ws_surf_cache_count(nvmtl_ws_surf_cache *c);

/* Decide whether a cached IOSurface backing can serve an identity alias view
 * directly reusing backing->_i.view without creating a new VkImageView. */
int nvmtl_ws_surf_alias_eligible(uint32_t backing_mtl_fmt,
                                 uint32_t req_mtl_fmt,
                                 int backing_has_parent,
                                 int backing_has_view,
                                 uint32_t backing_mtl_type,
                                 uint32_t backing_mips,
                                 uint32_t backing_layers,
                                 int backing_vram_on);

/* ---- 2. Bounded Thread-Safe Sampler Fast-Key Cache ---- */
typedef struct nvmtl_ws_sampler_key {
    uint32_t min_filter;
    uint32_t mag_filter;
    uint32_t mip_filter;
    uint32_t address_s;
    uint32_t address_t;
    uint32_t address_r;
    uint32_t compare_function;
    uint32_t max_anisotropy;
    uint32_t border_color;
    uint32_t lod_min_bits;
    uint32_t lod_max_bits;
    uint32_t flags; /* bit0: normalized, bit1: no_contract */
} nvmtl_ws_sampler_key;

typedef struct nvmtl_ws_sampler_entry {
    nvmtl_ws_sampler_key key;
    uint64_t key_hash;
    uint64_t generation;
    uint64_t last_used;
    uint8_t valid;
} nvmtl_ws_sampler_entry;

typedef struct nvmtl_ws_sampler_cache {
    nvmtl_ws_hotpath_lock lock;
    nvmtl_ws_sampler_entry entries[NVMTL_WS_SAMPLER_CACHE_CAP];
    uint64_t tick;
    uint64_t next_gen;
    uint32_t count;
} nvmtl_ws_sampler_cache;

uint32_t nvmtl_ws_float_bits(float v);
void nvmtl_ws_sampler_cache_init(nvmtl_ws_sampler_cache *c);
void nvmtl_ws_sampler_cache_destroy(nvmtl_ws_sampler_cache *c);
int nvmtl_ws_sampler_cache_lookup(nvmtl_ws_sampler_cache *c,
                                  const nvmtl_ws_sampler_key *key,
                                  uint32_t *out_slot,
                                  uint64_t *out_gen);
int nvmtl_ws_sampler_cache_insert(nvmtl_ws_sampler_cache *c,
                                  const nvmtl_ws_sampler_key *key,
                                  uint32_t *out_slot,
                                  uint64_t *out_gen,
                                  int *out_evicted);
uint32_t nvmtl_ws_sampler_cache_count(nvmtl_ws_sampler_cache *c);

/* ---- 3. Render Command Encoder Shadow State & Redundancy Elision ---- */
typedef struct nvmtl_ws_enc_tex_slot {
    const void *tex_ptr;
    const void *sample_view;
    const void *storage_view;
    uint64_t root_igen;
    uint32_t surf_seed;
    uint8_t valid;
} nvmtl_ws_enc_tex_slot;

typedef struct nvmtl_ws_enc_sampler_slot {
    const void *sampler_ptr;
    const void *vk_sampler;
    uint32_t lod_lo_bits;
    uint32_t lod_hi_bits;
    uint8_t valid;
} nvmtl_ws_enc_sampler_slot;

typedef struct nvmtl_ws_enc_buf_slot {
    const void *buf_ptr;
    const void *vk_buf;
    uint64_t offset;
    uint64_t size;
    uint8_t valid;
} nvmtl_ws_enc_buf_slot;

typedef struct nvmtl_ws_enc_state {
    const void *pipe_obj;
    const void *vk_pipe;
    const void *retained_pipe_obj;
    uint8_t pipe_valid;
    uint8_t pipe_is_tess;

    uint32_t vp_bits[6];
    uint8_t vp_valid;

    uint32_t sc[4];
    uint8_t sc_valid;

    int cull;
    uint8_t cull_valid;

    uint32_t topo;
    uint8_t topo_valid;

    nvmtl_ws_enc_tex_slot tex[NVMTL_WS_ENC_STAGES][NVMTL_WS_ENC_TEX_SLOTS];
    nvmtl_ws_enc_sampler_slot samp[NVMTL_WS_ENC_STAGES][NVMTL_WS_ENC_SAMPLER_SLOTS];
    nvmtl_ws_enc_buf_slot buf[NVMTL_WS_ENC_STAGES][NVMTL_WS_ENC_BUF_SLOTS];
} nvmtl_ws_enc_state;

void nvmtl_ws_enc_state_reset(nvmtl_ws_enc_state *s);

/* All nvmtl_ws_enc_set_* functions return:
 *   1 -> state changed (or OPT=0): caller MUST emit underlying driver/Vulkan state
 *   0 -> exact match while OPT=1: caller may elide the redundant call */
int nvmtl_ws_enc_set_pipeline(nvmtl_ws_enc_state *s,
                              const void *pipe_obj,
                              const void *vk_pipe,
                              int is_tess);
int nvmtl_ws_enc_mark_pipeline_retained(nvmtl_ws_enc_state *s, const void *pipe_obj);
int nvmtl_ws_enc_set_viewport(nvmtl_ws_enc_state *s,
                              float x, float y, float w, float h, float zn, float zf);
int nvmtl_ws_enc_set_scissor(nvmtl_ws_enc_state *s,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int nvmtl_ws_enc_set_cull(nvmtl_ws_enc_state *s, int cull_bits);
int nvmtl_ws_enc_set_topology(nvmtl_ws_enc_state *s, uint32_t mtl_prim_type);
int nvmtl_ws_enc_set_texture(nvmtl_ws_enc_state *s,
                             uint32_t stage, uint32_t slot,
                             const void *tex_ptr,
                             const void *sample_view,
                             const void *storage_view,
                             uint64_t root_igen,
                             uint32_t surf_seed);
int nvmtl_ws_enc_set_sampler(nvmtl_ws_enc_state *s,
                             uint32_t stage, uint32_t slot,
                             const void *sampler_ptr,
                             const void *vk_sampler,
                             float lod_lo, float lod_hi);
int nvmtl_ws_enc_set_buffer(nvmtl_ws_enc_state *s,
                            uint32_t stage, uint32_t slot,
                            const void *buf_ptr,
                            const void *vk_buf,
                            uint64_t offset, uint64_t size);
int nvmtl_ws_enc_set_buffer_offset(nvmtl_ws_enc_state *s,
                                   uint32_t stage, uint32_t slot,
                                   uint64_t offset);

/* Invalidation hooks to guarantee shadow state never drifts stale. */
void nvmtl_ws_enc_invalidate_texture(nvmtl_ws_enc_state *s, uint32_t stage, uint32_t slot);
void nvmtl_ws_enc_invalidate_sampler(nvmtl_ws_enc_state *s, uint32_t stage, uint32_t slot);
void nvmtl_ws_enc_invalidate_buffer(nvmtl_ws_enc_state *s, uint32_t stage, uint32_t slot);
void nvmtl_ws_enc_invalidate_stage_tex_samp(nvmtl_ws_enc_state *s, uint32_t stage);
void nvmtl_ws_enc_invalidate_topology(nvmtl_ws_enc_state *s);

/* ---- 4. Bounded Thread-Safe Encoder State Pool ---- */
typedef struct nvmtl_ws_enc_pool {
    nvmtl_ws_hotpath_lock lock;
    nvmtl_ws_enc_state *items[NVMTL_WS_ENC_POOL_CAP];
    uint32_t count;
} nvmtl_ws_enc_pool;

void nvmtl_ws_enc_pool_init(nvmtl_ws_enc_pool *p);
void nvmtl_ws_enc_pool_drain(nvmtl_ws_enc_pool *p);
void nvmtl_ws_enc_pool_destroy(nvmtl_ws_enc_pool *p);
nvmtl_ws_enc_state *nvmtl_ws_enc_pool_acquire(nvmtl_ws_enc_pool *p);
void nvmtl_ws_enc_pool_release(nvmtl_ws_enc_pool *p, nvmtl_ws_enc_state *s);
uint32_t nvmtl_ws_enc_pool_count(nvmtl_ws_enc_pool *p);

/* Process-global default encoder state pool (lazy-initialized, thread-safe). */
nvmtl_ws_enc_pool *nvmtl_ws_default_enc_pool(void);

/* ---- 5. Inline Small-Allocation Scratch Arena with Heap Fallback ---- */
typedef struct nvmtl_ws_scratch_node {
    struct nvmtl_ws_scratch_node *next;
    size_t size;
} nvmtl_ws_scratch_node;

typedef struct nvmtl_ws_scratch {
    _Alignas(16) uint8_t inline_buf[NVMTL_WS_SCRATCH_INLINE_BYTES];
    size_t inline_used;
    nvmtl_ws_scratch_node *overflow_head;
    uint32_t overflow_count;
} nvmtl_ws_scratch;

void nvmtl_ws_scratch_init(nvmtl_ws_scratch *sc);
void *nvmtl_ws_scratch_alloc(nvmtl_ws_scratch *sc, size_t size, size_t align);
void nvmtl_ws_scratch_reset(nvmtl_ws_scratch *sc);
void nvmtl_ws_scratch_destroy(nvmtl_ws_scratch *sc);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_WS_HOTPATH_H */
