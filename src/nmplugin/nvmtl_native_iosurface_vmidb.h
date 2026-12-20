/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_iosurface_vmidb.h - Wave 7A / P10-3a (Item 198):
 * Bounded, thread-safe IOSurface -> VMID-B BO Import Cache & Lifecycle Manager.
 *
 * Pure C11 + POSIX pthreads. ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime,
 * ZERO direct IOKit calls. All selector-23 SURF_SHARE IMPORT / RELEASE calls
 * flow strictly through the injectable `nvmtl_iosurface_vmidb_ops` vtable
 * (backed in production by `nvmtl_native_phx_transport.c`).
 *
 * Design invariants:
 *   1. Strict fail-closed geometry & format validation before any import call:
 *        - is_iosurface == 1 and tiling == NVMTL_G1_TILING_LINEAR_IOSURFACE
 *        - surface_id != 0, plane == 0 (SurfaceShare v1 plane-0 contract)
 *        - width/height in [1, 16384], supported G1 format with valid bpp
 *        - row_pitch_bytes 256B-aligned, >= width * bpp, pitch_px <= 16384
 *        - alloc_bytes >= row_pitch_bytes * height and <= 64 GiB
 *   2. Post-import VA sanity & VMID-A isolation check:
 *        - nonzero bo_handle, nonzero canonical 48-bit 256B-aligned gpu_va
 *        - no address-space overflow and zero overlap with caller's vmid_a_va
 *        - any post-import refusal immediately calls ops.bo_free() (0 BO leaks)
 *   3. Refcounted leases + bounded LRU eviction + deterministic dealloc/shutdown
 *      cleanup:
 *        - Cache key: (surface_id, plane, generation, format, width, height,
 *          row_pitch_bytes, alloc_bytes).
 *        - Stale generation/geometry for the same (surface_id, plane) is retired
 *          (freed immediately if refcount == 0, or on final lease release).
 *        - Texture dealloc invalidation (`invalidate_surface`) frees immediately
 *          when unpinned or defers until the last in-flight lease releases.
 *        - `destroy()` deterministically releases every remaining imported BO.
 */
#ifndef NVMTL_NATIVE_IOSURFACE_VMIDB_H
#define NVMTL_NATIVE_IOSURFACE_VMIDB_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_render_g1_plan.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Matches NVMTL_NATIVE_BO_IOSURFACE and NVMTL_NATIVE_MAX_BO_BYTES in nvmtl_native_device.h. */
#define NVMTL_IOSURF_VMIDB_BO_FLAG_IOSURFACE  (1u << 1)
#define NVMTL_IOSURF_VMIDB_MAX_BYTES          (1ull << 36)
#define NVMTL_IOSURF_VMIDB_PAGE_ALIGN         4096ull

#define NVMTL_IOSURF_VMIDB_DEFAULT_CAPACITY   64u
#define NVMTL_IOSURF_VMIDB_MAX_CAPACITY       256u
#define NVMTL_IOSURF_VMIDB_PLANE_ANY          UINT32_MAX

/* ---- Status Codes & Fallback Reason Mapping --------------------------------------------------------------------- */

typedef enum {
    NVMTL_IOSURF_VMIDB_OK                  = 0,
    NVMTL_IOSURF_VMIDB_ERR_INVALID         = -1, /* NULL argument or zero surface_id */
    NVMTL_IOSURF_VMIDB_ERR_NOT_IOSURFACE   = -2, /* is_iosurface == 0 */
    NVMTL_IOSURF_VMIDB_ERR_NONLINEAR       = -3, /* tiling != LINEAR_IOSURFACE */
    NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_PLANE = -4, /* plane != 0 */
    NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_FMT = -5, /* unsupported pixel format */
    NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY    = -6, /* zero/oob dims, unaligned pitch, short alloc */
    NVMTL_IOSURF_VMIDB_ERR_NO_TRANSPORT    = -7, /* transport vtable unavailable or detached */
    NVMTL_IOSURF_VMIDB_ERR_IMPORT_FAILED   = -8, /* selector-23 IMPORT / GEMVA MAP failed */
    NVMTL_IOSURF_VMIDB_ERR_BAD_VA          = -9, /* imported handle/VA invalid or misaligned */
    NVMTL_IOSURF_VMIDB_ERR_VMID_POISON     = -10,/* imported VA overlaps RADV VMID-A address */
    NVMTL_IOSURF_VMIDB_ERR_CACHE_FULL      = -11,/* all cache slots pinned (refcount > 0) */
} nvmtl_iosurface_vmidb_status;

