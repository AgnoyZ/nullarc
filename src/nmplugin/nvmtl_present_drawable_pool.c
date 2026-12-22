/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_present_drawable_pool.c - Wave 14 (W14-NM2 / Item 250) bounded
 * multi-frame drawable / resize present lifecycle tracker.
 *
 * Pure C11 + pthreads; zero Metal/IOSurface/IOKit calls.
 */
#include "nvmtl_present_drawable_pool.h"

#include <string.h>

int nvmtl_present_identity_valid(const nvmtl_present_identity *id)
{
    if (!id) return 0;
    if (id->surface_id == 0u) return 0;
    if (id->plane != 0u) return 0;
    if (id->width == 0u || id->height == 0u ||
        id->width > NVMTL_PRESENT_MAX_DIM || id->height > NVMTL_PRESENT_MAX_DIM)
        return 0;
    const uint32_t bpp = nvmtl_present_format_bpp(id->format);
    if (bpp == 0u) return 0;
    if (id->bytes_per_row == 0u ||
        (id->bytes_per_row % NVMTL_PRESENT_PITCH_ALIGN) != 0u ||
        (id->bytes_per_row % bpp) != 0u ||
        (uint64_t)id->bytes_per_row < (uint64_t)id->width * (uint64_t)bpp ||
        (id->bytes_per_row / bpp) > NVMTL_PRESENT_MAX_DIM)
        return 0;
    if (id->gpu_va == 0ull || (id->gpu_va & (NVMTL_PRESENT_VA_ALIGN - 1ull)) != 0ull ||
        !nvmtl_present_va_canonical(id->gpu_va))
        return 0;
    const uint64_t required = (uint64_t)id->bytes_per_row * (uint64_t)id->height;
    if (id->length == 0ull || id->length < required) return 0;
    if (id->share_cookie == 0ull) return 0;
    if (id->tiling != (uint32_t)NVMTL_PRESENT_TILING_LINEAR) return 0;
    return 1;
}

int nvmtl_present_identity_from_desc(const nvmtl_present_desc *desc, nvmtl_present_identity *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (!desc) return 0;
    if (nvmtl_present_validate_desc(desc, NULL) != NVMTL_PRESENT_REJECT_NONE) return 0;
    out->surface_id = desc->surface_id;
    out->plane = desc->plane;
    out->width = desc->width;
    out->height = desc->height;
    out->bytes_per_row = desc->bytes_per_row;
    out->gpu_va = desc->gpu_va;
    out->length = desc->length;
    out->share_cookie = desc->share_cookie;
    out->format = desc->format;
    out->tiling = desc->tiling;
    return 1;
}

static int present_identity_exact(const nvmtl_present_identity *a, const nvmtl_present_identity *b)
{
    return a->surface_id == b->surface_id &&
           a->plane == b->plane &&
           a->width == b->width &&
           a->height == b->height &&
           a->bytes_per_row == b->bytes_per_row &&
           a->gpu_va == b->gpu_va &&
           a->length == b->length &&
           a->share_cookie == b->share_cookie &&
           a->format == b->format &&
           a->tiling == b->tiling;
}

void nvmtl_present_pool_init(nvmtl_present_drawable_pool *pool, uint32_t capacity)
{
    if (!pool) return;
    memset(pool, 0, sizeof *pool);
    pthread_mutex_init(&pool->lock, NULL);
    if (capacity == 0u) capacity = NVMTL_PRESENT_POOL_DEFAULT_CAPACITY;
    if (capacity > NVMTL_PRESENT_POOL_MAX_SLOTS) capacity = NVMTL_PRESENT_POOL_MAX_SLOTS;
    pool->capacity = capacity;
    pool->stats.capacity = capacity;
}

static uint64_t present_next_fence_locked(nvmtl_present_drawable_pool *pool)
{
    pool->fence_counter++;
    if (pool->fence_counter == 0ull) pool->fence_counter++;
    pool->stats.last_fence_seq = pool->fence_counter;
    return pool->fence_counter;
}

static void present_pool_retire_slot_locked(nvmtl_present_drawable_pool *pool,
                                            nvmtl_present_pool_slot *slot)
{
    if (!slot || !slot->in_use) return;
    memset(slot, 0, sizeof *slot);
    if (pool->stats.live > 0u) pool->stats.live--;
    pool->stats.releases++;
}

