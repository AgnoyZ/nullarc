/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef NVMTL_SURFACE_KEEP_H
#define NVMTL_SURFACE_KEEP_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_srgb_storage_compat.h"   /* nvmtl_srgb_linear_twin: the sRGB/linear view twin pair */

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
 * (IOSurfaceID, plane) are NOT one GPUVM span when root sharing is off (or when the variants are
 * incompatible): each gets a dedicated root with its own import. Deduplicating by (IOSurfaceID, plane)
 * let the keep table pin up to max_entries roots while the budget reported a single span (Item 229). */

/* One root backing's pinned bytes: the largest of the surface allocation, the imported host span and
 * the family-VRAM span, plus every retired backing still alive from an in-place epoch upgrade. Retired
 * Host Bos stay mapped until the root dies, so omitting them would undercount wired memory. Saturates
 * instead of wrapping. */
static inline uint64_t nvmtl_surface_keep_root_bytes(uint64_t surf_alloc, uint64_t host_span,
                                                     uint64_t vram_size, uint64_t retired_bytes)
{
    uint64_t bytes = surf_alloc;
    if (host_span > bytes) bytes = host_span;
    if (vram_size > bytes) bytes = vram_size;
    if (retired_bytes > UINT64_MAX - bytes) return UINT64_MAX;
    return bytes + retired_bytes;
}

/* Bytes held by one retired backing: its host buffer span or its private image allocation. */
static inline uint64_t nvmtl_surface_keep_retired_bytes(uint64_t buf_size, uint64_t img_alloc)
{
    return buf_size > img_alloc ? buf_size : img_alloc;
}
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

/* Multi-entry IOSurface ownership predicate:
 * A biplanar / multi-planar video IOSurface (e.g. NV12 / P010 plane 0 + plane 1) or
 * multi-descriptor surface places `internal_keep_refs` (>= 1) root entries into `keep`,
 * each holding its own CFRetain(_surf) (_surfOwned == YES). Once all external owners
 * release the IOSurfaceRef, CFGetRetainCount(_surf) settles at `internal_keep_refs`
 * rather than 1. Comparing against `internal_keep_refs` breaks the self-pinning cycle
 * while still protecting any surface that has at least one non-keep reference. */
static inline int nvmtl_surface_keep_has_external_owner(long cf_retain_count,
                                                        long internal_keep_refs)
{
    const long baseline = internal_keep_refs > 0 ? internal_keep_refs : 1;
    return cf_retain_count > baseline ? 1 : 0;
}

/*
 * Decide one existing backing's fate.
 *   externally_retained: the IOSurface has a reference besides the keep table's own CFRetain(s)
 *                        (CFGetRetainCount > internal_keep_refs); the application still owns it,
 *                        so pin it and clear any grace stamp.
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

/* ---- Wave 9A: shared root backing across compatible descriptor variants ------------------------
 * One (IOSurfaceID, plane) owns ONE root backing: its imported Host Bo (or private image), its
 * selector-23 SurfShare export and its nvk_image generation. Descriptor variants (fbo / ropt /
 * compatible pixel-format views) reuse that root through lightweight alias wrappers instead of each
 * importing a second Host Bo and exporting again. Compatibility is fail-closed: a descriptor the
 * root's image cannot serve (different dimensions, pitch/alloc, surface pixel format, element size,
 * non-sRGB-twin format, ShaderWrite on a non-storage root, non-2D/multi-mip/multi-layer) gets its own
 * dedicated root exactly as before.
 *
 * Kill switch: NVMTL_WS_SHARE_ROOT_BACKING=0 (or "off"/"false"/"no") disables root sharing and
 * restores per-descriptor-variant roots. NVMTL_WS_HOTPATH_OPT=0 also disables it.
 */
#define NVMTL_SURF_ROOT_SHARE_ENV "NVMTL_WS_SHARE_ROOT_BACKING"
#define NVMTL_SURF_ROOT_USAGE_SHADER_WRITE 0x2u   /* mirrors MTLTextureUsageShaderWrite */