/* Maps an import status code to the exact G1 fallback reason bitmask (NVMTL_G1_FB_*). */
uint64_t nvmtl_iosurface_vmidb_status_to_g1_fb(nvmtl_iosurface_vmidb_status st);
const char *nvmtl_iosurface_vmidb_status_name(nvmtl_iosurface_vmidb_status st);

/* ---- Injectable Transport Vtable -------------------------------------------------------------------------------- */

/* Matches nvmtl_native_transport_ops::bo_import_iosurface and ::bo_free verbatim. */
typedef struct {
    int (*bo_import_iosurface)(void *ctx, uint32_t surface_id, uint64_t size, uint64_t align,
                               uint32_t flags, uint32_t *out_bo_handle, uint64_t *out_gpu_va);
    int (*bo_free)(void *ctx, uint32_t bo_handle);
    void *ctx;
} nvmtl_iosurface_vmidb_ops;

/* ---- Surface Descriptor, Lease Token & Telemetry ---------------------------------------------------------------- */

typedef struct {
    uint32_t                surface_id;
    uint32_t                plane;
    uint32_t                generation;
    uint32_t                width;
    uint32_t                height;
    uint32_t                row_pitch_bytes;
    uint64_t                alloc_bytes;
    nvmtl_g1_pixel_format   format;
    nvmtl_g1_surface_tiling tiling;
    int                     is_iosurface;
    uint64_t                vmid_a_va; /* optional RADV VMID-A VA for overlap poison guard */
} nvmtl_iosurface_vmidb_desc;

/* Populate a cache import descriptor directly from a G1 surface descriptor. */
void nvmtl_iosurface_vmidb_desc_from_g1_surface(const nvmtl_g1_surface_desc *surf,
                                                nvmtl_iosurface_vmidb_desc *out);

typedef struct {
    uint64_t entry_id;       /* nonzero unique lease token; 0 = invalid/empty lease */
    uint32_t bo_handle;      /* imported VMID-B BO handle */
    uint32_t surface_id;
    uint32_t plane;
    uint32_t generation;
    uint64_t gpu_va;         /* validated 256B-aligned canonical 48-bit VMID-B GPU VA */
    uint64_t imported_bytes; /* page-aligned imported byte span */
} nvmtl_iosurface_vmidb_lease;

typedef struct {
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t imports_ok;
    uint64_t import_failures;
    uint64_t nonlinear_rejects;
    uint64_t geometry_rejects;
    uint64_t format_rejects;
    uint64_t plane_rejects;
    uint64_t bad_va_rejects;
    uint64_t poison_rejects;
    uint64_t no_transport_rejects;
    uint64_t cache_full_rejects;
    uint64_t evictions;
    uint64_t stale_invalidations;
    uint64_t dealloc_invalidations;
    uint64_t bo_frees;
    uint32_t capacity;
    uint32_t live_entries;
    uint32_t pinned_entries;
} nvmtl_iosurface_vmidb_stats;

typedef struct nvmtl_iosurface_vmidb_cache nvmtl_iosurface_vmidb_cache;

/* ---- Cache Lifecycle & Operations ------------------------------------------------------------------------------- */

/* Create a bounded cache (max_entries == 0 selects NVMTL_IOSURF_VMIDB_DEFAULT_CAPACITY).
 * `ops` may have NULL callbacks to represent an unavailable transport (fails closed on acquire). */
nvmtl_iosurface_vmidb_cache *nvmtl_iosurface_vmidb_cache_create(const nvmtl_iosurface_vmidb_ops *ops,
                                                                uint32_t max_entries);

/* Deterministically frees every remaining live imported BO via ops.bo_free() and destroys the cache.
 * Safe on NULL. */
