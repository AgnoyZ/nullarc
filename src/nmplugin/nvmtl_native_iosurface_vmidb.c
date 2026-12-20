/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_iosurface_vmidb.c - Wave 7A / P10-3a (Item 198):
 * Bounded, thread-safe IOSurface -> VMID-B BO Import Cache & Lifecycle Manager.
 *
 * Pure C11 + POSIX pthreads. ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime,
 * ZERO direct IOKit calls.
 */
#include "nvmtl_native_iosurface_vmidb.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal Entry & Cache Structs ----------------------------------------------------------------------------- */

typedef struct {
    int                     in_use;
    int                     retired;
    uint64_t                entry_id;
    uint64_t                last_use_tick;
    uint32_t                refcount;

    /* Identity key */
    uint32_t                surface_id;
    uint32_t                plane;
    uint32_t                generation;
    uint32_t                width;
    uint32_t                height;
    uint32_t                row_pitch_bytes;
    uint64_t                alloc_bytes;
    nvmtl_g1_pixel_format   format;

    /* Imported VMID-B backing */
    uint32_t                bo_handle;
    uint64_t                gpu_va;
    uint64_t                imported_bytes;
} iosurf_vmidb_slot;

struct nvmtl_iosurface_vmidb_cache {
    pthread_mutex_t          lock;
    nvmtl_iosurface_vmidb_ops ops;
    uint32_t                 capacity;
    iosurf_vmidb_slot       *slots;
    uint64_t                 lru_clock;
    uint64_t                 next_entry_id;
    nvmtl_iosurface_vmidb_stats stats;
};

/* ---- Pure Helpers ----------------------------------------------------------------------------------------------- */

static int iosurf_va_is_canonical_48(uint64_t va)
{
    const uint64_t top = va >> 48;
    const uint64_t bit47 = (va >> 47) & 1ull;
    if (bit47 == 0ull) return top == 0ull;
    return top == 0xFFFFull;
}

static uint64_t iosurf_align_up(uint64_t v, uint64_t align)
{
    if (align <= 1ull) return v;
    if (v > UINT64_MAX - (align - 1ull)) return 0ull;
    return (v + (align - 1ull)) & ~(align - 1ull);
}

static int iosurf_ranges_overlap(uint64_t a_start, uint64_t a_size, uint64_t b_start, uint64_t b_size)
{
    if (a_start == 0ull || a_size == 0ull || b_start == 0ull || b_size == 0ull) return 0;
    const uint64_t a_end = (a_start > UINT64_MAX - a_size) ? UINT64_MAX : (a_start + a_size);
    const uint64_t b_end = (b_start > UINT64_MAX - b_size) ? UINT64_MAX : (b_start + b_size);
    return (a_start < b_end) && (b_start < a_end);
}

static int iosurf_key_matches(const iosurf_vmidb_slot *s, const nvmtl_iosurface_vmidb_desc *d)
{
    return s->surface_id == d->surface_id &&
           s->plane == d->plane &&
           s->generation == d->generation &&
           s->width == d->width &&
           s->height == d->height &&
           s->row_pitch_bytes == d->row_pitch_bytes &&
           s->alloc_bytes == d->alloc_bytes &&
           s->format == d->format;
}

uint64_t nvmtl_iosurface_vmidb_status_to_g1_fb(nvmtl_iosurface_vmidb_status st)
{
    switch (st) {
    case NVMTL_IOSURF_VMIDB_OK:
        return NVMTL_G1_FB_NONE;
    case NVMTL_IOSURF_VMIDB_ERR_NONLINEAR:
        return NVMTL_G1_FB_TILED_SURFACE | NVMTL_G1_FB_NO_VMIDB_VA;
    case NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_FMT:
        return NVMTL_G1_FB_UNSUPPORTED_FMT | NVMTL_G1_FB_NO_VMIDB_VA;
    case NVMTL_IOSURF_VMIDB_ERR_NOT_IOSURFACE:
    case NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_PLANE:
    case NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY:
    case NVMTL_IOSURF_VMIDB_ERR_CACHE_FULL:
        return NVMTL_G1_FB_UNSUPPORTED_LAYOUT | NVMTL_G1_FB_NO_VMIDB_VA;
    case NVMTL_IOSURF_VMIDB_ERR_VMID_POISON:
        return NVMTL_G1_FB_VMID_A_POISON | NVMTL_G1_FB_NO_VMIDB_VA;
    case NVMTL_IOSURF_VMIDB_ERR_NO_TRANSPORT:
    case NVMTL_IOSURF_VMIDB_ERR_IMPORT_FAILED:
    case NVMTL_IOSURF_VMIDB_ERR_BAD_VA:
        return NVMTL_G1_FB_NO_VMIDB_VA;
    case NVMTL_IOSURF_VMIDB_ERR_INVALID:
    default:
        return NVMTL_G1_FB_NULL_OR_MALFORMED | NVMTL_G1_FB_NO_VMIDB_VA;
    }
}

