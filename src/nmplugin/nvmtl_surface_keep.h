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
 * WindowServer's main thread (~19% of CGXUpdateDisplay). WindowServer therefore
 * defaults to 128 entries / 512 MiB. Every other process keeps the historical
 * 64 entries / 256 MiB, because each process pins its own Host Bos and the
 * kernel wired budget is shared across all of them. NVMTL_SURF_KEEP_MAX_ENTRIES
 * / NVMTL_SURF_KEEP_MAX_BYTES override either default, with conservative clamps
 * so neither a 0 (which would evict everything) nor a huge value (which would
 * pin the whole GPUVM) can be configured by accident.
 *
 * Wave 8C (Item 229): the byte budget sums _surfKeepBytes over every keep entry.
 * Each keep entry is a ROOT backing with its own imported Host Bo (or private
 * image): descriptor-variant wrappers are separate roots with separate imports
 * (only cache-hit aliases share a root, and aliases are never inserted into
 * keep). Deduplicating the budget by (IOSurfaceID, plane) therefore undercounted
 * the pinned wired memory by up to the entry cap: a process could pin 128 roots
 * of one surface while the budget reported one span. WindowServer reached its
 * kernel per-client host-import cap (4 GiB) that way, every later host import was
 * refused (debug.phx_mem_ref_host), and surfaces fell back to private images
 * with CPU copies (nvmtl_vk_image_write) and per-frame destroy/create churn.
 *
 * NVMTL_SURF_KEEP_GRACE_MS=0 restores the old immediate-release behaviour.
 */
#define NVMTL_SURF_KEEP_DEFAULT_GRACE_MS 500u
#define NVMTL_SURF_KEEP_MAX_GRACE_MS     5000u

/* Defaults are the shipping desktop policy; the MIN/LIMIT values bound every
 * env override so a typo cannot disable the pin (MIN) or exhaust GPUVM (LIMIT). */
#define NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES 128u   /* WindowServer */
#define NVMTL_SURF_KEEP_APP_MAX_ENTRIES     64u    /* every other process */
#define NVMTL_SURF_KEEP_MIN_ENTRIES         16u
#define NVMTL_SURF_KEEP_LIMIT_MAX_ENTRIES   1024u
#define NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES   (512ull * 1024ull * 1024ull)  /* WindowServer */
#define NVMTL_SURF_KEEP_APP_MAX_BYTES       (256ull * 1024ull * 1024ull)  /* every other process */
#define NVMTL_SURF_KEEP_MIN_BYTES           (64ull * 1024ull * 1024ull)
#define NVMTL_SURF_KEEP_LIMIT_MAX_BYTES     (4ull * 1024ull * 1024ull * 1024ull)
/* Stack-array bound for the LRU pick: the keep table never holds more than the entry limit plus the fresh insert. */
#define NVMTL_SURF_KEEP_PICK_CAP            (NVMTL_SURF_KEEP_LIMIT_MAX_ENTRIES + 1u)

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

/* Process-scoped defaults: WindowServer may retain the larger desktop swapchain
 * working set; every other process keeps the historical bound. An explicit env
 * value overrides either default and is clamped identically. */
static inline uint64_t nvmtl_surface_keep_max_entries_proc(const char *value, int window_server)
{
    return nvmtl_surface_keep_clamp_limit(value,
                                          window_server ? NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES
                                                        : NVMTL_SURF_KEEP_APP_MAX_ENTRIES,
                                          NVMTL_SURF_KEEP_MIN_ENTRIES,
                                          NVMTL_SURF_KEEP_LIMIT_MAX_ENTRIES);
}

static inline uint64_t nvmtl_surface_keep_max_bytes_proc(const char *value, int window_server)
{
    return nvmtl_surface_keep_clamp_limit(value,
                                          window_server ? NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES
                                                        : NVMTL_SURF_KEEP_APP_MAX_BYTES,
                                          NVMTL_SURF_KEEP_MIN_BYTES,
                                          NVMTL_SURF_KEEP_LIMIT_MAX_BYTES);
}

/* Explicit-cap form: true when the keep table exceeds either bound. */
static inline int nvmtl_surface_keep_over_cap(uint64_t count, uint64_t bytes,
                                              uint64_t max_entries, uint64_t max_bytes)
{
    return count > max_entries || bytes > max_bytes;
}

/* Default-cap form (WindowServer shipping policy, kept for callers/tests). */
static inline int nvmtl_surface_keep_over_cap_default(uint64_t count, uint64_t bytes)
{
    return nvmtl_surface_keep_over_cap(count, bytes, NVMTL_SURF_KEEP_DEFAULT_MAX_ENTRIES,
                                       NVMTL_SURF_KEEP_DEFAULT_MAX_BYTES);
}

/* ---- per-root byte accounting --------------------------------------------------------------------
 * Every keep entry is a distinct root backing that owns its own imported Host Bo (or private image).
 * The kernel charges each import to the process's host-import budget (and the shared wired budget),
 * so the pinned bytes are the plain sum of every entry's backing size. Two entries for the same
 * (IOSurfaceID, plane) are NOT one GPUVM span: descriptor variants create separate roots, each with
 * its own import. Deduplicating by (IOSurfaceID, plane) let the keep table pin up to max_entries
 * roots while the budget reported a single span (Item 229). */
static inline uint64_t nvmtl_surface_keep_sum_bytes(const uint64_t *entry_bytes, uint32_t n)
{
    uint64_t total = 0;
    if (!entry_bytes) return 0;
    for (uint32_t i = 0; i < n; i++) total += entry_bytes[i];
    return total;
}

/* Saturating subtraction for one evicted root's bytes. */
static inline uint64_t nvmtl_surface_keep_sub_bytes(uint64_t total, uint64_t bytes)
{
    return bytes < total ? total - bytes : 0;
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
