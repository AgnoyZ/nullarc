/*
 * NullMoth NVIDIA driver for macOS — WindowServer 120Hz CPU Hot-Path Module
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "nvmtl_ws_hotpath.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal Lock Helpers ---- */

static inline void ws_lock_init(nvmtl_ws_hotpath_lock *lk) {
#ifdef __APPLE__
    lk->unfair = OS_UNFAIR_LOCK_INIT;
#else
    pthread_mutex_init(&lk->mu, NULL);
#endif
}

static inline void ws_lock_destroy(nvmtl_ws_hotpath_lock *lk) {
#ifdef __APPLE__
    (void)lk;
#else
    pthread_mutex_destroy(&lk->mu);
#endif
}

static inline void ws_lock_acquire(nvmtl_ws_hotpath_lock *lk) {
#ifdef __APPLE__
    os_unfair_lock_lock(&lk->unfair);
#else
    pthread_mutex_lock(&lk->mu);
#endif
}

static inline void ws_lock_release(nvmtl_ws_hotpath_lock *lk) {
#ifdef __APPLE__
    os_unfair_lock_unlock(&lk->unfair);
#else
    pthread_mutex_unlock(&lk->mu);
#endif
}

/* ---- Kill-Switch (NVMTL_WS_HOTPATH_OPT) ---- */

static _Atomic int g_ws_opt_override = -1;
static _Atomic int g_ws_opt_env_cached = -1;

static int ws_str_ieq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

int nvmtl_ws_hotpath_parse_env(const char *val) {
    if (!val || val[0] == '\0') return 1; /* Default ON */
    if (ws_str_ieq(val, "0") || ws_str_ieq(val, "off") ||
        ws_str_ieq(val, "false") || ws_str_ieq(val, "no")) {
        return 0;
    }
    return 1;
}

int nvmtl_ws_hotpath_enabled(void) {
    int ov = atomic_load_explicit(&g_ws_opt_override, memory_order_relaxed);
    if (ov >= 0) return ov != 0;
    int cached = atomic_load_explicit(&g_ws_opt_env_cached, memory_order_relaxed);
    if (cached >= 0) return cached != 0;
    int parsed = nvmtl_ws_hotpath_parse_env(getenv("NVMTL_WS_HOTPATH_OPT"));
    int expected = -1;
    (void)atomic_compare_exchange_strong_explicit(
        &g_ws_opt_env_cached, &expected, parsed,
        memory_order_release, memory_order_relaxed);
    return parsed;
}

void nvmtl_ws_hotpath_set_enabled_override(int mode) {
    int normalized = (mode < 0) ? -1 : (mode ? 1 : 0);
    atomic_store_explicit(&g_ws_opt_override, normalized, memory_order_release);
}

/* ---- Atomic Telemetry ---- */

typedef struct nvmtl_ws_atomic_stats {
    _Atomic uint64_t surf_lookups;
    _Atomic uint64_t surf_hits;
    _Atomic uint64_t surf_misses;
    _Atomic uint64_t surf_inserts;
    _Atomic uint64_t surf_evictions;
    _Atomic uint64_t surf_invalidations;
    _Atomic uint64_t surf_epoch_flushes;
    _Atomic uint64_t surf_stale_rejects;
    _Atomic uint64_t surf_identity_aliases;

    _Atomic uint64_t sampler_lookups;
    _Atomic uint64_t sampler_hits;
    _Atomic uint64_t sampler_misses;
    _Atomic uint64_t sampler_inserts;
    _Atomic uint64_t sampler_evictions;

    _Atomic uint64_t pipe_calls;
    _Atomic uint64_t pipe_elided;
    _Atomic uint64_t viewport_calls;
    _Atomic uint64_t viewport_elided;
    _Atomic uint64_t scissor_calls;
    _Atomic uint64_t scissor_elided;
    _Atomic uint64_t cull_calls;
    _Atomic uint64_t cull_elided;
    _Atomic uint64_t topo_calls;
    _Atomic uint64_t topo_elided;
    _Atomic uint64_t tex_calls;
    _Atomic uint64_t tex_elided;
    _Atomic uint64_t sampler_bind_calls;
    _Atomic uint64_t sampler_bind_elided;
    _Atomic uint64_t buf_bind_calls;
    _Atomic uint64_t buf_bind_elided;
    _Atomic uint64_t buf_off_calls;
    _Atomic uint64_t buf_off_elided;

    _Atomic uint64_t scratch_inline_allocs;
    _Atomic uint64_t scratch_heap_allocs;
    _Atomic uint64_t scratch_bytes_inline;
    _Atomic uint64_t scratch_bytes_heap;
    _Atomic uint64_t pool_acquires;
    _Atomic uint64_t pool_hits;
    _Atomic uint64_t pool_misses;
    _Atomic uint64_t pool_releases;
    _Atomic uint64_t pool_drops;
} nvmtl_ws_atomic_stats;

static nvmtl_ws_atomic_stats g_ws_stats;

static inline void ws_stat_inc(_Atomic uint64_t *counter, uint64_t delta) {
    atomic_fetch_add_explicit(counter, delta, memory_order_relaxed);
}

void nvmtl_ws_hotpath_stats_snapshot(nvmtl_ws_hotpath_stats *out) {
    if (!out) return;
#define WS_LOAD(f) out->f = atomic_load_explicit(&g_ws_stats.f, memory_order_relaxed)
    WS_LOAD(surf_lookups);
    WS_LOAD(surf_hits);
    WS_LOAD(surf_misses);
    WS_LOAD(surf_inserts);
    WS_LOAD(surf_evictions);
    WS_LOAD(surf_invalidations);
    WS_LOAD(surf_epoch_flushes);
    WS_LOAD(surf_stale_rejects);
    WS_LOAD(surf_identity_aliases);
    WS_LOAD(sampler_lookups);
    WS_LOAD(sampler_hits);
    WS_LOAD(sampler_misses);
    WS_LOAD(sampler_inserts);
    WS_LOAD(sampler_evictions);
    WS_LOAD(pipe_calls);
    WS_LOAD(pipe_elided);
    WS_LOAD(viewport_calls);
    WS_LOAD(viewport_elided);
    WS_LOAD(scissor_calls);
    WS_LOAD(scissor_elided);
    WS_LOAD(cull_calls);
    WS_LOAD(cull_elided);
    WS_LOAD(topo_calls);
    WS_LOAD(topo_elided);
    WS_LOAD(tex_calls);
    WS_LOAD(tex_elided);
    WS_LOAD(sampler_bind_calls);
    WS_LOAD(sampler_bind_elided);
    WS_LOAD(buf_bind_calls);
    WS_LOAD(buf_bind_elided);
    WS_LOAD(buf_off_calls);
    WS_LOAD(buf_off_elided);
    WS_LOAD(scratch_inline_allocs);
    WS_LOAD(scratch_heap_allocs);
    WS_LOAD(scratch_bytes_inline);
    WS_LOAD(scratch_bytes_heap);
    WS_LOAD(pool_acquires);
    WS_LOAD(pool_hits);
    WS_LOAD(pool_misses);
    WS_LOAD(pool_releases);
    WS_LOAD(pool_drops);
#undef WS_LOAD
}

