/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef NVMTL_SURFACE_KEEP_H
#define NVMTL_SURFACE_KEEP_H

#include <stdint.h>
#include <stdlib.h>

/*
 * WindowServer's surface-backing pin policy (pure; no IOSurface or Objective-C types).
 *
 * nvmtl_surface_keep() historically dropped a backing as soon as the process's
 * last transient IOSurfaceRef went away (CFGetRetainCount(_surf) == 1: only the
 * backing itself holds it). A live WindowServer sample (Item #83, 5 s, 1 ms)
 * showed the resulting GPUVM thrash: 604/922 composite samples were in
 * newTextureWithDescriptor:iosurface:plane:, dominated by an UNMAP in a
 * previous backing's dealloc followed by a MAP/export of the same surface on
 * the next frame. A bounded grace window keeps the backing (and its GPUVM
 * mapping) across that gap. The caps keep the retention strictly bounded even
 * when a surface is never wrapped again.
 *
 * Wave 8B RC2 (Item 221): on a 2560x1600@120Hz desktop a full-res IOSurface
 * backing is ~16 MiB, so the historical 64-entry / 256 MiB cap held only ~15-16
 * full-res surfaces and LRU-evicted the display swapchain while it was still in
 * use, forcing a cold phx_ss_export + radv_bo_from_ptr/acd_kext_gem_va on
 * WindowServer's main thread (~19% of CGXUpdateDisplay). The defaults are raised
 * to 128 entries / 512 MiB, overridable through NVMTL_SURF_KEEP_MAX_ENTRIES /
 * NVMTL_SURF_KEEP_MAX_BYTES, with conservative clamps so neither a 0 (which would
 * evict everything) nor a huge value (which would pin the whole GPUVM) can be
 * configured by accident. Byte-budget accounting is deduplicated per unique
 * (IOSurfaceID, plane): descriptor-variant wrappers of one root surface share the
 * same GPUVM span and must not each consume a separate 16 MiB slice of the budget.
 *
 * NVMTL_SURF_KEEP_GRACE_MS=0 restores the old immediate-release behaviour.
 */
#define NVMTL_SURF_KEEP_DEFAULT_GRACE_MS 500u
#define NVMTL_SURF_KEEP_MAX_GRACE_MS     5000u

/* Defaults are the shipping desktop policy; the MIN/LIMIT values bound every
 * env override so a typo cannot disable the pin (MIN) or exhaust GPUVM (LIMIT). */
#define NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES 128u
#define NVMTL_SURF_KEEP_MIN_ENTRIES         16u
#define NVMTL_SURF_KEEP_LIMIT_MAX_ENTRIES   1024u
#define NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES   (512ull * 1024ull * 1024ull)
#define NVMTL_SURF_KEEP_MIN_BYTES           (64ull * 1024ull * 1024ull)
#define NVMTL_SURF_KEEP_LIMIT_MAX_BYTES     (4ull * 1024ull * 1024ull * 1024ull)

/* Legacy names kept for source compatibility: they name the same defaults. */
#define NVMTL_SURF_KEEP_MAX_ENTRIES NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES
#define NVMTL_SURF_KEEP_MAX_BYTES   NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES

enum {
    NVMTL_SURF_KEEP_HOLD  = 0,
    NVMTL_SURF_KEEP_EVICT = 1,
};

/* Parsed grace window in milliseconds: absent/invalid -> 500, "0" -> 0 (kill switch), >5000 clamps. */
static inline uint64_t nvmtl_surface_keep_grace_ms(const char *value)
{
    uint64_t ms = NVMTL_SURF_KEEP_DEFAULT_GRACE_MS;
    if (value && value[0] && value[0] != '-') {
        char *end = NULL;
        const unsigned long long parsed = strtoull(value, &end, 10);
        if (end && end != value && *end == '\0') ms = (uint64_t)parsed;
    }
    return ms > NVMTL_SURF_KEEP_MAX_GRACE_MS ? NVMTL_SURF_KEEP_MAX_GRACE_MS : ms;
}