const char *nvmtl_iosurface_vmidb_status_name(nvmtl_iosurface_vmidb_status st)
{
    switch (st) {
    case NVMTL_IOSURF_VMIDB_OK:                    return "ok";
    case NVMTL_IOSURF_VMIDB_ERR_INVALID:           return "invalid";
    case NVMTL_IOSURF_VMIDB_ERR_NOT_IOSURFACE:     return "not_iosurface";
    case NVMTL_IOSURF_VMIDB_ERR_NONLINEAR:         return "nonlinear";
    case NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_PLANE: return "unsupported_plane";
    case NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_FMT:   return "unsupported_format";
    case NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY:      return "bad_geometry";
    case NVMTL_IOSURF_VMIDB_ERR_NO_TRANSPORT:      return "no_transport";
    case NVMTL_IOSURF_VMIDB_ERR_IMPORT_FAILED:     return "import_failed";
    case NVMTL_IOSURF_VMIDB_ERR_BAD_VA:            return "bad_va";
    case NVMTL_IOSURF_VMIDB_ERR_VMID_POISON:       return "vmid_poison";
    case NVMTL_IOSURF_VMIDB_ERR_CACHE_FULL:        return "cache_full";
    default:                                       return "unknown";
    }
}

void nvmtl_iosurface_vmidb_desc_from_g1_surface(const nvmtl_g1_surface_desc *surf,
                                                nvmtl_iosurface_vmidb_desc *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!surf) return;
    out->surface_id = surf->surface_id;
    out->plane = surf->plane;
    out->generation = surf->generation;
    out->width = surf->width;
    out->height = surf->height;
    out->row_pitch_bytes = surf->row_pitch_bytes;
    out->alloc_bytes = surf->alloc_bytes;
    out->format = surf->format;
    out->tiling = surf->tiling;
    out->is_iosurface = surf->is_iosurface;
    out->vmid_a_va = surf->vmid_a_va;
}

static void iosurf_free_slot_locked(nvmtl_iosurface_vmidb_cache *cache, iosurf_vmidb_slot *slot)
{
    if (!slot->in_use) return;
    const uint32_t handle = slot->bo_handle;
    if (handle != 0u && cache->ops.bo_free) {
        (void)cache->ops.bo_free(cache->ops.ctx, handle);
        cache->stats.bo_frees++;
    }
    if (slot->refcount > 0u && cache->stats.pinned_entries > 0u)
        cache->stats.pinned_entries--;
    if (cache->stats.live_entries > 0u)
        cache->stats.live_entries--;
    memset(slot, 0, sizeof *slot);
}