void nvmtl_ws_hotpath_stats_reset(void) {
#define WS_ZERO(f) atomic_store_explicit(&g_ws_stats.f, 0ull, memory_order_relaxed)
    WS_ZERO(surf_lookups);
    WS_ZERO(surf_hits);
    WS_ZERO(surf_misses);
    WS_ZERO(surf_inserts);
    WS_ZERO(surf_evictions);
    WS_ZERO(surf_invalidations);
    WS_ZERO(surf_epoch_flushes);
    WS_ZERO(surf_stale_rejects);
    WS_ZERO(surf_identity_aliases);
    WS_ZERO(sampler_lookups);
    WS_ZERO(sampler_hits);
    WS_ZERO(sampler_misses);
    WS_ZERO(sampler_inserts);
    WS_ZERO(sampler_evictions);
    WS_ZERO(pipe_calls);
    WS_ZERO(pipe_elided);
    WS_ZERO(viewport_calls);
    WS_ZERO(viewport_elided);
    WS_ZERO(scissor_calls);
    WS_ZERO(scissor_elided);
    WS_ZERO(cull_calls);
    WS_ZERO(cull_elided);
    WS_ZERO(topo_calls);
    WS_ZERO(topo_elided);
    WS_ZERO(tex_calls);
    WS_ZERO(tex_elided);
    WS_ZERO(sampler_bind_calls);
    WS_ZERO(sampler_bind_elided);
    WS_ZERO(buf_bind_calls);
    WS_ZERO(buf_bind_elided);
    WS_ZERO(buf_off_calls);
    WS_ZERO(buf_off_elided);
    WS_ZERO(scratch_inline_allocs);
    WS_ZERO(scratch_heap_allocs);
    WS_ZERO(scratch_bytes_inline);
    WS_ZERO(scratch_bytes_heap);
    WS_ZERO(pool_acquires);
    WS_ZERO(pool_hits);
    WS_ZERO(pool_misses);
    WS_ZERO(pool_releases);
    WS_ZERO(pool_drops);
#undef WS_ZERO
}

void nvmtl_ws_hotpath_note_identity_alias(void) {
    ws_stat_inc(&g_ws_stats.surf_identity_aliases, 1u);
}

void nvmtl_ws_hotpath_note_stale_reject(void) {
    ws_stat_inc(&g_ws_stats.surf_stale_rejects, 1u);
}

/* ---- Rate-limited, opt-in telemetry (Wave 8B RC2) ---- */

unsigned nvmtl_ws_hotpath_stats_interval_ms(const char *value) {
    if (!value || value[0] == '\0' || value[0] == '-') return 0u;
    char *end = NULL;
    const unsigned long long parsed = strtoull(value, &end, 10);
    if (!end || end == value || *end != '\0') return 0u;
    if (parsed == 0ull) return 0u;
    return (unsigned)(parsed > 600000ull ? 600000ull : parsed);
}

int nvmtl_ws_hotpath_stats_format(const nvmtl_ws_hotpath_stats *st,
                                  uint64_t keep_entries, uint64_t keep_unique_bytes,
                                  uint64_t keep_evictions, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    nvmtl_ws_hotpath_stats zero;
    if (!st) { memset(&zero, 0, sizeof zero); st = &zero; }
    const int n = snprintf(
        out, cap,
        "ws-hotpath: lookups=%llu hits=%llu misses=%llu evictions=%llu stale=%llu "
        "epoch_flushes=%llu aliases=%llu keep_entries=%llu keep_unique_bytes=%llu keep_evictions=%llu",
        (unsigned long long)st->surf_lookups, (unsigned long long)st->surf_hits,
        (unsigned long long)st->surf_misses, (unsigned long long)st->surf_evictions,
        (unsigned long long)st->surf_stale_rejects, (unsigned long long)st->surf_epoch_flushes,
        (unsigned long long)st->surf_identity_aliases, (unsigned long long)keep_entries,
        (unsigned long long)keep_unique_bytes, (unsigned long long)keep_evictions);
    return (n > 0 && (size_t)n < cap) ? 1 : 0;
}

/* ---- Fast 64-bit Mixing Hash ---- */

static inline uint64_t ws_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

static inline uint64_t ws_hash_step(uint64_t h, uint64_t v) {
    return ws_mix64(h ^ (v + 0x9e3779b97f4a7c15ull));
}

uint32_t nvmtl_ws_float_bits(float v) {
    uint32_t bits = 0u;
    memcpy(&bits, &v, sizeof bits);
    return bits;
}

/* ---- 1. Bounded Thread-Safe IOSurface Fast-Key Cache ---- */

uint64_t nvmtl_ws_surf_key_hash(const nvmtl_ws_surf_key *k) {
    if (!k) return 0ull;
    uint64_t h = 0x243f6a8885a308d3ull;
    h = ws_hash_step(h, ((uint64_t)k->surface_id << 32) | (uint64_t)k->plane);
    h = ws_hash_step(h, ((uint64_t)k->width << 32) | (uint64_t)k->height);
    h = ws_hash_step(h, ((uint64_t)k->bytes_per_row << 32) | (uint64_t)k->surf_pixel_format);
    h = ws_hash_step(h, ((uint64_t)k->mtl_pixel_format << 32) | (uint64_t)k->resource_options);
    h = ws_hash_step(h, ((uint64_t)k->usage_flags << 32) | (uint64_t)k->fbo);
    h = ws_hash_step(h, (uint64_t)k->surf_seed);
    h = ws_hash_step(h, k->alloc_size);
    h = ws_hash_step(h, k->epoch);
    return h;
}