void nvmtl_iosurface_vmidb_cache_destroy(nvmtl_iosurface_vmidb_cache *cache);

/* Look up or import a linear IOSurface into VMID B and return a refcounted lease.
 * On failure, zeroes *out_lease, writes exact NVMTL_G1_FB_* mask to *out_fb_mask (if non-NULL),
 * leaks zero BOs, and returns a negative nvmtl_iosurface_vmidb_status. */
nvmtl_iosurface_vmidb_status nvmtl_iosurface_vmidb_acquire(nvmtl_iosurface_vmidb_cache *cache,
                                                           const nvmtl_iosurface_vmidb_desc *desc,
                                                           nvmtl_iosurface_vmidb_lease *out_lease,
                                                           uint64_t *out_fb_mask);

/* Increment the refcount on an active lease (e.g. when transferring ownership to an async GPU submit).
 * Returns NVMTL_IOSURF_VMIDB_OK on success or NVMTL_IOSURF_VMIDB_ERR_INVALID if lease is unknown/dead. */
nvmtl_iosurface_vmidb_status nvmtl_iosurface_vmidb_retain(nvmtl_iosurface_vmidb_cache *cache,
                                                          const nvmtl_iosurface_vmidb_lease *lease);

/* Decrement the refcount on a lease. If the entry was retired (stale or invalidated on dealloc) and
 * its refcount reaches 0, immediately frees the BO via ops.bo_free(). Safe on NULL / zero entry_id. */
void nvmtl_iosurface_vmidb_release(nvmtl_iosurface_vmidb_cache *cache,
                                   const nvmtl_iosurface_vmidb_lease *lease);

/* Invalidate all cache entries matching (surface_id, plane) (use NVMTL_IOSURF_VMIDB_PLANE_ANY to match
 * every plane for surface_id). Unpinned entries are freed immediately; pinned entries are marked retired
 * and freed deterministically when their final lease is released. Returns number of entries affected. */
uint32_t nvmtl_iosurface_vmidb_invalidate_surface(nvmtl_iosurface_vmidb_cache *cache,
                                                  uint32_t surface_id,
                                                  uint32_t plane);

/* Evict all unpinned entries immediately and mark pinned entries retired. Returns entries freed now. */
uint32_t nvmtl_iosurface_vmidb_flush(nvmtl_iosurface_vmidb_cache *cache);

/* Thread-safe telemetry snapshot and sanitized one-line formatter (no pointers, cookies, or PII). */
void nvmtl_iosurface_vmidb_stats_get(const nvmtl_iosurface_vmidb_cache *cache,
                                     nvmtl_iosurface_vmidb_stats *out);
size_t nvmtl_iosurface_vmidb_format_stats(const nvmtl_iosurface_vmidb_stats *st,
                                          char *buf, size_t buf_len);

/* ---- Narrow Bridge into nvmtl_native_phx_transport.c (no nvmtl_native_device.h include needed) ----------------- */

struct nvmtl_phx_transport;
int nvmtl_phx_iosurface_transport_open_borrowed(uint64_t borrowed_conn,
                                                uint64_t va_low_base_override,
                                                int allow_system_iokit,
                                                struct nvmtl_phx_transport **out_tr);
void nvmtl_phx_iosurface_transport_close(struct nvmtl_phx_transport *tr);
int nvmtl_phx_iosurface_transport_register_cookie(struct nvmtl_phx_transport *tr,
                                                  uint32_t surface_id,
                                                  uint32_t plane,
                                                  uint64_t cookie);
int nvmtl_phx_iosurface_transport_unregister_cookie(struct nvmtl_phx_transport *tr,
                                                    uint32_t surface_id,
                                                    uint32_t plane);
int nvmtl_phx_iosurface_transport_bind_ops(struct nvmtl_phx_transport *tr,
                                           int (**out_import_fn)(void *, uint32_t, uint64_t, uint64_t, uint32_t,
                                                                 uint32_t *, uint64_t *),
                                           int (**out_free_fn)(void *, uint32_t),
                                           void **out_ctx);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_IOSURFACE_VMIDB_H */