static nvmtl_iosurface_vmidb_status iosurf_validate_desc_locked(nvmtl_iosurface_vmidb_cache *cache,
                                                                const nvmtl_iosurface_vmidb_desc *d,
                                                                uint64_t *out_import_bytes)
{
    if (!d) return NVMTL_IOSURF_VMIDB_ERR_INVALID;
    if (!d->is_iosurface) {
        cache->stats.geometry_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_NOT_IOSURFACE;
    }
    if (d->tiling != NVMTL_G1_TILING_LINEAR_IOSURFACE) {
        cache->stats.nonlinear_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_NONLINEAR;
    }
    if (d->surface_id == 0u) {
        cache->stats.geometry_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_INVALID;
    }
    if (d->plane != 0u) {
        cache->stats.plane_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_PLANE;
    }
    const uint32_t bpp = nvmtl_g1_format_bpp(d->format);
    if (bpp == 0u || d->format == NVMTL_G1_FMT_INVALID || d->format == NVMTL_G1_FMT_OTHER) {
        cache->stats.format_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_FMT;
    }
    if (d->width == 0u || d->height == 0u ||
        d->width > NVMTL_G1_SURF_MAX_DIM || d->height > NVMTL_G1_SURF_MAX_DIM) {
        cache->stats.geometry_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY;
    }
    if (d->row_pitch_bytes == 0u ||
        (d->row_pitch_bytes & (NVMTL_G1_SURF_PITCH_ALIGN - 1u)) != 0u ||
        (d->row_pitch_bytes % bpp) != 0u) {
        cache->stats.geometry_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY;
    }
    const uint64_t min_row = (uint64_t)d->width * (uint64_t)bpp;
    if ((uint64_t)d->row_pitch_bytes < min_row ||
        (d->row_pitch_bytes / bpp) > NVMTL_G1_SURF_MAX_DIM) {
        cache->stats.geometry_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY;
    }
    const uint64_t required = (uint64_t)d->row_pitch_bytes * (uint64_t)d->height;
    if (required == 0ull || d->alloc_bytes < required || d->alloc_bytes > NVMTL_IOSURF_VMIDB_MAX_BYTES) {
        cache->stats.geometry_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY;
    }
    const uint64_t import_bytes = iosurf_align_up(d->alloc_bytes, NVMTL_IOSURF_VMIDB_PAGE_ALIGN);
    if (import_bytes == 0ull || import_bytes > NVMTL_IOSURF_VMIDB_MAX_BYTES) {
        cache->stats.geometry_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY;
    }
    if (!cache->ops.bo_import_iosurface || !cache->ops.bo_free) {
        cache->stats.no_transport_rejects++;
        return NVMTL_IOSURF_VMIDB_ERR_NO_TRANSPORT;
    }
    *out_import_bytes = import_bytes;
    return NVMTL_IOSURF_VMIDB_OK;
}

/* ---- Public Lifecycle & Operations ------------------------------------------------------------------------------ */

nvmtl_iosurface_vmidb_cache *nvmtl_iosurface_vmidb_cache_create(const nvmtl_iosurface_vmidb_ops *ops,
                                                                uint32_t max_entries)
{
    uint32_t cap = max_entries ? max_entries : NVMTL_IOSURF_VMIDB_DEFAULT_CAPACITY;
    if (cap > NVMTL_IOSURF_VMIDB_MAX_CAPACITY) cap = NVMTL_IOSURF_VMIDB_MAX_CAPACITY;

    nvmtl_iosurface_vmidb_cache *cache = (nvmtl_iosurface_vmidb_cache *)calloc(1u, sizeof *cache);
    if (!cache) return NULL;
    if (pthread_mutex_init(&cache->lock, NULL) != 0) {
        free(cache);
        return NULL;
    }
    cache->slots = (iosurf_vmidb_slot *)calloc((size_t)cap, sizeof *cache->slots);
    if (!cache->slots) {
        pthread_mutex_destroy(&cache->lock);
        free(cache);
        return NULL;
    }
    if (ops) cache->ops = *ops;
    cache->capacity = cap;
    cache->stats.capacity = cap;
    return cache;
}

void nvmtl_iosurface_vmidb_cache_destroy(nvmtl_iosurface_vmidb_cache *cache)
{
    if (!cache) return;
    pthread_mutex_lock(&cache->lock);
    if (cache->slots) {
        for (uint32_t i = 0u; i < cache->capacity; i++) {
            if (cache->slots[i].in_use) {
                iosurf_free_slot_locked(cache, &cache->slots[i]);
            }
        }
        free(cache->slots);
        cache->slots = NULL;
    }
    pthread_mutex_unlock(&cache->lock);
    pthread_mutex_destroy(&cache->lock);
    memset(cache, 0, sizeof *cache);
    free(cache);
}