int nvmtl_ws_surf_key_equal(const nvmtl_ws_surf_key *a, const nvmtl_ws_surf_key *b) {
    if (!a || !b) return 0;
    return a->surface_id == b->surface_id &&
           a->plane == b->plane &&
           a->width == b->width &&
           a->height == b->height &&
           a->bytes_per_row == b->bytes_per_row &&
           a->surf_pixel_format == b->surf_pixel_format &&
           a->mtl_pixel_format == b->mtl_pixel_format &&
           a->resource_options == b->resource_options &&
           a->usage_flags == b->usage_flags &&
           a->fbo == b->fbo &&
           a->surf_seed == b->surf_seed &&
           a->alloc_size == b->alloc_size &&
           a->epoch == b->epoch;
}

void nvmtl_ws_surf_cache_init(nvmtl_ws_surf_cache *c) {
    if (!c) return;
    memset(c, 0, sizeof *c);
    ws_lock_init(&c->lock);
    c->next_gen = 1ull;
    atomic_store_explicit(&c->atomic_epoch, 0ull, memory_order_relaxed);
    atomic_store_explicit(&c->atomic_epoch_valid, 0u, memory_order_release);
}

void nvmtl_ws_surf_cache_destroy(nvmtl_ws_surf_cache *c) {
    if (!c) return;
    ws_lock_acquire(&c->lock);
    memset(c->entries, 0, sizeof c->entries);
    c->count = 0u;
    c->epoch_valid = 0u;
    atomic_store_explicit(&c->atomic_epoch_valid, 0u, memory_order_release);
    ws_lock_release(&c->lock);
    ws_lock_destroy(&c->lock);
}

int nvmtl_ws_surf_cache_epoch_matches(const nvmtl_ws_surf_cache *c, uint64_t epoch) {
    if (!c) return 0;
    if (!atomic_load_explicit(&c->atomic_epoch_valid, memory_order_acquire)) return 0;
    return atomic_load_explicit(&c->atomic_epoch, memory_order_relaxed) == epoch;
}

static uint32_t ws_surf_cache_clear_locked(nvmtl_ws_surf_cache *c) {
    uint32_t cleared = 0u;
    for (uint32_t i = 0u; i < NVMTL_WS_SURF_CACHE_CAP; i++) {
        if (c->entries[i].valid) {
            c->entries[i].valid = 0u;
            c->entries[i].generation = ++c->next_gen;
            c->entries[i].user_tag = 0ull;
            cleared++;
        }
    }
    c->count = 0u;
    return cleared;
}

int nvmtl_ws_surf_cache_lookup(nvmtl_ws_surf_cache *c,
                               const nvmtl_ws_surf_key *key,
                               uint32_t *out_slot,
                               uint64_t *out_gen,
                               uint64_t *out_tag) {
    ws_stat_inc(&g_ws_stats.surf_lookups, 1u);
    if (!c || !key || !nvmtl_ws_hotpath_enabled()) {
        ws_stat_inc(&g_ws_stats.surf_misses, 1u);
        return 0;
    }
    const uint64_t hash = nvmtl_ws_surf_key_hash(key);
    const uint32_t base = (uint32_t)(hash & (NVMTL_WS_SURF_CACHE_SETS - 1u)) * NVMTL_WS_SURF_CACHE_WAYS;

    ws_lock_acquire(&c->lock);
    if (c->epoch_valid && key->epoch != c->epoch) {
        ws_lock_release(&c->lock);
        ws_stat_inc(&g_ws_stats.surf_misses, 1u);
        return 0;
    }
    for (uint32_t w = 0u; w < NVMTL_WS_SURF_CACHE_WAYS; w++) {
        const uint32_t idx = base + w;
        nvmtl_ws_surf_entry *e = &c->entries[idx];
        if (e->valid && e->key_hash == hash && nvmtl_ws_surf_key_equal(&e->key, key)) {
            e->last_used = ++c->tick;
            if (out_slot) *out_slot = idx;
            if (out_gen) *out_gen = e->generation;
            if (out_tag) *out_tag = e->user_tag;
            ws_lock_release(&c->lock);
            ws_stat_inc(&g_ws_stats.surf_hits, 1u);
            return 1;
        }
    }
    ws_lock_release(&c->lock);
    ws_stat_inc(&g_ws_stats.surf_misses, 1u);
    return 0;
}

int nvmtl_ws_surf_cache_insert(nvmtl_ws_surf_cache *c,
                               const nvmtl_ws_surf_key *key,
                               uint64_t user_tag,
                               uint32_t *out_slot,
                               uint64_t *out_gen,
                               int *out_evicted,
                               uint64_t *out_evicted_tag) {
    if (out_evicted) *out_evicted = 0;
    if (out_evicted_tag) *out_evicted_tag = 0ull;
    if (!c || !key || !nvmtl_ws_hotpath_enabled()) return 0;

    const uint64_t hash = nvmtl_ws_surf_key_hash(key);
    const uint32_t base = (uint32_t)(hash & (NVMTL_WS_SURF_CACHE_SETS - 1u)) * NVMTL_WS_SURF_CACHE_WAYS;

    ws_lock_acquire(&c->lock);
    if (c->epoch_valid && key->epoch != c->epoch) {
        (void)ws_surf_cache_clear_locked(c);
        c->epoch = key->epoch;
        atomic_store_explicit(&c->atomic_epoch, key->epoch, memory_order_relaxed);
        atomic_store_explicit(&c->atomic_epoch_valid, 1u, memory_order_release);
        ws_stat_inc(&g_ws_stats.surf_epoch_flushes, 1u);
    } else if (!c->epoch_valid) {
        c->epoch = key->epoch;
        c->epoch_valid = 1u;
        atomic_store_explicit(&c->atomic_epoch, key->epoch, memory_order_relaxed);
        atomic_store_explicit(&c->atomic_epoch_valid, 1u, memory_order_release);
    }

    uint32_t target = UINT32_MAX;
    uint32_t empty_slot = UINT32_MAX;
    uint32_t lru_slot = base;
    uint64_t lru_tick = UINT64_MAX;

    for (uint32_t w = 0u; w < NVMTL_WS_SURF_CACHE_WAYS; w++) {
        const uint32_t idx = base + w;
        nvmtl_ws_surf_entry *e = &c->entries[idx];
        if (e->valid && e->key_hash == hash && nvmtl_ws_surf_key_equal(&e->key, key)) {
            target = idx;
            break;
        }
        if (!e->valid && empty_slot == UINT32_MAX) {
            empty_slot = idx;
        }
        if (e->valid && e->last_used < lru_tick) {
            lru_tick = e->last_used;
            lru_slot = idx;
        }
    }

    int evicted = 0;
    uint64_t evicted_tag = 0ull;
    if (target == UINT32_MAX) {
        if (empty_slot != UINT32_MAX) {
            target = empty_slot;
            c->count++;
        } else {
            target = lru_slot;
            evicted = 1;
            evicted_tag = c->entries[target].user_tag;
            ws_stat_inc(&g_ws_stats.surf_evictions, 1u);
        }
    }

    nvmtl_ws_surf_entry *dst = &c->entries[target];
    dst->key = *key;
    dst->key._reserved = 0u;
    dst->key_hash = hash;
    dst->generation = ++c->next_gen;
    dst->last_used = ++c->tick;
    dst->user_tag = user_tag;
    dst->valid = 1u;

    if (out_slot) *out_slot = target;
    if (out_gen) *out_gen = dst->generation;
    if (out_evicted) *out_evicted = evicted;
    if (out_evicted_tag) *out_evicted_tag = evicted_tag;

    ws_lock_release(&c->lock);
    ws_stat_inc(&g_ws_stats.surf_inserts, 1u);
    return 1;
}

