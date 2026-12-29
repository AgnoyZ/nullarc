/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_heap.h - Deterministic GPUVM sub-allocator modeling Metal
 * MTLHeap (MTLHeapTypeAutomatic + MTLHeapTypePlacement).
 *
 * Pure C11, fixed-capacity, zero dynamic allocation and zero UB. Strictly
 * offline: no device, no GPU ring, no I/O.
 *
 * Features:
 *   - Alignment-preserving allocation for power-of-two alignments from 256 B
 *     through 64 KiB (required by GFX11 depth/stencil SW_MODE=24 64 KiB base).
 *   - Explicit placement allocations (`offset` relative to heap base) with
 *     `makeAliasable` overlay tracking and explicit hazard tracking mode
 *     (`Tracked` vs `Untracked`).
 *   - Sorted coalescing free-list plus an EOP-fence deferred retirement queue:
 *     freeing a range with `last_used_fence > completed_fence` moves it to the
 *     deferred queue and it is not returned to the free-list (and cannot be
 *     reallocated or placement-overlaid) until `completed_fence` reaches that
 *     fence. This prevents GPUVM use-after-free.
 *   - Budget/fragmentation telemetry.
 *
 * Physical accounting invariant (checked by nvmtl_heap_validate):
 *   used_bytes + deferred_bytes + free_bytes == total_bytes
 * where used_bytes is the union footprint of live allocations (aliased
 * overlays are not double-counted), deferred_bytes is the physical footprint
 * of freed ranges awaiting their fence that is not already covered by a live
 * alias, and free_bytes is the sum of free extents (always disjoint from both
 * live allocations and deferred ranges).
 */
#ifndef NVMTL_NATIVE_HEAP_H
#define NVMTL_NATIVE_HEAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_HEAP_MIN_ALIGN        256u
#define NVMTL_HEAP_MAX_ALIGN        65536u /* 64 KiB: GFX11 DB SW_64KB_Z_X base alignment */
#define NVMTL_HEAP_GRANULE_BYTES    256u
#define NVMTL_HEAP_MAX_ALLOCS       128u
#define NVMTL_HEAP_MAX_DEFERRED     128u
#define NVMTL_HEAP_MAX_FREE_RANGES  512u
#define NVMTL_HEAP_POOL_MAX_BLOCKS  256u
#define NVMTL_HEAP_SURFSHARE_MAX_SLOTS 256u

typedef enum {
    NVMTL_HEAP_OK = 0,
    NVMTL_HEAP_ERR_ARG,          /* null pointer or invalid type/hazard enum */
    NVMTL_HEAP_ERR_ALIGN,        /* alignment not pow2 256..64KiB or misaligned offset/range */
    NVMTL_HEAP_ERR_RANGE,        /* offset/size outside heap bounds */
    NVMTL_HEAP_ERR_OVERFLOW,     /* arithmetic overflow */
    NVMTL_HEAP_ERR_OOM,          /* no free extent fits (oom_count incremented) */
    NVMTL_HEAP_ERR_NOT_FOUND,    /* allocation id not live */
    NVMTL_HEAP_ERR_OVERLAP,      /* placement overlaps a live non-aliasable allocation */
    NVMTL_HEAP_ERR_HAZARD,       /* tracked hazard ordering / mixed tracked alias refused */
    NVMTL_HEAP_ERR_DEFERRED,     /* target range/id is pending EOP fence retirement */
    NVMTL_HEAP_ERR_CAPACITY,     /* fixed internal table capacity exhausted */
    NVMTL_HEAP_ERR_INVARIANT,    /* internal invariant violation (validation failure) */
} nvmtl_heap_status;

const char *nvmtl_heap_status_name(nvmtl_heap_status s);

/* MTLHeapTypeAutomatic (0) / MTLHeapTypePlacement (1) */
typedef enum {
    NVMTL_HEAP_TYPE_AUTOMATIC = 0,
    NVMTL_HEAP_TYPE_PLACEMENT = 1,
} nvmtl_heap_type;

/* MTLHazardTrackingModeTracked (0) / MTLHazardTrackingModeUntracked (1) */
typedef enum {
    NVMTL_HEAP_HAZARD_TRACKED = 0,
    NVMTL_HEAP_HAZARD_UNTRACKED = 1,
} nvmtl_heap_hazard_mode;