nvmtl_iosurface_vmidb_status nvmtl_iosurface_vmidb_acquire(nvmtl_iosurface_vmidb_cache *cache,
                                                           const nvmtl_iosurface_vmidb_desc *desc,
                                                           nvmtl_iosurface_vmidb_lease *out_lease,
                                                           uint64_t *out_fb_mask)
{
    if (out_lease) memset(out_lease, 0, sizeof *out_lease);
    if (out_fb_mask) *out_fb_mask = NVMTL_G1_FB_NONE;
    if (!cache || !desc || !out_lease) {
        if (out_fb_mask) *out_fb_mask = nvmtl_iosurface_vmidb_status_to_g1_fb(NVMTL_IOSURF_VMIDB_ERR_INVALID);
        return NVMTL_IOSURF_VMIDB_ERR_INVALID;
    }

    pthread_mutex_lock(&cache->lock);

    uint64_t import_bytes = 0ull;
    const nvmtl_iosurface_vmidb_status vst = iosurf_validate_desc_locked(cache, desc, &import_bytes);
    if (vst != NVMTL_IOSURF_VMIDB_OK) {
        pthread_mutex_unlock(&cache->lock);
        if (out_fb_mask) *out_fb_mask = nvmtl_iosurface_vmidb_status_to_g1_fb(vst);
        return vst;
    }

    /* 1. Exact cache hit check + stale generation/geometry retirement for same (surface_id, plane). */
    int free_idx = -1;
    for (uint32_t i = 0u; i < cache->capacity; i++) {
        iosurf_vmidb_slot *s = &cache->slots[i];
        if (!s->in_use) {
            if (free_idx < 0) free_idx = (int)i;
            continue;
        }
        if (s->retired) continue;
        if (iosurf_key_matches(s, desc)) {
            /* Guard against VMID-A poison even on cache hit (caller may have updated vmid_a_va). */
            if (desc->vmid_a_va != 0ull &&
                iosurf_ranges_overlap(s->gpu_va, s->imported_bytes, desc->vmid_a_va, desc->alloc_bytes)) {
                cache->stats.poison_rejects++;
                pthread_mutex_unlock(&cache->lock);
                if (out_fb_mask)
                    *out_fb_mask = nvmtl_iosurface_vmidb_status_to_g1_fb(NVMTL_IOSURF_VMIDB_ERR_VMID_POISON);
                return NVMTL_IOSURF_VMIDB_ERR_VMID_POISON;
            }
            if (s->refcount == 0u) cache->stats.pinned_entries++;
            s->refcount++;
            s->last_use_tick = ++cache->lru_clock;
            cache->stats.cache_hits++;
            out_lease->entry_id = s->entry_id;
            out_lease->bo_handle = s->bo_handle;
            out_lease->surface_id = s->surface_id;
            out_lease->plane = s->plane;
            out_lease->generation = s->generation;
            out_lease->gpu_va = s->gpu_va;
            out_lease->imported_bytes = s->imported_bytes;
            pthread_mutex_unlock(&cache->lock);
            return NVMTL_IOSURF_VMIDB_OK;
        }
        if (s->surface_id == desc->surface_id && s->plane == desc->plane) {
            /* Backing generation or geometry changed for this surface/plane: retire stale entry. */
            s->retired = 1;
            cache->stats.stale_invalidations++;
            if (s->refcount == 0u) {
                iosurf_free_slot_locked(cache, s);
                if (free_idx < 0) free_idx = (int)i;
            }
        }
    }

    cache->stats.cache_misses++;

    /* 2. Find a free slot or evict the least-recently-used unpinned entry. */
    int target_idx = free_idx;
    if (target_idx < 0) {
        uint64_t best_tick = UINT64_MAX;
        for (uint32_t i = 0u; i < cache->capacity; i++) {
            const iosurf_vmidb_slot *s = &cache->slots[i];
            if (s->in_use && s->refcount == 0u && s->last_use_tick <= best_tick) {
                best_tick = s->last_use_tick;
                target_idx = (int)i;
            }
        }
        if (target_idx < 0) {
            cache->stats.cache_full_rejects++;
            pthread_mutex_unlock(&cache->lock);
            if (out_fb_mask)
                *out_fb_mask = nvmtl_iosurface_vmidb_status_to_g1_fb(NVMTL_IOSURF_VMIDB_ERR_CACHE_FULL);
            return NVMTL_IOSURF_VMIDB_ERR_CACHE_FULL;
        }
        iosurf_free_slot_locked(cache, &cache->slots[target_idx]);
        cache->stats.evictions++;
    }

    /* 3. Perform real selector-23 SURF_SHARE IMPORT + GEMVA MAP via the transport vtable. */
    uint32_t bo_handle = 0u;
    uint64_t gpu_va = 0ull;
    const int irc = cache->ops.bo_import_iosurface(
        cache->ops.ctx,
        desc->surface_id,
        import_bytes,
        NVMTL_IOSURF_VMIDB_PAGE_ALIGN,
        NVMTL_IOSURF_VMIDB_BO_FLAG_IOSURFACE,
        &bo_handle,
        &gpu_va);
    if (irc != 0) {
        cache->stats.import_failures++;
        pthread_mutex_unlock(&cache->lock);
        if (out_fb_mask)
            *out_fb_mask = nvmtl_iosurface_vmidb_status_to_g1_fb(NVMTL_IOSURF_VMIDB_ERR_IMPORT_FAILED);
        return NVMTL_IOSURF_VMIDB_ERR_IMPORT_FAILED;
    }

    /* 4. Post-import VA & isolation validation; roll back BO immediately on any refusal (0 leaks). */
    if (bo_handle == 0u || gpu_va == 0ull ||
        (gpu_va & (NVMTL_G1_SURF_VA_ALIGN - 1ull)) != 0ull ||
        !iosurf_va_is_canonical_48(gpu_va) ||
        gpu_va > UINT64_MAX - import_bytes) {
        if (bo_handle != 0u) {
            (void)cache->ops.bo_free(cache->ops.ctx, bo_handle);
            cache->stats.bo_frees++;
        }
        cache->stats.bad_va_rejects++;
        pthread_mutex_unlock(&cache->lock);
        if (out_fb_mask)
            *out_fb_mask = nvmtl_iosurface_vmidb_status_to_g1_fb(NVMTL_IOSURF_VMIDB_ERR_BAD_VA);
        return NVMTL_IOSURF_VMIDB_ERR_BAD_VA;
    }
    if (desc->vmid_a_va != 0ull &&
        iosurf_ranges_overlap(gpu_va, import_bytes, desc->vmid_a_va, desc->alloc_bytes)) {
        (void)cache->ops.bo_free(cache->ops.ctx, bo_handle);
        cache->stats.bo_frees++;
        cache->stats.poison_rejects++;
        pthread_mutex_unlock(&cache->lock);
        if (out_fb_mask)
            *out_fb_mask = nvmtl_iosurface_vmidb_status_to_g1_fb(NVMTL_IOSURF_VMIDB_ERR_VMID_POISON);
        return NVMTL_IOSURF_VMIDB_ERR_VMID_POISON;
    }

    /* 5. Commit slot with refcount = 1 and return lease. */
    iosurf_vmidb_slot *dst = &cache->slots[target_idx];
    memset(dst, 0, sizeof *dst);
    dst->in_use = 1;
    dst->retired = 0;
    dst->entry_id = ++cache->next_entry_id;
    dst->last_use_tick = ++cache->lru_clock;
    dst->refcount = 1u;
    dst->surface_id = desc->surface_id;
    dst->plane = desc->plane;
    dst->generation = desc->generation;
    dst->width = desc->width;
    dst->height = desc->height;
    dst->row_pitch_bytes = desc->row_pitch_bytes;
    dst->alloc_bytes = desc->alloc_bytes;
    dst->format = desc->format;
    dst->bo_handle = bo_handle;
    dst->gpu_va = gpu_va;
    dst->imported_bytes = import_bytes;

    cache->stats.imports_ok++;
    cache->stats.live_entries++;
    cache->stats.pinned_entries++;

    out_lease->entry_id = dst->entry_id;
    out_lease->bo_handle = dst->bo_handle;
    out_lease->surface_id = dst->surface_id;
    out_lease->plane = dst->plane;
    out_lease->generation = dst->generation;
    out_lease->gpu_va = dst->gpu_va;
    out_lease->imported_bytes = dst->imported_bytes;

    pthread_mutex_unlock(&cache->lock);
    return NVMTL_IOSURF_VMIDB_OK;
}