int nvmtl_ws_surf_cache_invalidate_slot(nvmtl_ws_surf_cache *c,
                                        uint32_t slot,
                                        uint64_t expected_gen) {
    if (!c || slot >= NVMTL_WS_SURF_CACHE_CAP) return 0;
    ws_lock_acquire(&c->lock);
    nvmtl_ws_surf_entry *e = &c->entries[slot];
    int removed = 0;
    if (e->valid && (expected_gen == 0ull || e->generation == expected_gen)) {
        e->valid = 0u;
        e->generation = ++c->next_gen;
        e->user_tag = 0ull;
        if (c->count > 0u) c->count--;
        removed = 1;
    }
    ws_lock_release(&c->lock);
    if (removed) ws_stat_inc(&g_ws_stats.surf_invalidations, 1u);
    return removed;
}

uint32_t nvmtl_ws_surf_cache_invalidate_surface(nvmtl_ws_surf_cache *c, uint32_t surface_id) {
    if (!c) return 0u;
    uint32_t removed = 0u;
    ws_lock_acquire(&c->lock);
    for (uint32_t i = 0u; i < NVMTL_WS_SURF_CACHE_CAP; i++) {
        nvmtl_ws_surf_entry *e = &c->entries[i];
        if (e->valid && e->key.surface_id == surface_id) {
            e->valid = 0u;
            e->generation = ++c->next_gen;
            e->user_tag = 0ull;
            if (c->count > 0u) c->count--;
            removed++;
        }
    }
    ws_lock_release(&c->lock);
    if (removed) ws_stat_inc(&g_ws_stats.surf_invalidations, removed);
    return removed;
}

uint32_t nvmtl_ws_surf_cache_invalidate_epoch(nvmtl_ws_surf_cache *c, uint64_t new_epoch) {
    if (!c) return 0u;
    uint32_t cleared = 0u;
    ws_lock_acquire(&c->lock);
    if (!c->epoch_valid || c->epoch != new_epoch) {
        cleared = ws_surf_cache_clear_locked(c);
        c->epoch = new_epoch;
        c->epoch_valid = 1u;
        atomic_store_explicit(&c->atomic_epoch, new_epoch, memory_order_relaxed);
        atomic_store_explicit(&c->atomic_epoch_valid, 1u, memory_order_release);
        ws_stat_inc(&g_ws_stats.surf_epoch_flushes, 1u);
    }
    ws_lock_release(&c->lock);
    return cleared;
}

uint32_t nvmtl_ws_surf_cache_count(nvmtl_ws_surf_cache *c) {
    if (!c) return 0u;
    ws_lock_acquire(&c->lock);
    uint32_t n = c->count;
    ws_lock_release(&c->lock);
    return n;
}

int nvmtl_ws_surf_alias_eligible(uint32_t backing_mtl_fmt,
                                 uint32_t req_mtl_fmt,
                                 int backing_has_parent,
                                 int backing_has_view,
                                 uint32_t backing_mtl_type,
                                 uint32_t backing_mips,
                                 uint32_t backing_layers,
                                 int backing_vram_on) {
    if (!nvmtl_ws_hotpath_enabled()) return 0;
    if (backing_vram_on || backing_has_parent || !backing_has_view) return 0;
    if (backing_mtl_fmt == 0u || backing_mtl_fmt != req_mtl_fmt) return 0;
    /* 2D single-mip single-layer IOSurface root backing */
    if (backing_mtl_type != 2u) return 0;
    if (backing_mips > 1u || backing_layers > 1u) return 0;
    return 1;
}

/* ---- 2. Bounded Thread-Safe Sampler Fast-Key Cache ---- */

static uint64_t ws_sampler_key_hash(const nvmtl_ws_sampler_key *k) {
    uint64_t h = 0x517cc1b727220a95ull;
    h = ws_hash_step(h, ((uint64_t)k->min_filter << 32) | (uint64_t)k->mag_filter);
    h = ws_hash_step(h, ((uint64_t)k->mip_filter << 32) | (uint64_t)k->address_s);
    h = ws_hash_step(h, ((uint64_t)k->address_t << 32) | (uint64_t)k->address_r);
    h = ws_hash_step(h, ((uint64_t)k->compare_function << 32) | (uint64_t)k->max_anisotropy);
    h = ws_hash_step(h, ((uint64_t)k->border_color << 32) | (uint64_t)k->flags);
    h = ws_hash_step(h, ((uint64_t)k->lod_min_bits << 32) | (uint64_t)k->lod_max_bits);
    return h;
}

