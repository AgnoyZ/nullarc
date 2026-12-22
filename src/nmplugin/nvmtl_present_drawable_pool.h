/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_present_drawable_pool.h - Wave 14 (W14-NM2 / Item 250) bounded
 * multi-frame CAMetalLayer drawable / SurfaceShare present lifecycle tracker.
 *
 * A CAMetalLayer rotates a small pool of IOSurface-backed drawables and
 * reallocates them when the layer resizes. This tracker owns the per-drawable
 * identity cache for the opt-in native present path:
 *
 *   - exact identity match only: (surface_id, plane, width, height,
 *     bytes_per_row, gpu_va, length, share_cookie, format, tiling). A resize
 *     or IOSurface reallocation that reuses a surface id with different
 *     geometry/cookie/VA retires the stale slot and records a stale_rejects
 *     hit, so a stale descriptor can never be presented.
 *   - bounded live entries: at most `capacity` (default 8, max 8) drawable
 *     identities are live at once; the LRU slot is evicted when full.
 *   - monotonic 64-bit fence sequence per present (never reuses a sequence
 *     value across back-to-back frames).
 *   - deterministic teardown: retire_surface() on drawable texture dealloc and
 *     retire_all() on device teardown return live to 0.
 *
 * Pure C11 + pthreads; zero Metal/IOSurface/IOKit calls.
 */
#ifndef NVMTL_PRESENT_DRAWABLE_POOL_H
#define NVMTL_PRESENT_DRAWABLE_POOL_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_present_iosurface.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_PRESENT_POOL_MAX_SLOTS 8u
#define NVMTL_PRESENT_POOL_DEFAULT_CAPACITY 4u

typedef struct {
    uint32_t surface_id;
    uint32_t plane;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_row;
    uint64_t gpu_va;
    uint64_t length;
    uint64_t share_cookie;
    nvmtl_present_format format;
    uint32_t tiling;
} nvmtl_present_identity;

typedef struct {
    uint64_t exports;        /* new drawable identities admitted */
    uint64_t releases;       /* slots retired (resize / evict / teardown) */
    uint64_t stale_rejects;  /* same surface id, changed geometry/cookie/VA */
    uint64_t evictions;      /* LRU evictions at capacity */
    uint64_t updates;        /* exact-identity reuses (steady-state frames) */
    uint32_t live;           /* currently live drawable identities */
    uint32_t peak_live;      /* max live over the pool lifetime */
    uint32_t capacity;       /* configured bound */
    uint64_t last_fence_seq; /* most recently assigned monotonic fence seq */
} nvmtl_present_pool_stats;

typedef struct {
    int                  in_use;
    nvmtl_present_identity id;
    uint64_t             frame_seq;
    uint64_t             last_touch;
    uint64_t             fence_seq;
} nvmtl_present_pool_slot;

typedef struct {
    pthread_mutex_t            lock;
    uint32_t                   capacity;
    uint64_t                   frame_counter;
    uint64_t                   fence_counter;
    nvmtl_present_pool_stats   stats;
    nvmtl_present_pool_slot    slots[NVMTL_PRESENT_POOL_MAX_SLOTS];
} nvmtl_present_drawable_pool;

/* Initialize a pool with `capacity` slots (0 -> default 4, clamped to 1..8). */
void nvmtl_present_pool_init(nvmtl_present_drawable_pool *pool, uint32_t capacity);

/* Validate one identity using the same fail-closed rules as the present
 * descriptor validator. Returns 1 valid, 0 refused. */
int nvmtl_present_identity_valid(const nvmtl_present_identity *id);

/* Build a present identity from a validated descriptor. Returns 1 on success. */
int nvmtl_present_identity_from_desc(const nvmtl_present_desc *desc, nvmtl_present_identity *out);

/* Acquire/update the slot for `id` and assign a monotonic fence sequence.
 * Returns 0 on success (out_slot / out_fence_seq optional), -1 on invalid id. */
int nvmtl_present_pool_acquire(nvmtl_present_drawable_pool *pool,
                               const nvmtl_present_identity *id,
                               uint64_t *out_fence_seq, uint32_t *out_slot);

/* Exact-identity lookup. Returns 1 when live and stores its fence seq; 0 when
 * absent or stale (never returns a descriptor whose geometry differs). */
int nvmtl_present_pool_lookup(nvmtl_present_drawable_pool *pool,
                              const nvmtl_present_identity *id,
                              uint64_t *out_fence_seq);

/* Retire every live slot matching (surface_id, plane). Returns count retired. */
uint32_t nvmtl_present_pool_retire_surface(nvmtl_present_drawable_pool *pool,
                                           uint32_t surface_id, uint32_t plane);

/* Retire one slot index. Returns 1 when retired. */
int nvmtl_present_pool_retire_slot(nvmtl_present_drawable_pool *pool, uint32_t slot);

/* Retire every live slot (device/layer teardown). Returns count retired and
 * leaves live == 0. */
uint32_t nvmtl_present_pool_retire_all(nvmtl_present_drawable_pool *pool);

void nvmtl_present_pool_get_stats(nvmtl_present_drawable_pool *pool,
                                  nvmtl_present_pool_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_PRESENT_DRAWABLE_POOL_H */