static inline uint64_t nvmtl_surface_keep_grace_ns(const char *value)
{
    return nvmtl_surface_keep_grace_ms(value) * 1000000ull;
}

/* Parse a decimal limit (entries or bytes), then clamp into [min, limit]. An
 * absent, empty, negative, or non-numeric value yields the default; every
 * accepted value is clamped, so a 0 cannot disable retention and an absurd
 * value cannot exceed the hard bound. */
static inline uint64_t nvmtl_surface_keep_clamp_limit(const char *value, uint64_t def,
                                                      uint64_t min_value, uint64_t limit_value)
{
    uint64_t v = def;
    if (value && value[0] && value[0] != '-') {
        char *end = NULL;
        const unsigned long long parsed = strtoull(value, &end, 10);
        if (end && end != value && *end == '\0') v = (uint64_t)parsed;
    }
    if (v < min_value) v = min_value;
    if (v > limit_value) v = limit_value;
    return v;
}

static inline uint64_t nvmtl_surface_keep_max_entries(const char *value)
{
    return nvmtl_surface_keep_clamp_limit(value, NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES,
                                          NVMTL_SURF_KEEP_MIN_ENTRIES,
                                          NVMTL_SURF_KEEP_LIMIT_MAX_ENTRIES);
}

static inline uint64_t nvmtl_surface_keep_max_bytes(const char *value)
{
    return nvmtl_surface_keep_clamp_limit(value, NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES,
                                          NVMTL_SURF_KEEP_MIN_BYTES,
                                          NVMTL_SURF_KEEP_LIMIT_MAX_BYTES);
}

/* Explicit-cap form: true when the keep table exceeds either bound. */
static inline int nvmtl_surface_keep_over_cap(uint64_t count, uint64_t bytes,
                                              uint64_t max_entries, uint64_t max_bytes)
{
    return count > max_entries || bytes > max_bytes;
}

/* Default-cap form (kept for callers/tests that use the shipping policy). */
static inline int nvmtl_surface_keep_over_cap_default(uint64_t count, uint64_t bytes)
{
    return nvmtl_surface_keep_over_cap(count, bytes, NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES,
                                       NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES);
}

/* Identity of the GPUVM span a backing pins: the IOSurface object and its plane.
 * Descriptor-variant wrappers (fbo / resource options / requested format) of one
 * surface resolve to the same id and must be counted once in the byte budget. */
static inline uint64_t nvmtl_surface_keep_uid(uint32_t surface_id, uint32_t plane)
{
    return ((uint64_t)surface_id << 8) | ((uint64_t)plane & 0xffu);
}

/* ---- unique-(IOSurfaceID, plane) byte accounting ------------------------------------------------
 * The keep table can hold several descriptor-variant entries for one surface. The GPUVM cost is per
 * unique (sid, plane), so this accumulator counts each identity once and tracks how many entries
 * reference it. It is the exact model production uses for its LRU byte budget, and is exhaustively
 * unit-testable without IOSurface/Objective-C. */
#define NVMTL_SURF_KEEP_ACCT_CAP 1024u

typedef struct nvmtl_surface_keep_acct_item {
    uint32_t sid;
    uint32_t plane;
    uint32_t count;
    uint32_t _reserved;
    uint64_t bytes;
} nvmtl_surface_keep_acct_item;

typedef struct nvmtl_surface_keep_acct {
    uint32_t n;
    uint32_t _reserved;
    nvmtl_surface_keep_acct_item items[NVMTL_SURF_KEEP_ACCT_CAP];
} nvmtl_surface_keep_acct;

static inline void nvmtl_surface_keep_acct_reset(nvmtl_surface_keep_acct *a)
{
    if (a) a->n = 0;
}

/* Add one entry's backing. Merges into an existing identity (count++, bytes = max). Returns 1 on
 * success, 0 if the accumulator is full (the caller then over-counts that entry conservatively). */