static int ws_sampler_key_equal(const nvmtl_ws_sampler_key *a, const nvmtl_ws_sampler_key *b) {
    return a->min_filter == b->min_filter &&
           a->mag_filter == b->mag_filter &&
           a->mip_filter == b->mip_filter &&
           a->address_s == b->address_s &&
           a->address_t == b->address_t &&
           a->address_r == b->address_r &&
           a->compare_function == b->compare_function &&
           a->max_anisotropy == b->max_anisotropy &&
           a->border_color == b->border_color &&
           a->lod_min_bits == b->lod_min_bits &&
           a->lod_max_bits == b->lod_max_bits &&
           a->flags == b->flags;
}

void nvmtl_ws_sampler_cache_init(nvmtl_ws_sampler_cache *c) {
    if (!c) return;
    memset(c, 0, sizeof *c);
    ws_lock_init(&c->lock);
    c->next_gen = 1ull;
}

void nvmtl_ws_sampler_cache_destroy(nvmtl_ws_sampler_cache *c) {
    if (!c) return;
    ws_lock_acquire(&c->lock);
    memset(c->entries, 0, sizeof c->entries);
    c->count = 0u;
    ws_lock_release(&c->lock);
    ws_lock_destroy(&c->lock);
}

int nvmtl_ws_sampler_cache_lookup(nvmtl_ws_sampler_cache *c,
                                  const nvmtl_ws_sampler_key *key,
                                  uint32_t *out_slot,
                                  uint64_t *out_gen) {
    ws_stat_inc(&g_ws_stats.sampler_lookups, 1u);
    if (!c || !key || !nvmtl_ws_hotpath_enabled()) {
        ws_stat_inc(&g_ws_stats.sampler_misses, 1u);
        return 0;
    }
    const uint64_t hash = ws_sampler_key_hash(key);
    const uint32_t base = (uint32_t)(hash & (NVMTL_WS_SAMPLER_CACHE_SETS - 1u)) * NVMTL_WS_SAMPLER_CACHE_WAYS;

    ws_lock_acquire(&c->lock);
    for (uint32_t w = 0u; w < NVMTL_WS_SAMPLER_CACHE_WAYS; w++) {
        const uint32_t idx = base + w;
        nvmtl_ws_sampler_entry *e = &c->entries[idx];
        if (e->valid && e->key_hash == hash && ws_sampler_key_equal(&e->key, key)) {
            e->last_used = ++c->tick;
            if (out_slot) *out_slot = idx;
            if (out_gen) *out_gen = e->generation;
            ws_lock_release(&c->lock);
            ws_stat_inc(&g_ws_stats.sampler_hits, 1u);
            return 1;
        }
    }
    ws_lock_release(&c->lock);
    ws_stat_inc(&g_ws_stats.sampler_misses, 1u);
    return 0;
}

int nvmtl_ws_sampler_cache_insert(nvmtl_ws_sampler_cache *c,
                                  const nvmtl_ws_sampler_key *key,
                                  uint32_t *out_slot,
                                  uint64_t *out_gen,
                                  int *out_evicted) {
    if (out_evicted) *out_evicted = 0;
    if (!c || !key || !nvmtl_ws_hotpath_enabled()) return 0;

    const uint64_t hash = ws_sampler_key_hash(key);
    const uint32_t base = (uint32_t)(hash & (NVMTL_WS_SAMPLER_CACHE_SETS - 1u)) * NVMTL_WS_SAMPLER_CACHE_WAYS;

    ws_lock_acquire(&c->lock);
    uint32_t target = UINT32_MAX;
    uint32_t empty_slot = UINT32_MAX;
    uint32_t lru_slot = base;
    uint64_t lru_tick = UINT64_MAX;

    for (uint32_t w = 0u; w < NVMTL_WS_SAMPLER_CACHE_WAYS; w++) {
        const uint32_t idx = base + w;
        nvmtl_ws_sampler_entry *e = &c->entries[idx];
        if (e->valid && e->key_hash == hash && ws_sampler_key_equal(&e->key, key)) {
            target = idx;
            break;
        }
        if (!e->valid && empty_slot == UINT32_MAX) empty_slot = idx;
        if (e->valid && e->last_used < lru_tick) {
            lru_tick = e->last_used;
            lru_slot = idx;
        }
    }

    int evicted = 0;
    if (target == UINT32_MAX) {
        if (empty_slot != UINT32_MAX) {
            target = empty_slot;
            c->count++;
        } else {
            target = lru_slot;
            evicted = 1;
            ws_stat_inc(&g_ws_stats.sampler_evictions, 1u);
        }
    }

    nvmtl_ws_sampler_entry *dst = &c->entries[target];
    dst->key = *key;
    dst->key_hash = hash;
    dst->generation = ++c->next_gen;
    dst->last_used = ++c->tick;
    dst->valid = 1u;

    if (out_slot) *out_slot = target;
    if (out_gen) *out_gen = dst->generation;
    if (out_evicted) *out_evicted = evicted;
    ws_lock_release(&c->lock);
    ws_stat_inc(&g_ws_stats.sampler_inserts, 1u);
    return 1;
}

uint32_t nvmtl_ws_sampler_cache_count(nvmtl_ws_sampler_cache *c) {
    if (!c) return 0u;
    ws_lock_acquire(&c->lock);
    uint32_t n = c->count;
    ws_lock_release(&c->lock);
    return n;
}

/* ---- 3. Render Command Encoder Shadow State & Redundancy Elision ---- */

void nvmtl_ws_enc_state_reset(nvmtl_ws_enc_state *s) {
    if (!s) return;
    memset(s, 0, sizeof *s);
}

int nvmtl_ws_enc_set_pipeline(nvmtl_ws_enc_state *s,
                              const void *pipe_obj,
                              const void *vk_pipe,
                              int is_tess) {
    ws_stat_inc(&g_ws_stats.pipe_calls, 1u);
    if (!s || !pipe_obj || !vk_pipe || !nvmtl_ws_hotpath_enabled()) {
        if (s) {
            s->pipe_obj = pipe_obj;
            s->vk_pipe = vk_pipe;
            s->pipe_valid = (pipe_obj && vk_pipe) ? 1u : 0u;
            s->pipe_is_tess = is_tess ? 1u : 0u;
        }
        return 1;
    }
    if (s->pipe_valid && s->pipe_obj == pipe_obj && s->vk_pipe == vk_pipe) {
        ws_stat_inc(&g_ws_stats.pipe_elided, 1u);
        return 0;
    }
    const uint8_t next_tess = is_tess ? 1u : 0u;
    if (s->pipe_valid && s->pipe_is_tess != next_tess) {
        /* G12 tessellation pipeline switch resets Vulkan primitive topology. */
        s->topo_valid = 0u;
    }
    s->pipe_obj = pipe_obj;
    s->vk_pipe = vk_pipe;
    s->pipe_is_tess = next_tess;
    s->pipe_valid = 1u;
    return 1;
}