int nvmtl_present_pool_acquire(nvmtl_present_drawable_pool *pool,
                               const nvmtl_present_identity *id,
                               uint64_t *out_fence_seq, uint32_t *out_slot)
{
    if (out_fence_seq) *out_fence_seq = 0ull;
    if (out_slot) *out_slot = UINT32_MAX;
    if (!pool || !id || !nvmtl_present_identity_valid(id)) return -1;

    pthread_mutex_lock(&pool->lock);
    if (pool->capacity == 0u) {
        pthread_mutex_unlock(&pool->lock);
        return -1;
    }

    /* 1. Exact identity reuse, or stale retirement for the same (surface, plane). */
    int free_idx = -1;
    for (uint32_t i = 0u; i < pool->capacity; i++) {
        nvmtl_present_pool_slot *s = &pool->slots[i];
        if (!s->in_use) {
            if (free_idx < 0) free_idx = (int)i;
            continue;
        }
        if (present_identity_exact(&s->id, id)) {
            s->frame_seq = ++pool->frame_counter;
            s->last_touch = s->frame_seq;
            s->fence_seq = present_next_fence_locked(pool);
            pool->stats.updates++;
            const uint64_t fseq = s->fence_seq;
            const uint32_t idx = i;
            pthread_mutex_unlock(&pool->lock);
            if (out_fence_seq) *out_fence_seq = fseq;
            if (out_slot) *out_slot = idx;
            return 0;
        }
        if (s->id.surface_id == id->surface_id && s->id.plane == id->plane) {
            /* Same IOSurface id, different geometry/cookie/VA: a resize or
             * backing reallocation. Retire the stale slot; never reuse it. */
            present_pool_retire_slot_locked(pool, s);
            pool->stats.stale_rejects++;
            if (free_idx < 0) free_idx = (int)i;
        }
    }

    /* 2. Free slot or LRU eviction at capacity. */
    int target = free_idx;
    if (target < 0) {
        uint64_t best = UINT64_MAX;
        for (uint32_t i = 0u; i < pool->capacity; i++) {
            nvmtl_present_pool_slot *s = &pool->slots[i];
            if (s->in_use && s->last_touch <= best) {
                best = s->last_touch;
                target = (int)i;
            }
        }
        if (target < 0) {
            pthread_mutex_unlock(&pool->lock);
            return -1;
        }
        present_pool_retire_slot_locked(pool, &pool->slots[target]);
        pool->stats.evictions++;
    }

    nvmtl_present_pool_slot *dst = &pool->slots[target];
    memset(dst, 0, sizeof *dst);
    dst->in_use = 1;
    dst->id = *id;
    dst->frame_seq = ++pool->frame_counter;
    dst->last_touch = dst->frame_seq;
    dst->fence_seq = present_next_fence_locked(pool);
    pool->stats.exports++;
    pool->stats.live++;
    if (pool->stats.live > pool->stats.peak_live) pool->stats.peak_live = pool->stats.live;
    const uint64_t fseq = dst->fence_seq;
    pthread_mutex_unlock(&pool->lock);
    if (out_fence_seq) *out_fence_seq = fseq;
    if (out_slot) *out_slot = (uint32_t)target;
    return 0;
}

int nvmtl_present_pool_lookup(nvmtl_present_drawable_pool *pool,
                              const nvmtl_present_identity *id,
                              uint64_t *out_fence_seq)
{
    if (out_fence_seq) *out_fence_seq = 0ull;
    if (!pool || !id) return 0;
    int found = 0;
    pthread_mutex_lock(&pool->lock);
    for (uint32_t i = 0u; i < pool->capacity; i++) {
        const nvmtl_present_pool_slot *s = &pool->slots[i];
        if (s->in_use && present_identity_exact(&s->id, id)) {
            if (out_fence_seq) *out_fence_seq = s->fence_seq;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&pool->lock);
    return found;
}

uint32_t nvmtl_present_pool_retire_surface(nvmtl_present_drawable_pool *pool,
                                           uint32_t surface_id, uint32_t plane)
{
    if (!pool || surface_id == 0u) return 0u;
    uint32_t retired = 0u;
    pthread_mutex_lock(&pool->lock);
    for (uint32_t i = 0u; i < pool->capacity; i++) {
        nvmtl_present_pool_slot *s = &pool->slots[i];
        if (s->in_use && s->id.surface_id == surface_id && s->id.plane == plane) {
            present_pool_retire_slot_locked(pool, s);
            retired++;
        }
    }
    pthread_mutex_unlock(&pool->lock);
    return retired;
}

int nvmtl_present_pool_retire_slot(nvmtl_present_drawable_pool *pool, uint32_t slot)
{
    if (!pool || slot >= pool->capacity) return 0;
    pthread_mutex_lock(&pool->lock);
    const int was = pool->slots[slot].in_use;
    present_pool_retire_slot_locked(pool, &pool->slots[slot]);
    pthread_mutex_unlock(&pool->lock);
    return was;
}

uint32_t nvmtl_present_pool_retire_all(nvmtl_present_drawable_pool *pool)
{
    if (!pool) return 0u;
    uint32_t retired = 0u;
    pthread_mutex_lock(&pool->lock);
    for (uint32_t i = 0u; i < pool->capacity; i++) {
        if (pool->slots[i].in_use) {
            present_pool_retire_slot_locked(pool, &pool->slots[i]);
            retired++;
        }
    }
    pthread_mutex_unlock(&pool->lock);
    return retired;
}

void nvmtl_present_pool_get_stats(nvmtl_present_drawable_pool *pool,
                                  nvmtl_present_pool_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!pool) return;
    pthread_mutex_lock(&pool->lock);
    *out = pool->stats;
    pthread_mutex_unlock(&pool->lock);
}