typedef struct {
    int      live;               /* 1 while the allocation is live */
    uint32_t id;                 /* unique allocation id (>= 1) */
    uint64_t offset;             /* byte offset relative to heap base */
    uint64_t va;                 /* absolute GPU VA = base_va + offset */
    uint64_t requested_size;     /* caller-requested byte length */
    uint64_t size;               /* 256B-granularity footprint */
    uint32_t align;              /* requested power-of-two alignment */
    uint32_t hazard;             /* nvmtl_heap_hazard_mode */
    uint64_t last_used_fence;    /* latest fence referencing this allocation */
    int      placement;          /* 1 if allocated via explicit placement */
    int      aliased;            /* 1 if overlapping another live allocation */
    int      aliasable;          /* 1 if make_aliasable() was called */
    uint32_t alias_group;        /* shared nonzero id for aliased overlaps */
} nvmtl_heap_alloc_info;

typedef struct {
    uint64_t total_bytes;
    uint64_t used_bytes;         /* union footprint of live allocations */
    uint64_t deferred_bytes;     /* physical bytes held only by deferred frees */
    uint64_t free_bytes;         /* sum of free extents */
    uint64_t peak_bytes;         /* high-water mark of physical occupied bytes */
    uint64_t alloc_count;        /* total successful allocations */
    uint64_t live_alloc_count;
    uint64_t free_count;         /* total frees accepted */
    uint64_t deferred_retire_count;
    uint64_t coalesce_count;     /* total adjacent free extents merged */
    uint64_t oom_count;          /* total allocation/placement OOM refusals */
    uint64_t reject_count;       /* total other align/range/hazard refusals */
    uint64_t alias_count;        /* total aliased placement allocations */
    uint64_t alias_tracked_count;
    uint64_t alias_untracked_count;
    uint64_t make_aliasable_count;
    uint64_t placement_count;
    uint32_t free_extent_count;
    uint64_t largest_free_bytes;
    uint64_t deferred_count;
    uint64_t completed_fence;
} nvmtl_heap_stats;

typedef struct {
    uint64_t offset;
    uint64_t size;
} nvmtl_heap_extent;

typedef struct {
    int               used;
    nvmtl_heap_alloc_info alloc;
} nvmtl_heap_slot;

typedef struct {
    int      used;
    uint32_t alloc_id;
    uint64_t offset;
    uint64_t size;
    uint64_t retire_fence;
    uint32_t hazard;
    int      placement;
    int      aliased;
    uint32_t alias_group;
} nvmtl_heap_deferred_entry;

typedef struct {
    uint64_t base_va;
    uint64_t total_bytes;
    nvmtl_heap_type type;
    uint64_t completed_fence;
    uint32_t next_id;
    uint32_t next_alias_group;
    nvmtl_heap_slot allocs[NVMTL_HEAP_MAX_ALLOCS];
    nvmtl_heap_deferred_entry deferred[NVMTL_HEAP_MAX_DEFERRED];
    uint32_t deferred_count;
    nvmtl_heap_extent free_ranges[NVMTL_HEAP_MAX_FREE_RANGES];
    uint32_t free_count;
    /* telemetry */
    uint64_t alloc_count;
    uint64_t free_count_total;
    uint64_t deferred_retire_count;
    uint64_t coalesce_count;
    uint64_t oom_count;
    uint64_t reject_count;
    uint64_t alias_count;
    uint64_t alias_tracked_count;
    uint64_t alias_untracked_count;
    uint64_t make_aliasable_count;
    uint64_t placement_count;
    uint64_t peak_bytes;
    /* cached physical accounting */
    uint64_t used_bytes;
    uint64_t deferred_bytes;
    uint64_t free_bytes;
} nvmtl_heap;

typedef enum {
    NVMTL_HEAP_POOL_BLOCK_FREE = 0,
    NVMTL_HEAP_POOL_BLOCK_ACTIVE = 1,
    NVMTL_HEAP_POOL_BLOCK_PENDING = 2,
    NVMTL_HEAP_POOL_BLOCK_CACHED = 3
} nvmtl_heap_pool_block_state;