int nvmtl_ws_enc_mark_pipeline_retained(nvmtl_ws_enc_state *s, const void *pipe_obj) {
    if (!s || !pipe_obj || !nvmtl_ws_hotpath_enabled()) return 1;
    if (s->retained_pipe_obj == pipe_obj) return 0;
    s->retained_pipe_obj = pipe_obj;
    return 1;
}

int nvmtl_ws_enc_set_viewport(nvmtl_ws_enc_state *s,
                              float x, float y, float w, float h, float zn, float zf) {
    ws_stat_inc(&g_ws_stats.viewport_calls, 1u);
    uint32_t bits[6] = {
        nvmtl_ws_float_bits(x), nvmtl_ws_float_bits(y),
        nvmtl_ws_float_bits(w), nvmtl_ws_float_bits(h),
        nvmtl_ws_float_bits(zn), nvmtl_ws_float_bits(zf)
    };
    if (!s || !nvmtl_ws_hotpath_enabled()) {
        if (s) {
            memcpy(s->vp_bits, bits, sizeof bits);
            s->vp_valid = 1u;
        }
        return 1;
    }
    if (s->vp_valid && memcmp(s->vp_bits, bits, sizeof bits) == 0) {
        ws_stat_inc(&g_ws_stats.viewport_elided, 1u);
        return 0;
    }
    memcpy(s->vp_bits, bits, sizeof bits);
    s->vp_valid = 1u;
    return 1;
}

int nvmtl_ws_enc_set_scissor(nvmtl_ws_enc_state *s,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    ws_stat_inc(&g_ws_stats.scissor_calls, 1u);
    if (!s || !nvmtl_ws_hotpath_enabled()) {
        if (s) {
            s->sc[0] = x; s->sc[1] = y; s->sc[2] = w; s->sc[3] = h;
            s->sc_valid = 1u;
        }
        return 1;
    }
    if (s->sc_valid && s->sc[0] == x && s->sc[1] == y && s->sc[2] == w && s->sc[3] == h) {
        ws_stat_inc(&g_ws_stats.scissor_elided, 1u);
        return 0;
    }
    s->sc[0] = x; s->sc[1] = y; s->sc[2] = w; s->sc[3] = h;
    s->sc_valid = 1u;
    return 1;
}

int nvmtl_ws_enc_set_cull(nvmtl_ws_enc_state *s, int cull_bits) {
    ws_stat_inc(&g_ws_stats.cull_calls, 1u);
    if (!s || !nvmtl_ws_hotpath_enabled()) {
        if (s) {
            s->cull = cull_bits;
            s->cull_valid = 1u;
        }
        return 1;
    }
    if (s->cull_valid && s->cull == cull_bits) {
        ws_stat_inc(&g_ws_stats.cull_elided, 1u);
        return 0;
    }
    s->cull = cull_bits;
    s->cull_valid = 1u;
    return 1;
}

int nvmtl_ws_enc_set_topology(nvmtl_ws_enc_state *s, uint32_t mtl_prim_type) {
    ws_stat_inc(&g_ws_stats.topo_calls, 1u);
    if (!s || !nvmtl_ws_hotpath_enabled()) {
        if (s) {
            s->topo = mtl_prim_type;
            s->topo_valid = 1u;
        }
        return 1;
    }
    if (s->topo_valid && s->topo == mtl_prim_type) {
        ws_stat_inc(&g_ws_stats.topo_elided, 1u);
        return 0;
    }
    s->topo = mtl_prim_type;
    s->topo_valid = 1u;
    return 1;
}

int nvmtl_ws_enc_set_texture(nvmtl_ws_enc_state *s,
                             uint32_t stage, uint32_t slot,
                             const void *tex_ptr,
                             const void *sample_view,
                             const void *storage_view,
                             uint64_t root_igen,
                             uint32_t surf_seed) {
    ws_stat_inc(&g_ws_stats.tex_calls, 1u);
    if (!s || stage >= NVMTL_WS_ENC_STAGES || slot >= NVMTL_WS_ENC_TEX_SLOTS) {
        return 1;
    }
    nvmtl_ws_enc_tex_slot *ts = &s->tex[stage][slot];
    if (!nvmtl_ws_hotpath_enabled() || !tex_ptr || !sample_view) {
        ts->tex_ptr = tex_ptr;
        ts->sample_view = sample_view;
        ts->storage_view = storage_view;
        ts->root_igen = root_igen;
        ts->surf_seed = surf_seed;
        ts->valid = (tex_ptr && sample_view) ? 1u : 0u;
        return 1;
    }
    if (ts->valid &&
        ts->tex_ptr == tex_ptr &&
        ts->sample_view == sample_view &&
        ts->storage_view == storage_view &&
        ts->root_igen == root_igen &&
        ts->surf_seed == surf_seed) {
        ws_stat_inc(&g_ws_stats.tex_elided, 1u);
        return 0;
    }
    ts->tex_ptr = tex_ptr;
    ts->sample_view = sample_view;
    ts->storage_view = storage_view;
    ts->root_igen = root_igen;
    ts->surf_seed = surf_seed;
    ts->valid = 1u;
    return 1;
}

