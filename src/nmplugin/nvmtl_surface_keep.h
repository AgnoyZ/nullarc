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
 * NVMTL_SURF_KEEP_GRACE_MS=0 restores the old immediate-release behaviour.
 */
#define NVMTL_SURF_KEEP_DEFAULT_GRACE_MS 500u
#define NVMTL_SURF_KEEP_MAX_GRACE_MS     5000u
#define NVMTL_SURF_KEEP_MAX_ENTRIES      64u
#define NVMTL_SURF_KEEP_MAX_BYTES        (256ull * 1024ull * 1024ull)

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

static inline int nvmtl_surface_keep_over_cap(uint64_t count, uint64_t bytes)
{
    return count > NVMTL_SURF_KEEP_MAX_ENTRIES || bytes > NVMTL_SURF_KEEP_MAX_BYTES;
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