typedef struct {
    nvmtl_heap_pool_block_state state;
    uint32_t alloc_id;
    uint64_t offset;
    uint64_t size;
    uint32_t align;
    uint64_t retire_fence;
} nvmtl_heap_pool_block;

typedef struct {
    uint64_t cached_bytes;
    uint64_t active_bytes;
    uint64_t pending_bytes;
    uint64_t acquire_count;
    uint64_t release_count;
    uint64_t reclaim_count;
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t trim_count;
    uint32_t active_count;
    uint32_t pending_count;
    uint32_t cached_count;
} nvmtl_heap_pool_stats;

typedef struct {
    nvmtl_heap *heap;
    nvmtl_heap_pool_block blocks[NVMTL_HEAP_POOL_MAX_BLOCKS];
    uint64_t cached_bytes;
    uint64_t active_bytes;
    uint64_t pending_bytes;
    uint64_t acquire_count;
    uint64_t release_count;
    uint64_t reclaim_count;
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t trim_count;
} nvmtl_heap_pool;

typedef struct {
    uint64_t surface_id;
    uint32_t plane;
    uint64_t generation;
    uint32_t alloc_id;
    uint64_t last_used_fence;
    int active;
    int pending_retire;
    uint64_t retire_fence;
} nvmtl_heap_surfshare_slot;

typedef struct {
    uint32_t active_slots;
    uint32_t pending_slots;
    uint32_t capacity;
    uint64_t binds;
    uint64_t retires;
    uint64_t reclaimed;
    uint64_t rejects;
} nvmtl_heap_surfshare_stats;

typedef struct {
    nvmtl_heap_surfshare_slot slots[NVMTL_HEAP_SURFSHARE_MAX_SLOTS];
    uint32_t capacity;
    uint64_t binds;
    uint64_t retires;
    uint64_t reclaimed;
    uint64_t rejects;
} nvmtl_heap_surfshare_table;

/* Initialize a heap covering [base_va, base_va + total_bytes).
 * base_va must be nonzero and 256B aligned; total_bytes must be a nonzero
 * multiple of 256 and base_va + total_bytes must not overflow. */
nvmtl_heap_status nvmtl_heap_init(nvmtl_heap *h, uint64_t base_va, uint64_t total_bytes,
                                  nvmtl_heap_type type);

/* Automatic allocation with first-fit alignment preservation.
 * `size` is rounded up to the 256B GPUVM granule for footprint/packing while
 * `requested_size` is preserved. `out` is zeroed on error. */
nvmtl_heap_status nvmtl_heap_alloc(nvmtl_heap *h, uint64_t size, uint32_t align,
                                   nvmtl_heap_hazard_mode hazard, uint64_t fence,
                                   nvmtl_heap_alloc_info *out);

/* Explicit placement allocation at `offset` relative to heap base.
 *
 * Overlap rules (all fail-closed):
 *   - Range must not overlap any pending deferred range (ERR_DEFERRED).
 *   - Overlap with live non-aliasable allocations is rejected (ERR_OVERLAP),
 *     except for direct untracked aliasing on a MTLHeapTypePlacement heap when
 *     both the new and every overlapped live allocation are UNTRACKED.
 *   - Overlap with live allocations marked aliasable via make_aliasable() is
 *     allowed for both hazard modes:
 *       * TRACKED requires the new allocation's fence to be strictly greater
 *         than every overlapped allocation's nonzero last_used_fence, else
 *         ERR_HAZARD (driver-enforced serialization ordering).
 *       * UNTRACKED bypasses fence ordering (application responsibility).
 *   - Overlapping ranges are marked `aliased = 1` with a shared alias_group. */
nvmtl_heap_status nvmtl_heap_alloc_placement(nvmtl_heap *h, uint64_t offset, uint64_t size,
                                             uint32_t align, nvmtl_heap_hazard_mode hazard,
                                             uint64_t fence, nvmtl_heap_alloc_info *out);

/* Mark a live allocation's memory as aliasable for future explicit placement
 * overlays (models MTLResource makeAliasable). Idempotent on an already
 * aliasable allocation. */
nvmtl_heap_status nvmtl_heap_make_aliasable(nvmtl_heap *h, uint32_t alloc_id);

/* Record GPU use of a live allocation at monotonic `fence` (fence must be > 0;
 * last_used_fence only ever increases). */