static inline int nvmtl_surface_keep_acct_add(nvmtl_surface_keep_acct *a, uint32_t sid, uint32_t plane,
                                              uint64_t bytes)
{
    if (!a) return 0;
    for (uint32_t i = 0; i < a->n; i++) {
        if (a->items[i].sid == sid && a->items[i].plane == plane) {
            a->items[i].count++;
            if (bytes > a->items[i].bytes) a->items[i].bytes = bytes;
            return 1;
        }
    }
    if (a->n >= NVMTL_SURF_KEEP_ACCT_CAP) return 0;
    nvmtl_surface_keep_acct_item *it = &a->items[a->n++];
    it->sid = sid; it->plane = plane; it->count = 1; it->bytes = bytes;
    return 1;
}

/* Remove one entry's backing. When the last reference goes, the identity (and its bytes) leaves the
 * budget. Returns the remaining reference count for the identity (0 when removed/absent). */
static inline uint32_t nvmtl_surface_keep_acct_remove(nvmtl_surface_keep_acct *a, uint32_t sid, uint32_t plane)
{
    if (!a) return 0;
    for (uint32_t i = 0; i < a->n; i++) {
        if (a->items[i].sid == sid && a->items[i].plane == plane) {
            if (a->items[i].count > 1) { a->items[i].count--; return a->items[i].count; }
            a->items[i] = a->items[a->n - 1];
            a->n--;
            return 0;
        }
    }
    return 0;
}

static inline uint64_t nvmtl_surface_keep_acct_unique_bytes(const nvmtl_surface_keep_acct *a)
{
    if (!a) return 0;
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < a->n; i++) bytes += a->items[i].bytes;
    return bytes;
}

static inline uint32_t nvmtl_surface_keep_acct_unique(const nvmtl_surface_keep_acct *a)
{
    return a ? a->n : 0;
}

/* Pick the least-recently-used slot: the smallest used_ns; ties keep the earlier slot. Returns n when
 * empty. Production builds the arrays from its keep table and evicts this slot, so the LRU decision is
 * identical in the unit test and in the driver. */
static inline uint32_t nvmtl_surface_keep_lru_pick(const uint64_t *used_ns, uint32_t n)
{
    uint32_t best = n;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < n; i++) {
        if (used_ns[i] < oldest) { oldest = used_ns[i]; best = i; }
    }
    return best;
}

/*
 * A cache hit is use: clear any grace countdown and refresh LRU recency.
 * WindowServer drops its transient local IOSurfaceRef between frames while the
 * backing keeps serving the cache, so the sweep must not age an actively hit
 * backing toward eviction just because another surface inserted in between.
 */
static inline void nvmtl_surface_keep_touch(uint64_t now_ns, uint64_t *stamp_ns, uint64_t *used_ns)
{
    if (stamp_ns) *stamp_ns = 0;
    if (used_ns) *used_ns = now_ns;
}

/*
 * Decide one existing backing's fate.
 *   externally_retained: the IOSurface has a reference besides the backing's own CFRetain
 *                        (CFGetRetainCount > 1); the application still owns it, so pin it and
 *                        clear any grace stamp.
 *   stamp_ns:            0 = not currently in grace; otherwise the first time the backing was
 *                        observed with no external reference. It is never refreshed while the
 *                        backing stays unreferenced, so the window is bounded from first sight.
 * A grace_ms value of 0 evicts an unreferenced backing immediately (kill switch). A non-monotonic
 * clock (now < stamp) holds rather than evicting early.
 */
static inline int nvmtl_surface_keep_observe(uint64_t now_ns, uint64_t grace_ns,
                                             uint64_t *stamp_ns, int externally_retained)
{
    if (!stamp_ns) return NVMTL_SURF_KEEP_EVICT;
    if (externally_retained) {
        *stamp_ns = 0;
        return NVMTL_SURF_KEEP_HOLD;
    }
    if (grace_ns == 0) return NVMTL_SURF_KEEP_EVICT;
    if (*stamp_ns == 0) {
        *stamp_ns = now_ns ? now_ns : 1;
        return NVMTL_SURF_KEEP_HOLD;
    }
    if (now_ns >= *stamp_ns && now_ns - *stamp_ns >= grace_ns)
        return NVMTL_SURF_KEEP_EVICT;
    return NVMTL_SURF_KEEP_HOLD;
}

#endif