int nvmtl_ws_enc_set_sampler(nvmtl_ws_enc_state *s,
                             uint32_t stage, uint32_t slot,
                             const void *sampler_ptr,
                             const void *vk_sampler,
                             float lod_lo, float lod_hi) {
    ws_stat_inc(&g_ws_stats.sampler_bind_calls, 1u);
    if (!s || stage >= NVMTL_WS_ENC_STAGES || slot >= NVMTL_WS_ENC_SAMPLER_SLOTS) {
        return 1;
    }
    const uint32_t lo_b = nvmtl_ws_float_bits(lod_lo);
    const uint32_t hi_b = nvmtl_ws_float_bits(lod_hi);
    nvmtl_ws_enc_sampler_slot *ss = &s->samp[stage][slot];
    if (!nvmtl_ws_hotpath_enabled()) {
        ss->sampler_ptr = sampler_ptr;
        ss->vk_sampler = vk_sampler;
        ss->lod_lo_bits = lo_b;
        ss->lod_hi_bits = hi_b;
        ss->valid = 1u;
        return 1;
    }
    if (ss->valid &&
        ss->sampler_ptr == sampler_ptr &&
        ss->vk_sampler == vk_sampler &&
        ss->lod_lo_bits == lo_b &&
        ss->lod_hi_bits == hi_b) {
        ws_stat_inc(&g_ws_stats.sampler_bind_elided, 1u);
        return 0;
    }
    ss->sampler_ptr = sampler_ptr;
    ss->vk_sampler = vk_sampler;
    ss->lod_lo_bits = lo_b;
    ss->lod_hi_bits = hi_b;
    ss->valid = 1u;
    return 1;
}

int nvmtl_ws_enc_set_buffer(nvmtl_ws_enc_state *s,
                            uint32_t stage, uint32_t slot,
                            const void *buf_ptr,
                            const void *vk_buf,
                            uint64_t offset, uint64_t size) {
    ws_stat_inc(&g_ws_stats.buf_bind_calls, 1u);
    if (!s || stage >= NVMTL_WS_ENC_STAGES || slot >= NVMTL_WS_ENC_BUF_SLOTS) {
        return 1;
    }
    nvmtl_ws_enc_buf_slot *bs = &s->buf[stage][slot];
    if (!nvmtl_ws_hotpath_enabled() || !buf_ptr || !vk_buf) {
        bs->buf_ptr = buf_ptr;
        bs->vk_buf = vk_buf;
        bs->offset = offset;
        bs->size = size;
        bs->valid = (buf_ptr && vk_buf) ? 1u : 0u;
        return 1;
    }
    if (bs->valid &&
        bs->buf_ptr == buf_ptr &&
        bs->vk_buf == vk_buf &&
        bs->offset == offset &&
        bs->size == size) {
        ws_stat_inc(&g_ws_stats.buf_bind_elided, 1u);
        return 0;
    }
    bs->buf_ptr = buf_ptr;
    bs->vk_buf = vk_buf;
    bs->offset = offset;
    bs->size = size;
    bs->valid = 1u;
    return 1;
}

int nvmtl_ws_enc_set_buffer_offset(nvmtl_ws_enc_state *s,
                                   uint32_t stage, uint32_t slot,
                                   uint64_t offset) {
    ws_stat_inc(&g_ws_stats.buf_off_calls, 1u);
    if (!s || stage >= NVMTL_WS_ENC_STAGES || slot >= NVMTL_WS_ENC_BUF_SLOTS) {
        return 1;
    }
    nvmtl_ws_enc_buf_slot *bs = &s->buf[stage][slot];
    if (!nvmtl_ws_hotpath_enabled() || !bs->valid) {
        if (bs->valid) bs->offset = offset;
        return 1;
    }
    if (offset >= bs->size) {
        /* Invalid offset must always propagate to underlying error/log path. */
        return 1;
    }
    if (bs->offset == offset) {
        ws_stat_inc(&g_ws_stats.buf_off_elided, 1u);
        return 0;
    }
    bs->offset = offset;
    return 1;
}

void nvmtl_ws_enc_invalidate_texture(nvmtl_ws_enc_state *s, uint32_t stage, uint32_t slot) {
    if (!s || stage >= NVMTL_WS_ENC_STAGES || slot >= NVMTL_WS_ENC_TEX_SLOTS) return;
    s->tex[stage][slot].valid = 0u;
    s->tex[stage][slot].tex_ptr = NULL;
    s->tex[stage][slot].sample_view = NULL;
    s->tex[stage][slot].storage_view = NULL;
}

void nvmtl_ws_enc_invalidate_sampler(nvmtl_ws_enc_state *s, uint32_t stage, uint32_t slot) {
    if (!s || stage >= NVMTL_WS_ENC_STAGES || slot >= NVMTL_WS_ENC_SAMPLER_SLOTS) return;
    s->samp[stage][slot].valid = 0u;
    s->samp[stage][slot].sampler_ptr = NULL;
    s->samp[stage][slot].vk_sampler = NULL;
}

void nvmtl_ws_enc_invalidate_buffer(nvmtl_ws_enc_state *s, uint32_t stage, uint32_t slot) {
    if (!s || stage >= NVMTL_WS_ENC_STAGES || slot >= NVMTL_WS_ENC_BUF_SLOTS) return;
    s->buf[stage][slot].valid = 0u;
    s->buf[stage][slot].buf_ptr = NULL;
    s->buf[stage][slot].vk_buf = NULL;
}

void nvmtl_ws_enc_invalidate_stage_tex_samp(nvmtl_ws_enc_state *s, uint32_t stage) {
    if (!s || stage >= NVMTL_WS_ENC_STAGES) return;
    memset(s->tex[stage], 0, sizeof s->tex[stage]);
    memset(s->samp[stage], 0, sizeof s->samp[stage]);
}

void nvmtl_ws_enc_invalidate_topology(nvmtl_ws_enc_state *s) {
    if (!s) return;
    s->topo_valid = 0u;
}

/* ---- 4. Bounded Thread-Safe Encoder State Pool ---- */

void nvmtl_ws_enc_pool_init(nvmtl_ws_enc_pool *p) {
    if (!p) return;
    memset(p, 0, sizeof *p);
    ws_lock_init(&p->lock);
}

void nvmtl_ws_enc_pool_drain(nvmtl_ws_enc_pool *p) {
    if (!p) return;
    nvmtl_ws_enc_state *local[NVMTL_WS_ENC_POOL_CAP];
    uint32_t n = 0u;
    ws_lock_acquire(&p->lock);
    n = p->count;
    for (uint32_t i = 0u; i < n; i++) {
        local[i] = p->items[i];
        p->items[i] = NULL;
    }
    p->count = 0u;
    ws_lock_release(&p->lock);
    for (uint32_t i = 0u; i < n; i++) {
        free(local[i]);
    }
}