nvmtl_iosurface_vmidb_status nvmtl_iosurface_vmidb_retain(nvmtl_iosurface_vmidb_cache *cache,
                                                          const nvmtl_iosurface_vmidb_lease *lease)
{
    if (!cache || !lease || lease->entry_id == 0ull) return NVMTL_IOSURF_VMIDB_ERR_INVALID;
    pthread_mutex_lock(&cache->lock);
    for (uint32_t i = 0u; i < cache->capacity; i++) {
        iosurf_vmidb_slot *s = &cache->slots[i];
        if (s->in_use && s->entry_id == lease->entry_id && s->bo_handle == lease->bo_handle) {
            if (s->refcount == 0u) cache->stats.pinned_entries++;
            s->refcount++;
            s->last_use_tick = ++cache->lru_clock;
            pthread_mutex_unlock(&cache->lock);
            return NVMTL_IOSURF_VMIDB_OK;
        }
    }
    pthread_mutex_unlock(&cache->lock);
    return NVMTL_IOSURF_VMIDB_ERR_INVALID;
}

void nvmtl_iosurface_vmidb_release(nvmtl_iosurface_vmidb_cache *cache,
                                   const nvmtl_iosurface_vmidb_lease *lease)
{
    if (!cache || !lease || lease->entry_id == 0ull) return;
    pthread_mutex_lock(&cache->lock);
    for (uint32_t i = 0u; i < cache->capacity; i++) {
        iosurf_vmidb_slot *s = &cache->slots[i];
        if (s->in_use && s->entry_id == lease->entry_id) {
            if (s->refcount > 0u) {
                s->refcount--;
                if (s->refcount == 0u && cache->stats.pinned_entries > 0u)
                    cache->stats.pinned_entries--;
            }
            if (s->refcount == 0u && s->retired) {
                iosurf_free_slot_locked(cache, s);
            }
            break;
        }
    }
    pthread_mutex_unlock(&cache->lock);
}