/* Parse the kill switch: absent/empty/anything but an explicit disable string -> ON (1). */
static inline int nvmtl_surface_root_share_parse_env(const char *value)
{
    if (!value || value[0] == '\0') return 1;
    const char *p = value;
    while (*p == ' ' || *p == '\t') p++;
    char norm[8];
    size_t n = 0;
    while (*p && *p != ' ' && *p != '\t') {
        char c = *p++;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (n + 1 < sizeof norm) norm[n++] = c;
        else return 1;   /* unrecognized long token: keep the default ON */
    }
    norm[n] = '\0';
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '\0') return 1;
    if (!strcmp(norm, "0") || !strcmp(norm, "off") || !strcmp(norm, "false") || !strcmp(norm, "no"))
        return 0;
    return 1;
}

/* Root sharing is active only while the hot path and the explicit kill switch both allow it. */
static inline int nvmtl_surface_root_share_enabled(int hotpath_enabled, const char *value)
{
    return hotpath_enabled && nvmtl_surface_root_share_parse_env(value);
}

typedef struct nvmtl_surface_root_info {
    uint32_t surface_id;
    uint32_t plane;
    uint32_t width;
    uint32_t height;
    uint32_t surface_pixel_format;
    uint64_t bytes_per_row;
    uint64_t alloc_size;
    uint32_t mtl_format;
    uint32_t vk_format;
    uint32_t bpp;
    uint32_t a8;
    uint32_t mtl_type;
    uint32_t mips;
    uint32_t layers;
    uint32_t usage;
    uint8_t has_image;
    uint8_t storage;
    uint8_t host_backed;
    uint8_t vram_backed;
} nvmtl_surface_root_info;

/* A view of a different format is safe only for the sRGB/linear twin pair (same element layout). */
static inline int nvmtl_surface_root_format_view_compatible(uint32_t root_vk_format, uint32_t req_vk_format)
{
    if (root_vk_format == req_vk_format) return 1;
    if (nvmtl_srgb_linear_twin(root_vk_format) == req_vk_format) return 1;
    if (nvmtl_srgb_linear_twin(req_vk_format) == root_vk_format) return 1;
    return 0;
}

/* Fail-closed compatibility between an existing root backing and a requested descriptor. */
static inline int nvmtl_surface_root_compatible(const nvmtl_surface_root_info *root,
                                                const nvmtl_surface_root_info *req)
{
    if (!root || !req) return 0;
    if (!root->has_image || root->surface_id == 0u || root->vk_format == 0u || root->bpp == 0u) return 0;
    if (root->surface_id != req->surface_id || root->plane != req->plane) return 0;
    if (root->width != req->width || root->height != req->height) return 0;
    if (root->surface_pixel_format != req->surface_pixel_format) return 0;
    if (root->bytes_per_row != req->bytes_per_row || root->alloc_size != req->alloc_size) return 0;
    if (root->mtl_type != 2u || req->mtl_type != 2u) return 0;
    if (root->mips != 1u || root->layers != 1u) return 0;
    if (req->mips > 1u || req->layers > 1u) return 0;
    if (root->a8 != req->a8) return 0;
    const int same_vk = (root->vk_format == req->vk_format && root->bpp == req->bpp);
    if (same_vk) {
        if ((req->usage & NVMTL_SURF_ROOT_USAGE_SHADER_WRITE) && !root->storage) return 0;
        return 1;
    }
    /* Cross-format view: same element size, sRGB/linear twin pair only, and no ShaderWrite. A storage
     * view plan is built from the root's own mutable-format image at creation; a different-format
     * wrapper asking to write storage must get its own root. */
    if (root->bpp != req->bpp) return 0;
    if (req->usage & NVMTL_SURF_ROOT_USAGE_SHADER_WRITE) return 0;
    return nvmtl_surface_root_format_view_compatible(root->vk_format, req->vk_format);
}

#endif