void nvmtl_ws_enc_pool_destroy(nvmtl_ws_enc_pool *p) {
    if (!p) return;
    nvmtl_ws_enc_pool_drain(p);
    ws_lock_destroy(&p->lock);
}

nvmtl_ws_enc_state *nvmtl_ws_enc_pool_acquire(nvmtl_ws_enc_pool *p) {
    ws_stat_inc(&g_ws_stats.pool_acquires, 1u);
    if (!p || !nvmtl_ws_hotpath_enabled()) {
        ws_stat_inc(&g_ws_stats.pool_misses, 1u);
        return (nvmtl_ws_enc_state *)calloc(1u, sizeof(nvmtl_ws_enc_state));
    }
    nvmtl_ws_enc_state *s = NULL;
    ws_lock_acquire(&p->lock);
    if (p->count > 0u) {
        s = p->items[--p->count];
        p->items[p->count] = NULL;
    }
    ws_lock_release(&p->lock);
    if (s) {
        nvmtl_ws_enc_state_reset(s);
        ws_stat_inc(&g_ws_stats.pool_hits, 1u);
        return s;
    }
    ws_stat_inc(&g_ws_stats.pool_misses, 1u);
    return (nvmtl_ws_enc_state *)calloc(1u, sizeof(nvmtl_ws_enc_state));
}

void nvmtl_ws_enc_pool_release(nvmtl_ws_enc_pool *p, nvmtl_ws_enc_state *s) {
    if (!s) return;
    ws_stat_inc(&g_ws_stats.pool_releases, 1u);
    if (!p || !nvmtl_ws_hotpath_enabled()) {
        ws_stat_inc(&g_ws_stats.pool_drops, 1u);
        free(s);
        return;
    }
    /* Scrub pointer fields before parking in the free-list. */
    nvmtl_ws_enc_state_reset(s);
    int stored = 0;
    ws_lock_acquire(&p->lock);
    if (p->count < NVMTL_WS_ENC_POOL_CAP) {
        p->items[p->count++] = s;
        stored = 1;
    }
    ws_lock_release(&p->lock);
    if (!stored) {
        ws_stat_inc(&g_ws_stats.pool_drops, 1u);
        free(s);
    }
}

uint32_t nvmtl_ws_enc_pool_count(nvmtl_ws_enc_pool *p) {
    if (!p) return 0u;
    ws_lock_acquire(&p->lock);
    uint32_t n = p->count;
    ws_lock_release(&p->lock);
    return n;
}

static nvmtl_ws_enc_pool g_ws_default_enc_pool;
static pthread_once_t g_ws_default_enc_pool_once = PTHREAD_ONCE_INIT;

static void ws_default_enc_pool_init_once(void) {
    nvmtl_ws_enc_pool_init(&g_ws_default_enc_pool);
}

nvmtl_ws_enc_pool *nvmtl_ws_default_enc_pool(void) {
    pthread_once(&g_ws_default_enc_pool_once, ws_default_enc_pool_init_once);
    return &g_ws_default_enc_pool;
}

/* ---- 5. Inline Small-Allocation Scratch Arena with Heap Fallback ---- */

void nvmtl_ws_scratch_init(nvmtl_ws_scratch *sc) {
    if (!sc) return;
    sc->inline_used = 0u;
    sc->overflow_head = NULL;
    sc->overflow_count = 0u;
}

static size_t ws_sanitize_align(size_t align) {
    if (align == 0u) return 16u;
    if (align > 64u) return 64u;
    /* Round up to power of two */
    if ((align & (align - 1u)) != 0u) {
        size_t p = 1u;
        while (p < align && p < 64u) p <<= 1u;
        return p;
    }
    return align;
}

void *nvmtl_ws_scratch_alloc(nvmtl_ws_scratch *sc, size_t size, size_t align) {
    if (!sc) return NULL;
    const size_t req = (size == 0u) ? 1u : size;
    const size_t a = ws_sanitize_align(align);

    if (nvmtl_ws_hotpath_enabled() && a <= 16u && req <= NVMTL_WS_SCRATCH_INLINE_BYTES) {
        const size_t mask = a - 1u;
        const size_t aligned_off = (sc->inline_used + mask) & ~mask;
        if (aligned_off <= NVMTL_WS_SCRATCH_INLINE_BYTES &&
            req <= NVMTL_WS_SCRATCH_INLINE_BYTES - aligned_off) {
            void *ptr = &sc->inline_buf[aligned_off];
            sc->inline_used = aligned_off + req;
            ws_stat_inc(&g_ws_stats.scratch_inline_allocs, 1u);
            ws_stat_inc(&g_ws_stats.scratch_bytes_inline, (uint64_t)req);
            return ptr;
        }
    }

    /* Heap fallback: allocate header + alignment padding + payload in one block. */
    const size_t hdr_size = sizeof(nvmtl_ws_scratch_node);
    if (req > SIZE_MAX - hdr_size - a) return NULL;
    const size_t total = hdr_size + a + req;
    uint8_t *raw = (uint8_t *)malloc(total);
    if (!raw) return NULL;

    nvmtl_ws_scratch_node *node = (nvmtl_ws_scratch_node *)raw;
    node->next = sc->overflow_head;
    node->size = req;
    sc->overflow_head = node;
    sc->overflow_count++;

    const uintptr_t payload_start = (uintptr_t)(raw + hdr_size);
    const uintptr_t aligned_addr = (payload_start + (uintptr_t)(a - 1u)) & ~(uintptr_t)(a - 1u);
    ws_stat_inc(&g_ws_stats.scratch_heap_allocs, 1u);
    ws_stat_inc(&g_ws_stats.scratch_bytes_heap, (uint64_t)req);
    return (void *)aligned_addr;
}

void nvmtl_ws_scratch_reset(nvmtl_ws_scratch *sc) {
    if (!sc) return;
    nvmtl_ws_scratch_node *cur = sc->overflow_head;
    while (cur) {
        nvmtl_ws_scratch_node *next = cur->next;
        free(cur);
        cur = next;
    }
    sc->overflow_head = NULL;
    sc->overflow_count = 0u;
    sc->inline_used = 0u;
}

void nvmtl_ws_scratch_destroy(nvmtl_ws_scratch *sc) {
    nvmtl_ws_scratch_reset(sc);
}