uint32_t nvmtl_iosurface_vmidb_invalidate_surface(nvmtl_iosurface_vmidb_cache *cache,
                                                  uint32_t surface_id,
                                                  uint32_t plane)
{
    if (!cache || surface_id == 0u) return 0u;
    uint32_t affected = 0u;
    pthread_mutex_lock(&cache->lock);
    for (uint32_t i = 0u; i < cache->capacity; i++) {
        iosurf_vmidb_slot *s = &cache->slots[i];
        if (!s->in_use || s->surface_id != surface_id) continue;
        if (plane != NVMTL_IOSURF_VMIDB_PLANE_ANY && s->plane != plane) continue;
        affected++;
        cache->stats.dealloc_invalidations++;
        if (s->refcount == 0u) {
            iosurf_free_slot_locked(cache, s);
        } else {
            s->retired = 1;
        }
    }
    pthread_mutex_unlock(&cache->lock);
    return affected;
}

uint32_t nvmtl_iosurface_vmidb_flush(nvmtl_iosurface_vmidb_cache *cache)
{
    if (!cache) return 0u;
    uint32_t freed = 0u;
    pthread_mutex_lock(&cache->lock);
    for (uint32_t i = 0u; i < cache->capacity; i++) {
        iosurf_vmidb_slot *s = &cache->slots[i];
        if (!s->in_use) continue;
        if (s->refcount == 0u) {
            iosurf_free_slot_locked(cache, s);
            freed++;
        } else {
            s->retired = 1;
        }
    }
    pthread_mutex_unlock(&cache->lock);
    return freed;
}

void nvmtl_iosurface_vmidb_stats_get(const nvmtl_iosurface_vmidb_cache *cache,
                                     nvmtl_iosurface_vmidb_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!cache) return;
    nvmtl_iosurface_vmidb_cache *mc = (nvmtl_iosurface_vmidb_cache *)cache;
    pthread_mutex_lock(&mc->lock);
    *out = mc->stats;
    pthread_mutex_unlock(&mc->lock);
}

size_t nvmtl_iosurface_vmidb_format_stats(const nvmtl_iosurface_vmidb_stats *st,
                                          char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!st) return 0u;
    const int n = snprintf(
        buf, buf_len,
        "hits=%llu misses=%llu imports_ok=%llu import_fail=%llu nonlinear=%llu geom=%llu "
        "fmt=%llu plane=%llu poison=%llu no_tr=%llu full=%llu evict=%llu stale=%llu "
        "dealloc=%llu frees=%llu live=%u/%u pinned=%u",
        (unsigned long long)st->cache_hits,
        (unsigned long long)st->cache_misses,
        (unsigned long long)st->imports_ok,
        (unsigned long long)st->import_failures,
        (unsigned long long)st->nonlinear_rejects,
        (unsigned long long)st->geometry_rejects,
        (unsigned long long)st->format_rejects,
        (unsigned long long)st->plane_rejects,
        (unsigned long long)st->poison_rejects,
        (unsigned long long)st->no_transport_rejects,
        (unsigned long long)st->cache_full_rejects,
        (unsigned long long)st->evictions,
        (unsigned long long)st->stale_invalidations,
        (unsigned long long)st->dealloc_invalidations,
        (unsigned long long)st->bo_frees,
        st->live_entries, st->capacity, st->pinned_entries);
    if (n < 0) {
        buf[0] = '\0';
        return 0u;
    }
    return ((size_t)n >= buf_len) ? (buf_len - 1u) : (size_t)n;
}