nvmtl_heap_status nvmtl_heap_use(nvmtl_heap *h, uint32_t alloc_id, uint64_t fence);

/* Free a live allocation. When `last_used_fence > completed_fence`, the range
 * is parked in the deferred retirement queue and is NOT returned to the
 * free-list until nvmtl_heap_complete_fence() reaches that fence. */
nvmtl_heap_status nvmtl_heap_free(nvmtl_heap *h, uint32_t alloc_id);

/* Advance completed_fence monotonically and retire every deferred entry whose
 * retire_fence <= completed_fence. Returned pieces (the entry range minus any
 * remaining live/deferred overlap) are coalesced into the free-list. */
nvmtl_heap_status nvmtl_heap_complete_fence(nvmtl_heap *h, uint64_t completed_fence);

/* Largest allocatable size satisfying `align` across current free extents
 * (models -[MTLHeap maxAvailableSizeWithAlignment:]). */
nvmtl_heap_status nvmtl_heap_max_available(const nvmtl_heap *h, uint32_t align,
                                           uint64_t *out_bytes);

/* Look up a live allocation by id; returns ERR_NOT_FOUND when absent, or
 * ERR_DEFERRED when the id is currently pending fence retirement. */
nvmtl_heap_status nvmtl_heap_lookup(const nvmtl_heap *h, uint32_t alloc_id,
                                    nvmtl_heap_alloc_info *out);

void nvmtl_heap_get_stats(const nvmtl_heap *h, nvmtl_heap_stats *out);

/* Verify internal invariants: free-list sorted/disjoint/in-bounds, live
 * allocations in-bounds/aligned/non-overlapping-unless-aliased, free disjoint
 * from live and deferred, and used + deferred + free == total. */
nvmtl_heap_status nvmtl_heap_validate(const nvmtl_heap *h);

nvmtl_heap_status nvmtl_heap_pool_init(nvmtl_heap_pool *pool, nvmtl_heap *heap);
nvmtl_heap_status nvmtl_heap_pool_acquire(nvmtl_heap_pool *pool, uint64_t size, uint32_t align,
                                          uint64_t fence, nvmtl_heap_alloc_info *out_info);
nvmtl_heap_status nvmtl_heap_pool_release(nvmtl_heap_pool *pool, uint32_t alloc_id,
                                          uint64_t retire_fence);
nvmtl_heap_status nvmtl_heap_pool_reclaim(nvmtl_heap_pool *pool, uint64_t completed_fence,
                                          uint32_t *out_reclaimed);
nvmtl_heap_status nvmtl_heap_pool_trim(nvmtl_heap_pool *pool, uint64_t max_cached_bytes);
void nvmtl_heap_pool_get_stats(const nvmtl_heap_pool *pool, nvmtl_heap_pool_stats *out);
nvmtl_heap_status nvmtl_heap_pool_validate(const nvmtl_heap_pool *pool);

nvmtl_heap_status nvmtl_heap_surfshare_init(nvmtl_heap_surfshare_table *table, uint32_t capacity);
nvmtl_heap_status nvmtl_heap_surfshare_bind(nvmtl_heap_surfshare_table *table, uint64_t surface_id,
                                            uint32_t plane, uint64_t generation, uint32_t alloc_id,
                                            uint64_t fence);
nvmtl_heap_status nvmtl_heap_surfshare_retire_generation(nvmtl_heap_surfshare_table *table,
                                                          uint64_t surface_id, uint32_t plane,
                                                          uint64_t generation, uint64_t retire_fence);
nvmtl_heap_status nvmtl_heap_surfshare_disconnect_cleanup(nvmtl_heap_surfshare_table *table,
                                                           uint64_t retire_fence);
nvmtl_heap_status nvmtl_heap_surfshare_reclaim(nvmtl_heap_surfshare_table *table,
                                               uint64_t completed_fence, uint32_t *out_reclaimed);
void nvmtl_heap_surfshare_get_stats(const nvmtl_heap_surfshare_table *table,
                                    nvmtl_heap_surfshare_stats *out);
nvmtl_heap_status nvmtl_heap_surfshare_validate(const nvmtl_heap_surfshare_table *table);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_HEAP_H */
