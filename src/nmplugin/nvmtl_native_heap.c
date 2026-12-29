/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_heap.c - Deterministic GPUVM sub-allocator modeling Metal
 * MTLHeap (MTLHeapTypeAutomatic + MTLHeapTypePlacement).
 *
 * Pure C11 implementation with fixed-capacity tables and no dynamic memory:
 *   - first-fit allocation with power-of-two alignments 256 B .. 64 KiB,
 *   - explicit placement with makeAliasable() overlay tracking and explicit
 *     Tracked / Untracked hazard modes,
 *   - sorted coalescing free-list,
 *   - EOP-fence deferred retirement queue so freed GPUVM ranges are never
 *     recycled before their last fence completes.
 */
#include "nvmtl_native_heap.h"

#include <string.h>

/* ---- Small helpers -------------------------------------------------------------------------------------------- */

static int is_valid_align(uint32_t align) {
    return align >= NVMTL_HEAP_MIN_ALIGN && align <= NVMTL_HEAP_MAX_ALIGN &&
           (align & (align - 1u)) == 0u;
}

static int is_valid_hazard(uint32_t hazard) {
    return hazard == (uint32_t)NVMTL_HEAP_HAZARD_TRACKED ||
           hazard == (uint32_t)NVMTL_HEAP_HAZARD_UNTRACKED;
}

static int align_up_u64(uint64_t value, uint64_t align, uint64_t *out) {
    if (value > UINT64_MAX - (align - 1u)) {
        return 0;
    }
    *out = (value + (align - 1u)) & ~(align - 1u);
    return 1;
}

static int footprint_of(uint64_t size, uint64_t *out) {
    if (size == 0u || size > UINT64_MAX - (NVMTL_HEAP_GRANULE_BYTES - 1u)) {
        return 0;
    }
    *out = (size + (NVMTL_HEAP_GRANULE_BYTES - 1u)) & ~((uint64_t)NVMTL_HEAP_GRANULE_BYTES - 1u);
    return 1;
}

static int ranges_overlap(uint64_t a_off, uint64_t a_size, uint64_t b_off, uint64_t b_size) {
    return a_size != 0u && b_size != 0u && a_off < b_off + b_size && b_off < a_off + a_size;
}

static int find_free_live_slot(const nvmtl_heap *h) {
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        if (!h->allocs[i].used) {
            return (int)i;
        }
    }
    return -1;
}

static int find_live_by_id(const nvmtl_heap *h, uint32_t id) {
    if (id == 0u) {
        return -1;
    }
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        if (h->allocs[i].used && h->allocs[i].alloc.id == id) {
            return (int)i;
        }
    }
    return -1;
}

static int find_deferred_by_id(const nvmtl_heap *h, uint32_t id) {
    if (id == 0u) {
        return -1;
    }
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_DEFERRED; i++) {
        if (h->deferred[i].used && h->deferred[i].alloc_id == id) {
            return (int)i;
        }
    }
    return -1;
}

/* ---- Sorted coalescing free-list ----------------------------------------------------------------------------- */

static uint64_t free_covered_in_range(const nvmtl_heap *h, uint64_t off, uint64_t size) {
    uint64_t end = off + size;
    uint64_t covered = 0u;
    for (uint32_t i = 0; i < h->free_count; i++) {
        uint64_t es = h->free_ranges[i].offset;
        uint64_t ee = es + h->free_ranges[i].size;
        if (ee <= off || es >= end) {
            continue;
        }
        uint64_t lo = es > off ? es : off;
        uint64_t hi = ee < end ? ee : end;
        covered += hi - lo;
    }
    return covered;
}

/* Subtract [off, off + size) from the free-list, splitting extents as needed.
 * Atomic on NVMTL_HEAP_ERR_CAPACITY. */
static nvmtl_heap_status free_list_remove_range(nvmtl_heap *h, uint64_t off, uint64_t size) {
    if (size == 0u) {
        return NVMTL_HEAP_OK;
    }
    uint64_t rend = off + size;
    nvmtl_heap_extent tmp[NVMTL_HEAP_MAX_FREE_RANGES + 1u];
    uint32_t n = 0u;
    for (uint32_t i = 0; i < h->free_count; i++) {
        nvmtl_heap_extent e = h->free_ranges[i];
        uint64_t es = e.offset;
        uint64_t ee = e.offset + e.size;
        if (ee <= off || es >= rend) {
            tmp[n++] = e;
            continue;
        }
        if (es < off) {
            tmp[n].offset = es;
            tmp[n].size = off - es;
            n++;
        }
        if (ee > rend) {
            tmp[n].offset = rend;
            tmp[n].size = ee - rend;
            n++;
        }
    }
    if (n > NVMTL_HEAP_MAX_FREE_RANGES) {
        return NVMTL_HEAP_ERR_CAPACITY;
    }
    memcpy(h->free_ranges, tmp, (size_t)n * sizeof(tmp[0]));
    h->free_count = n;
    return NVMTL_HEAP_OK;
}

/* Insert [off, off + size) into the sorted free-list, merging every overlapping
 * or adjacent extent. Atomic on NVMTL_HEAP_ERR_CAPACITY. */
static nvmtl_heap_status free_list_insert_coalesce(nvmtl_heap *h, uint64_t off, uint64_t size) {
    if (size == 0u) {
        return NVMTL_HEAP_OK;
    }
    uint64_t start = off;
    uint64_t end = off + size;
    nvmtl_heap_extent tmp[NVMTL_HEAP_MAX_FREE_RANGES + 1u];
    uint32_t n = 0u;
    uint64_t absorbed = 0u;
    int inserted = 0;
    for (uint32_t i = 0; i < h->free_count; i++) {
        nvmtl_heap_extent e = h->free_ranges[i];
        uint64_t ee = e.offset + e.size;
        if (ee < start) {
            tmp[n++] = e;
        } else if (e.offset > end) {
            if (!inserted) {
                tmp[n].offset = start;
                tmp[n].size = end - start;
                n++;
                inserted = 1;
            }
            tmp[n++] = e;
        } else {
            if (e.offset < start) {
                start = e.offset;
            }
            if (ee > end) {
                end = ee;
            }
            absorbed++;
        }
    }
    if (!inserted) {
        tmp[n].offset = start;
        tmp[n].size = end - start;
        n++;
    }
    if (n > NVMTL_HEAP_MAX_FREE_RANGES) {
        return NVMTL_HEAP_ERR_CAPACITY;
    }
    memcpy(h->free_ranges, tmp, (size_t)n * sizeof(tmp[0]));
    h->free_count = n;
    h->coalesce_count += absorbed;
    return NVMTL_HEAP_OK;
}

typedef struct {
    uint64_t start;
    uint64_t end;
} interval;

static void sort_intervals(interval *iv, size_t n) {
    for (size_t i = 1; i < n; i++) {
        interval key = iv[i];
        size_t j = i;
        while (j > 0 && iv[j - 1].start > key.start) {
            iv[j] = iv[j - 1];
            j--;
        }
        iv[j] = key;
    }
}

/* Return the footprint of R = [off, off + size) that is not covered by any
 * remaining live allocation or deferred entry, inserting the uncovered gaps
 * into the free-list. The caller has already cleared the entry being freed. */
static nvmtl_heap_status return_range_free_parts(nvmtl_heap *h, uint64_t off, uint64_t size) {
    if (size == 0u) {
        return NVMTL_HEAP_OK;
    }
    uint64_t end = off + size;
    interval occ[NVMTL_HEAP_MAX_ALLOCS + NVMTL_HEAP_MAX_DEFERRED];
    size_t occ_n = 0u;

    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        if (!h->allocs[i].used) {
            continue;
        }
        uint64_t as = h->allocs[i].alloc.offset;
        uint64_t ae = as + h->allocs[i].alloc.size;
        if (ae <= off || as >= end) {
            continue;
        }
        occ[occ_n].start = as > off ? as : off;
        occ[occ_n].end = ae < end ? ae : end;
        occ_n++;
    }
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_DEFERRED; i++) {
        if (!h->deferred[i].used) {
            continue;
        }
        uint64_t ds = h->deferred[i].offset;
        uint64_t de = ds + h->deferred[i].size;
        if (de <= off || ds >= end) {
            continue;
        }
        occ[occ_n].start = ds > off ? ds : off;
        occ[occ_n].end = de < end ? de : end;
        occ_n++;
    }

    if (occ_n == 0u) {
        return free_list_insert_coalesce(h, off, size);
    }

    sort_intervals(occ, occ_n);

    uint64_t cursor = off;
    for (size_t i = 0; i < occ_n; i++) {
        if (occ[i].start > cursor) {
            nvmtl_heap_status st = free_list_insert_coalesce(h, cursor, occ[i].start - cursor);
            if (st != NVMTL_HEAP_OK) {
                return st;
            }
        }
        if (occ[i].end > cursor) {
            cursor = occ[i].end;
        }
    }
    if (cursor < end) {
        nvmtl_heap_status st = free_list_insert_coalesce(h, cursor, end - cursor);
        if (st != NVMTL_HEAP_OK) {
            return st;
        }
    }
    return NVMTL_HEAP_OK;
}

/* ---- Union accounting ---------------------------------------------------------------------------------------- */

static uint64_t union_bytes(const nvmtl_heap *h, int include_deferred) {
    interval iv[NVMTL_HEAP_MAX_ALLOCS + NVMTL_HEAP_MAX_DEFERRED];
    size_t n = 0u;
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        if (!h->allocs[i].used) {
            continue;
        }
        iv[n].start = h->allocs[i].alloc.offset;
        iv[n].end = h->allocs[i].alloc.offset + h->allocs[i].alloc.size;
        n++;
    }
    if (include_deferred) {
        for (uint32_t i = 0; i < NVMTL_HEAP_MAX_DEFERRED; i++) {
            if (!h->deferred[i].used) {
                continue;
            }
            iv[n].start = h->deferred[i].offset;
            iv[n].end = h->deferred[i].offset + h->deferred[i].size;
            n++;
        }
    }
    if (n == 0u) {
        return 0u;
    }
    sort_intervals(iv, n);
    uint64_t total = 0u;
    uint64_t cur_s = iv[0].start;
    uint64_t cur_e = iv[0].end;
    for (size_t i = 1; i < n; i++) {
        if (iv[i].start > cur_e) {
            total += cur_e - cur_s;
            cur_s = iv[i].start;
            cur_e = iv[i].end;
        } else if (iv[i].end > cur_e) {
            cur_e = iv[i].end;
        }
    }
    total += cur_e - cur_s;
    return total;
}

static uint64_t free_list_sum(const nvmtl_heap *h) {
    uint64_t sum = 0u;
    for (uint32_t i = 0; i < h->free_count; i++) {
        sum += h->free_ranges[i].size;
    }
    return sum;
}

static void heap_recompute_accounting(nvmtl_heap *h) {
    uint64_t used = union_bytes(h, 0);
    uint64_t occupied = union_bytes(h, 1);
    uint64_t free_b = free_list_sum(h);
    h->used_bytes = used;
    h->deferred_bytes = occupied - used;
    h->free_bytes = free_b;
    if (occupied > h->peak_bytes) {
        h->peak_bytes = occupied;
    }
}

static uint64_t heap_live_count(const nvmtl_heap *h) {
    uint64_t n = 0u;
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        if (h->allocs[i].used) {
            n++;
        }
    }
    return n;
}

/* ---- Public API ---------------------------------------------------------------------------------------------- */

const char *nvmtl_heap_status_name(nvmtl_heap_status s) {
    switch (s) {
    case NVMTL_HEAP_OK:            return "OK";
    case NVMTL_HEAP_ERR_ARG:       return "ERR_ARG";
    case NVMTL_HEAP_ERR_ALIGN:     return "ERR_ALIGN";
    case NVMTL_HEAP_ERR_RANGE:     return "ERR_RANGE";
    case NVMTL_HEAP_ERR_OVERFLOW:  return "ERR_OVERFLOW";
    case NVMTL_HEAP_ERR_OOM:       return "ERR_OOM";
    case NVMTL_HEAP_ERR_NOT_FOUND: return "ERR_NOT_FOUND";
    case NVMTL_HEAP_ERR_OVERLAP:   return "ERR_OVERLAP";
    case NVMTL_HEAP_ERR_HAZARD:    return "ERR_HAZARD";
    case NVMTL_HEAP_ERR_DEFERRED:  return "ERR_DEFERRED";
    case NVMTL_HEAP_ERR_CAPACITY:  return "ERR_CAPACITY";
    case NVMTL_HEAP_ERR_INVARIANT: return "ERR_INVARIANT";
    default:                       return "UNKNOWN";
    }
}

nvmtl_heap_status nvmtl_heap_init(nvmtl_heap *h, uint64_t base_va, uint64_t total_bytes,
                                  nvmtl_heap_type type) {
    if (h == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    if (base_va == 0u || (base_va & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u) {
        return NVMTL_HEAP_ERR_ALIGN;
    }
    if (total_bytes == 0u || (total_bytes & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u) {
        return NVMTL_HEAP_ERR_ALIGN;
    }
    if (base_va > UINT64_MAX - total_bytes) {
        return NVMTL_HEAP_ERR_OVERFLOW;
    }
    if (type != NVMTL_HEAP_TYPE_AUTOMATIC && type != NVMTL_HEAP_TYPE_PLACEMENT) {
        return NVMTL_HEAP_ERR_ARG;
    }

    memset(h, 0, sizeof(*h));
    h->base_va = base_va;
    h->total_bytes = total_bytes;
    h->type = type;
    h->completed_fence = 0u;
    h->next_id = 1u;
    h->next_alias_group = 1u;
    h->free_ranges[0].offset = 0u;
    h->free_ranges[0].size = total_bytes;
    h->free_count = 1u;
    h->free_bytes = total_bytes;
    return NVMTL_HEAP_OK;
}

nvmtl_heap_status nvmtl_heap_alloc(nvmtl_heap *h, uint64_t size, uint32_t align,
                                   nvmtl_heap_hazard_mode hazard, uint64_t fence,
                                   nvmtl_heap_alloc_info *out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (h == NULL || out == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    if (!is_valid_align(align)) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_ALIGN;
    }
    if (!is_valid_hazard((uint32_t)hazard)) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_ARG;
    }
    if (size == 0u) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_RANGE;
    }
    uint64_t footprint = 0u;
    if (!footprint_of(size, &footprint)) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_OVERFLOW;
    }
    if (footprint > h->total_bytes) {
        h->oom_count++;
        return NVMTL_HEAP_ERR_OOM;
    }

    int slot_idx = find_free_live_slot(h);
    if (slot_idx < 0) {
        return NVMTL_HEAP_ERR_CAPACITY;
    }

    /* First-fit over the sorted free-list with alignment preservation. */
    int chosen = -1;
    uint64_t chosen_off = 0u;
    for (uint32_t i = 0; i < h->free_count; i++) {
        uint64_t es = h->free_ranges[i].offset;
        uint64_t ee = es + h->free_ranges[i].size;
        uint64_t aligned = 0u;
        if (!align_up_u64(es, (uint64_t)align, &aligned)) {
            continue;
        }
        if (aligned >= ee) {
            continue;
        }
        if (footprint <= ee - aligned) {
            chosen = (int)i;
            chosen_off = aligned;
            break;
        }
    }
    if (chosen < 0) {
        h->oom_count++;
        return NVMTL_HEAP_ERR_OOM;
    }
    (void)chosen;

    nvmtl_heap_status st = free_list_remove_range(h, chosen_off, footprint);
    if (st != NVMTL_HEAP_OK) {
        return st;
    }

    nvmtl_heap_slot *slot = &h->allocs[slot_idx];
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    slot->alloc.live = 1;
    slot->alloc.id = h->next_id++;
    if (h->next_id == 0u) {
        h->next_id = 1u;
    }
    slot->alloc.offset = chosen_off;
    slot->alloc.va = h->base_va + chosen_off;
    slot->alloc.requested_size = size;
    slot->alloc.size = footprint;
    slot->alloc.align = align;
    slot->alloc.hazard = (uint32_t)hazard;
    slot->alloc.last_used_fence = fence;
    slot->alloc.placement = 0;
    slot->alloc.aliased = 0;
    slot->alloc.aliasable = 0;
    slot->alloc.alias_group = 0u;

    h->alloc_count++;
    heap_recompute_accounting(h);
    *out = slot->alloc;
    return NVMTL_HEAP_OK;
}

nvmtl_heap_status nvmtl_heap_alloc_placement(nvmtl_heap *h, uint64_t offset, uint64_t size,
                                             uint32_t align, nvmtl_heap_hazard_mode hazard,
                                             uint64_t fence, nvmtl_heap_alloc_info *out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (h == NULL || out == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    if (!is_valid_align(align)) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_ALIGN;
    }
    if (!is_valid_hazard((uint32_t)hazard)) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_ARG;
    }
    if ((offset & ((uint64_t)align - 1u)) != 0u) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_ALIGN;
    }
    if (size == 0u) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_RANGE;
    }
    uint64_t footprint = 0u;
    if (!footprint_of(size, &footprint)) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_OVERFLOW;
    }
    if (offset > h->total_bytes || footprint > h->total_bytes - offset) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_RANGE;
    }
    uint64_t end = offset + footprint;

    int slot_idx = find_free_live_slot(h);
    if (slot_idx < 0) {
        return NVMTL_HEAP_ERR_CAPACITY;
    }

    /* Deferred ranges are quarantined until their retirement fence completes. */
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_DEFERRED; i++) {
        if (!h->deferred[i].used) {
            continue;
        }
        if (ranges_overlap(offset, footprint, h->deferred[i].offset, h->deferred[i].size)) {
            h->reject_count++;
            return NVMTL_HEAP_ERR_DEFERRED;
        }
    }

    /* Inspect live overlaps. */
    int any_overlap = 0;
    int all_aliasable = 1;
    int all_untracked = 1;
    int any_aliasable = 0;
    uint64_t max_fence = 0u;
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        if (!h->allocs[i].used) {
            continue;
        }
        const nvmtl_heap_alloc_info *a = &h->allocs[i].alloc;
        if (!ranges_overlap(offset, footprint, a->offset, a->size)) {
            continue;
        }
        any_overlap = 1;
        if (!a->aliasable) {
            all_aliasable = 0;
        } else {
            any_aliasable = 1;
        }
        if (a->hazard != (uint32_t)NVMTL_HEAP_HAZARD_UNTRACKED) {
            all_untracked = 0;
        }
        if (a->last_used_fence > max_fence) {
            max_fence = a->last_used_fence;
        }
    }

    int is_alias = 0;
    int alias_tracked = 0;
    if (any_overlap) {
        if (all_aliasable) {
            if (hazard == NVMTL_HEAP_HAZARD_TRACKED) {
                if (max_fence != 0u && fence <= max_fence) {
                    h->reject_count++;
                    return NVMTL_HEAP_ERR_HAZARD;
                }
                is_alias = 1;
                alias_tracked = 1;
            } else {
                is_alias = 1;
                alias_tracked = 0;
            }
        } else if (h->type == NVMTL_HEAP_TYPE_PLACEMENT &&
                   hazard == NVMTL_HEAP_HAZARD_UNTRACKED && all_untracked) {
            is_alias = 1;
            alias_tracked = 0;
        } else if (hazard == NVMTL_HEAP_HAZARD_TRACKED && any_aliasable) {
            h->reject_count++;
            return NVMTL_HEAP_ERR_HAZARD;
        } else {
            h->reject_count++;
            return NVMTL_HEAP_ERR_OVERLAP;
        }
    } else {
        /* Must be fully backed by free bytes; otherwise an internal invariant
         * is broken and we fail closed without mutating the heap. */
        if (free_covered_in_range(h, offset, footprint) != footprint) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
    }

    nvmtl_heap_status st = free_list_remove_range(h, offset, footprint);
    if (st != NVMTL_HEAP_OK) {
        return st;
    }

    uint32_t group = 0u;
    if (is_alias) {
        for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
            if (!h->allocs[i].used) {
                continue;
            }
            nvmtl_heap_alloc_info *a = &h->allocs[i].alloc;
            if (!ranges_overlap(offset, footprint, a->offset, a->size)) {
                continue;
            }
            if (a->alias_group != 0u) {
                group = a->alias_group;
                break;
            }
        }
        if (group == 0u) {
            group = h->next_alias_group++;
            if (h->next_alias_group == 0u) {
                h->next_alias_group = 1u;
            }
        }
        for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
            if (!h->allocs[i].used) {
                continue;
            }
            nvmtl_heap_alloc_info *a = &h->allocs[i].alloc;
            if (!ranges_overlap(offset, footprint, a->offset, a->size)) {
                continue;
            }
            if (a->alias_group != 0u && a->alias_group != group) {
                uint32_t old_group = a->alias_group;
                for (uint32_t j = 0; j < NVMTL_HEAP_MAX_ALLOCS; j++) {
                    if (h->allocs[j].used && h->allocs[j].alloc.alias_group == old_group) {
                        h->allocs[j].alloc.alias_group = group;
                    }
                }
                for (uint32_t j = 0; j < NVMTL_HEAP_MAX_DEFERRED; j++) {
                    if (h->deferred[j].used && h->deferred[j].alias_group == old_group) {
                        h->deferred[j].alias_group = group;
                    }
                }
            }
            a->aliased = 1;
            a->alias_group = group;
        }
        h->alias_count++;
        if (alias_tracked) {
            h->alias_tracked_count++;
        } else {
            h->alias_untracked_count++;
        }
    }

    nvmtl_heap_slot *slot = &h->allocs[slot_idx];
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    slot->alloc.live = 1;
    slot->alloc.id = h->next_id++;
    if (h->next_id == 0u) {
        h->next_id = 1u;
    }
    slot->alloc.offset = offset;
    slot->alloc.va = h->base_va + offset;
    slot->alloc.requested_size = size;
    slot->alloc.size = footprint;
    slot->alloc.align = align;
    slot->alloc.hazard = (uint32_t)hazard;
    slot->alloc.last_used_fence = fence;
    slot->alloc.placement = 1;
    slot->alloc.aliased = is_alias;
    slot->alloc.aliasable = 0;
    slot->alloc.alias_group = is_alias ? group : 0u;

    h->placement_count++;
    h->alloc_count++;
    (void)end;
    heap_recompute_accounting(h);
    *out = slot->alloc;
    return NVMTL_HEAP_OK;
}

nvmtl_heap_status nvmtl_heap_make_aliasable(nvmtl_heap *h, uint32_t alloc_id) {
    if (h == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    int idx = find_live_by_id(h, alloc_id);
    if (idx < 0) {
        return find_deferred_by_id(h, alloc_id) >= 0 ? NVMTL_HEAP_ERR_DEFERRED
                                                     : NVMTL_HEAP_ERR_NOT_FOUND;
    }
    nvmtl_heap_alloc_info *a = &h->allocs[idx].alloc;
    if (!a->aliasable) {
        a->aliasable = 1;
        h->make_aliasable_count++;
    }
    return NVMTL_HEAP_OK;
}

nvmtl_heap_status nvmtl_heap_use(nvmtl_heap *h, uint32_t alloc_id, uint64_t fence) {
    if (h == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    if (fence == 0u) {
        h->reject_count++;
        return NVMTL_HEAP_ERR_ARG;
    }
    int idx = find_live_by_id(h, alloc_id);
    if (idx < 0) {
        return find_deferred_by_id(h, alloc_id) >= 0 ? NVMTL_HEAP_ERR_DEFERRED
                                                     : NVMTL_HEAP_ERR_NOT_FOUND;
    }
    if (fence > h->allocs[idx].alloc.last_used_fence) {
        h->allocs[idx].alloc.last_used_fence = fence;
    }
    return NVMTL_HEAP_OK;
}

nvmtl_heap_status nvmtl_heap_free(nvmtl_heap *h, uint32_t alloc_id) {
    if (h == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    int idx = find_live_by_id(h, alloc_id);
    if (idx < 0) {
        return find_deferred_by_id(h, alloc_id) >= 0 ? NVMTL_HEAP_ERR_DEFERRED
                                                     : NVMTL_HEAP_ERR_NOT_FOUND;
    }
    nvmtl_heap_alloc_info rec = h->allocs[idx].alloc;
    if (rec.last_used_fence > h->completed_fence) {
        int dslot = -1;
        for (uint32_t i = 0; i < NVMTL_HEAP_MAX_DEFERRED; i++) {
            if (!h->deferred[i].used) {
                dslot = (int)i;
                break;
            }
        }
        if (dslot < 0) {
            return NVMTL_HEAP_ERR_CAPACITY;
        }
        nvmtl_heap_deferred_entry *d = &h->deferred[dslot];
        memset(d, 0, sizeof(*d));
        d->used = 1;
        d->alloc_id = rec.id;
        d->offset = rec.offset;
        d->size = rec.size;
        d->retire_fence = rec.last_used_fence;
        d->hazard = rec.hazard;
        d->placement = rec.placement;
        d->aliased = rec.aliased;
        d->alias_group = rec.alias_group;
        h->deferred_count++;
        memset(&h->allocs[idx], 0, sizeof(h->allocs[idx]));
        h->free_count_total++;
        heap_recompute_accounting(h);
        return NVMTL_HEAP_OK;
    }

    memset(&h->allocs[idx], 0, sizeof(h->allocs[idx]));
    nvmtl_heap_status st = return_range_free_parts(h, rec.offset, rec.size);
    if (st != NVMTL_HEAP_OK) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    h->free_count_total++;
    heap_recompute_accounting(h);
    return NVMTL_HEAP_OK;
}

nvmtl_heap_status nvmtl_heap_complete_fence(nvmtl_heap *h, uint64_t completed_fence) {
    if (h == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    if (completed_fence > h->completed_fence) {
        h->completed_fence = completed_fence;
    }
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_DEFERRED; i++) {
        if (!h->deferred[i].used) {
            continue;
        }
        if (h->deferred[i].retire_fence <= h->completed_fence) {
            uint64_t off = h->deferred[i].offset;
            uint64_t sz = h->deferred[i].size;
            memset(&h->deferred[i], 0, sizeof(h->deferred[i]));
            if (h->deferred_count > 0u) {
                h->deferred_count--;
            }
            nvmtl_heap_status st = return_range_free_parts(h, off, sz);
            if (st != NVMTL_HEAP_OK) {
                return NVMTL_HEAP_ERR_INVARIANT;
            }
            h->deferred_retire_count++;
        }
    }
    heap_recompute_accounting(h);
    return NVMTL_HEAP_OK;
}

nvmtl_heap_status nvmtl_heap_max_available(const nvmtl_heap *h, uint32_t align,
                                           uint64_t *out_bytes) {
    if (out_bytes != NULL) {
        *out_bytes = 0u;
    }
    if (h == NULL || out_bytes == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    if (!is_valid_align(align)) {
        return NVMTL_HEAP_ERR_ALIGN;
    }
    uint64_t best = 0u;
    for (uint32_t i = 0; i < h->free_count; i++) {
        uint64_t es = h->free_ranges[i].offset;
        uint64_t ee = es + h->free_ranges[i].size;
        uint64_t aligned = 0u;
        if (!align_up_u64(es, (uint64_t)align, &aligned)) {
            continue;
        }
        if (aligned >= ee) {
            continue;
        }
        uint64_t avail = ee - aligned;
        if (avail > best) {
            best = avail;
        }
    }
    *out_bytes = best;
    return NVMTL_HEAP_OK;
}

nvmtl_heap_status nvmtl_heap_lookup(const nvmtl_heap *h, uint32_t alloc_id,
                                    nvmtl_heap_alloc_info *out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (h == NULL || out == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    int idx = find_live_by_id(h, alloc_id);
    if (idx >= 0) {
        *out = h->allocs[idx].alloc;
        return NVMTL_HEAP_OK;
    }
    if (find_deferred_by_id(h, alloc_id) >= 0) {
        return NVMTL_HEAP_ERR_DEFERRED;
    }
    return NVMTL_HEAP_ERR_NOT_FOUND;
}

void nvmtl_heap_get_stats(const nvmtl_heap *h, nvmtl_heap_stats *out) {
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (h == NULL) {
        return;
    }
    out->total_bytes = h->total_bytes;
    out->used_bytes = h->used_bytes;
    out->deferred_bytes = h->deferred_bytes;
    out->free_bytes = h->free_bytes;
    out->peak_bytes = h->peak_bytes;
    out->alloc_count = h->alloc_count;
    out->live_alloc_count = heap_live_count(h);
    out->free_count = h->free_count_total;
    out->deferred_retire_count = h->deferred_retire_count;
    out->coalesce_count = h->coalesce_count;
    out->oom_count = h->oom_count;
    out->reject_count = h->reject_count;
    out->alias_count = h->alias_count;
    out->alias_tracked_count = h->alias_tracked_count;
    out->alias_untracked_count = h->alias_untracked_count;
    out->make_aliasable_count = h->make_aliasable_count;
    out->placement_count = h->placement_count;
    out->free_extent_count = h->free_count;
    uint64_t largest = 0u;
    for (uint32_t i = 0; i < h->free_count; i++) {
        if (h->free_ranges[i].size > largest) {
            largest = h->free_ranges[i].size;
        }
    }
    out->largest_free_bytes = largest;
    out->deferred_count = h->deferred_count;
    out->completed_fence = h->completed_fence;
}

nvmtl_heap_status nvmtl_heap_validate(const nvmtl_heap *h) {
    if (h == NULL) {
        return NVMTL_HEAP_ERR_ARG;
    }
    if (h->base_va == 0u || (h->base_va & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    if (h->total_bytes == 0u || (h->total_bytes & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    if (h->base_va > UINT64_MAX - h->total_bytes) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    if (h->type != NVMTL_HEAP_TYPE_AUTOMATIC && h->type != NVMTL_HEAP_TYPE_PLACEMENT) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    if (h->next_id == 0u || h->next_alias_group == 0u) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    if (h->free_count > NVMTL_HEAP_MAX_FREE_RANGES || h->deferred_count > NVMTL_HEAP_MAX_DEFERRED) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }

    /* Free list: sorted, disjoint, in-bounds, nonzero. */
    uint64_t prev_end = 0u;
    for (uint32_t i = 0; i < h->free_count; i++) {
        uint64_t es = h->free_ranges[i].offset;
        uint64_t sz = h->free_ranges[i].size;
        if (sz == 0u || (sz & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if ((es & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if (es > h->total_bytes || sz > h->total_bytes - es) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if (i > 0u && es < prev_end) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        prev_end = es + sz;
    }

    /* Live allocations. */
    uint64_t live_seen = 0u;
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_ALLOCS; i++) {
        if (!h->allocs[i].used) {
            continue;
        }
        const nvmtl_heap_alloc_info *a = &h->allocs[i].alloc;
        if (!a->live || a->id == 0u || a->requested_size == 0u) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if (a->size == 0u || (a->size & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u ||
            (a->offset & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if ((a->offset & ((uint64_t)a->align - 1u)) != 0u) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        uint64_t expect_fp = 0u;
        if (!is_valid_align(a->align) || !is_valid_hazard(a->hazard) ||
            !footprint_of(a->requested_size, &expect_fp) || expect_fp != a->size) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if (a->offset > h->total_bytes || a->size > h->total_bytes - a->offset) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if (a->va != h->base_va + a->offset) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        live_seen++;
        for (uint32_t j = i + 1u; j < NVMTL_HEAP_MAX_ALLOCS; j++) {
            if (!h->allocs[j].used) {
                continue;
            }
            const nvmtl_heap_alloc_info *b = &h->allocs[j].alloc;
            if (ranges_overlap(a->offset, a->size, b->offset, b->size)) {
                if (!a->aliased || !b->aliased || a->alias_group == 0u ||
                    a->alias_group != b->alias_group) {
                    return NVMTL_HEAP_ERR_INVARIANT;
                }
            }
        }
    }

    /* Deferred retirement queue. */
    uint32_t def_seen = 0u;
    for (uint32_t i = 0; i < NVMTL_HEAP_MAX_DEFERRED; i++) {
        if (!h->deferred[i].used) {
            continue;
        }
        def_seen++;
        const nvmtl_heap_deferred_entry *d = &h->deferred[i];
        if (d->alloc_id == 0u || d->size == 0u ||
            (d->size & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u ||
            (d->offset & (NVMTL_HEAP_GRANULE_BYTES - 1u)) != 0u) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if (d->offset > h->total_bytes || d->size > h->total_bytes - d->offset) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if (d->retire_fence <= h->completed_fence) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
        if (!is_valid_hazard(d->hazard)) {
            return NVMTL_HEAP_ERR_INVARIANT;
        }
    }
    if (def_seen != h->deferred_count) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }

    /* Free extents must be disjoint from every live allocation and deferred entry. */
    for (uint32_t i = 0; i < h->free_count; i++) {
        uint64_t fs = h->free_ranges[i].offset;
        uint64_t fz = h->free_ranges[i].size;
        for (uint32_t j = 0; j < NVMTL_HEAP_MAX_ALLOCS; j++) {
            if (h->allocs[j].used &&
                ranges_overlap(fs, fz, h->allocs[j].alloc.offset, h->allocs[j].alloc.size)) {
                return NVMTL_HEAP_ERR_INVARIANT;
            }
        }
        for (uint32_t j = 0; j < NVMTL_HEAP_MAX_DEFERRED; j++) {
            if (h->deferred[j].used &&
                ranges_overlap(fs, fz, h->deferred[j].offset, h->deferred[j].size)) {
                return NVMTL_HEAP_ERR_INVARIANT;
            }
        }
    }

    /* Cached accounting must match a fresh union computation. */
    uint64_t used = union_bytes(h, 0);
    uint64_t occupied = union_bytes(h, 1);
    uint64_t free_sum = free_list_sum(h);
    if (h->used_bytes != used || h->deferred_bytes != occupied - used ||
        h->free_bytes != free_sum) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    if (used > UINT64_MAX - (occupied - used)) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    if (used + (occupied - used) + free_sum != h->total_bytes) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    if (h->peak_bytes < occupied) {
        return NVMTL_HEAP_ERR_INVARIANT;
    }
    (void)live_seen;
    return NVMTL_HEAP_OK;
}

/* ---- P3-B fixed-capacity recycling pool and SurfaceShare table ------------------------------ */
nvmtl_heap_status nvmtl_heap_pool_init(nvmtl_heap_pool *p,nvmtl_heap *h){if(!p||!h)return NVMTL_HEAP_ERR_ARG;memset(p,0,sizeof(*p));p->heap=h;return nvmtl_heap_validate(h);}
static int pool_free(const nvmtl_heap_pool*p){for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS;i++)if(p->blocks[i].state==NVMTL_HEAP_POOL_BLOCK_FREE)return (int)i;return -1;}
nvmtl_heap_status nvmtl_heap_pool_acquire(nvmtl_heap_pool*p,uint64_t sz,uint32_t al,uint64_t f,nvmtl_heap_alloc_info*out){if(out)memset(out,0,sizeof(*out));if(!p||!p->heap||!out||!sz||!is_valid_align(al))return NVMTL_HEAP_ERR_ARG;uint64_t fp;if(!footprint_of(sz,&fp))return NVMTL_HEAP_ERR_OVERFLOW;p->acquire_count++;for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS;i++){nvmtl_heap_pool_block*b=&p->blocks[i];if(b->state!=NVMTL_HEAP_POOL_BLOCK_CACHED||b->size!=fp||b->align!=al)continue;nvmtl_heap_alloc_info x;nvmtl_heap_status st=nvmtl_heap_alloc_placement(p->heap,b->offset,sz,al,NVMTL_HEAP_HAZARD_TRACKED,f,&x);if(st==NVMTL_HEAP_OK){b->state=NVMTL_HEAP_POOL_BLOCK_ACTIVE;b->alloc_id=x.id;p->cached_bytes-=b->size;p->active_bytes+=b->size;p->cache_hits++;*out=x;return st;}p->cached_bytes-=b->size;memset(b,0,sizeof(*b));}int slot=pool_free(p);if(slot<0){for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS;i++)if(p->blocks[i].state==NVMTL_HEAP_POOL_BLOCK_CACHED){p->cached_bytes-=p->blocks[i].size;memset(&p->blocks[i],0,sizeof(p->blocks[i]));slot=(int)i;break;}}if(slot<0)return NVMTL_HEAP_ERR_CAPACITY;nvmtl_heap_alloc_info x;nvmtl_heap_status st=nvmtl_heap_alloc(p->heap,sz,al,NVMTL_HEAP_HAZARD_TRACKED,f,&x);if(st!=NVMTL_HEAP_OK)return st;for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS;i++){nvmtl_heap_pool_block*old=&p->blocks[i];if(old->state==NVMTL_HEAP_POOL_BLOCK_CACHED&&ranges_overlap(old->offset,old->size,x.offset,x.size)){p->cached_bytes-=old->size;memset(old,0,sizeof(*old));if(slot<0)slot=(int)i;}}if(slot<0)return NVMTL_HEAP_ERR_CAPACITY;nvmtl_heap_pool_block*b=&p->blocks[(uint32_t)slot];b->state=NVMTL_HEAP_POOL_BLOCK_ACTIVE;b->alloc_id=x.id;b->offset=x.offset;b->size=x.size;b->align=x.align;p->active_bytes+=x.size;p->cache_misses++;*out=x;return NVMTL_HEAP_OK;}
nvmtl_heap_status nvmtl_heap_pool_release(nvmtl_heap_pool*p,uint32_t id,uint64_t f){if(!p||!p->heap||!id)return NVMTL_HEAP_ERR_ARG;for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS;i++){nvmtl_heap_pool_block*b=&p->blocks[i];if(b->state!=NVMTL_HEAP_POOL_BLOCK_ACTIVE||b->alloc_id!=id)continue;nvmtl_heap_status st=nvmtl_heap_use(p->heap,id,f);if(st!=NVMTL_HEAP_OK)return st;st=nvmtl_heap_free(p->heap,id);if(st!=NVMTL_HEAP_OK)return st;b->state=NVMTL_HEAP_POOL_BLOCK_PENDING;b->alloc_id=0;b->retire_fence=f;p->active_bytes-=b->size;p->pending_bytes+=b->size;p->release_count++;return NVMTL_HEAP_OK;}return NVMTL_HEAP_ERR_NOT_FOUND;}
nvmtl_heap_status nvmtl_heap_pool_reclaim(nvmtl_heap_pool*p,uint64_t done,uint32_t*out){if(out)*out=0;if(!p||!p->heap)return NVMTL_HEAP_ERR_ARG;nvmtl_heap_status st=nvmtl_heap_complete_fence(p->heap,done);if(st!=NVMTL_HEAP_OK)return st;for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS;i++){nvmtl_heap_pool_block*b=&p->blocks[i];if(b->state==NVMTL_HEAP_POOL_BLOCK_PENDING&&b->retire_fence<=done){b->state=NVMTL_HEAP_POOL_BLOCK_CACHED;p->pending_bytes-=b->size;p->cached_bytes+=b->size;p->reclaim_count++;if(out)(*out)++;}}return nvmtl_heap_pool_validate(p);}
nvmtl_heap_status nvmtl_heap_pool_trim(nvmtl_heap_pool*p,uint64_t max){if(!p||!p->heap)return NVMTL_HEAP_ERR_ARG;for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS&&p->cached_bytes>max;i++)if(p->blocks[i].state==NVMTL_HEAP_POOL_BLOCK_CACHED){p->cached_bytes-=p->blocks[i].size;memset(&p->blocks[i],0,sizeof(p->blocks[i]));p->trim_count++;}return nvmtl_heap_pool_validate(p);}
void nvmtl_heap_pool_get_stats(const nvmtl_heap_pool*p,nvmtl_heap_pool_stats*out){if(!out)return;memset(out,0,sizeof(*out));if(!p)return;out->cached_bytes=p->cached_bytes;out->active_bytes=p->active_bytes;out->pending_bytes=p->pending_bytes;out->acquire_count=p->acquire_count;out->release_count=p->release_count;out->reclaim_count=p->reclaim_count;out->cache_hits=p->cache_hits;out->cache_misses=p->cache_misses;out->trim_count=p->trim_count;for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS;i++){if(p->blocks[i].state==NVMTL_HEAP_POOL_BLOCK_ACTIVE)out->active_count++;else if(p->blocks[i].state==NVMTL_HEAP_POOL_BLOCK_PENDING)out->pending_count++;else if(p->blocks[i].state==NVMTL_HEAP_POOL_BLOCK_CACHED)out->cached_count++;}}
nvmtl_heap_status nvmtl_heap_pool_validate(const nvmtl_heap_pool*p){if(!p||!p->heap||nvmtl_heap_validate(p->heap)!=NVMTL_HEAP_OK)return NVMTL_HEAP_ERR_INVARIANT;uint64_t a=0,d=0,c=0;for(uint32_t i=0;i<NVMTL_HEAP_POOL_MAX_BLOCKS;i++){const nvmtl_heap_pool_block*x=&p->blocks[i];if(x->state>NVMTL_HEAP_POOL_BLOCK_CACHED)return NVMTL_HEAP_ERR_INVARIANT;if(x->state==NVMTL_HEAP_POOL_BLOCK_ACTIVE){if(!x->alloc_id)return NVMTL_HEAP_ERR_INVARIANT;a+=x->size;}else if(x->state==NVMTL_HEAP_POOL_BLOCK_PENDING){if(x->alloc_id)return NVMTL_HEAP_ERR_INVARIANT;d+=x->size;}else if(x->state==NVMTL_HEAP_POOL_BLOCK_CACHED){if(x->alloc_id)return NVMTL_HEAP_ERR_INVARIANT;c+=x->size;}for(uint32_t j=i+1;j<NVMTL_HEAP_POOL_MAX_BLOCKS;j++){const nvmtl_heap_pool_block*y=&p->blocks[j];if(x->state&&y->state&&ranges_overlap(x->offset,x->size,y->offset,y->size))return NVMTL_HEAP_ERR_INVARIANT;}}return a==p->active_bytes&&d==p->pending_bytes&&c==p->cached_bytes?NVMTL_HEAP_OK:NVMTL_HEAP_ERR_INVARIANT;}
nvmtl_heap_status nvmtl_heap_surfshare_init(nvmtl_heap_surfshare_table*t,uint32_t cap){if(!t||cap==0||cap>NVMTL_HEAP_SURFSHARE_MAX_SLOTS)return NVMTL_HEAP_ERR_ARG;memset(t,0,sizeof(*t));t->capacity=cap;return NVMTL_HEAP_OK;}
nvmtl_heap_status nvmtl_heap_surfshare_bind(nvmtl_heap_surfshare_table*t,uint64_t sid,uint32_t plane,uint64_t gen,uint32_t aid,uint64_t fence){if(!t||sid==0||aid==0||gen==0||plane>63)return NVMTL_HEAP_ERR_ARG;int free_slot=-1;uint64_t latest=0;for(uint32_t i=0;i<t->capacity;i++){nvmtl_heap_surfshare_slot*s=&t->slots[i];if(!s->active&&!s->pending_retire&&free_slot<0)free_slot=(int)i;if(s->surface_id==sid&&s->plane==plane){if(s->active&&s->generation==gen){t->rejects++;return NVMTL_HEAP_ERR_OVERLAP;}if(s->generation>latest)latest=s->generation;}}if(gen<=latest||free_slot<0){t->rejects++;return free_slot<0?NVMTL_HEAP_ERR_CAPACITY:NVMTL_HEAP_ERR_HAZARD;}nvmtl_heap_surfshare_slot*s=&t->slots[(uint32_t)free_slot];memset(s,0,sizeof(*s));s->surface_id=sid;s->plane=plane;s->generation=gen;s->alloc_id=aid;s->last_used_fence=fence;s->active=1;t->binds++;return NVMTL_HEAP_OK;}
nvmtl_heap_status nvmtl_heap_surfshare_retire_generation(nvmtl_heap_surfshare_table*t,uint64_t sid,uint32_t plane,uint64_t gen,uint64_t fence){if(!t||sid==0||gen==0)return NVMTL_HEAP_ERR_ARG;for(uint32_t i=0;i<t->capacity;i++){nvmtl_heap_surfshare_slot*s=&t->slots[i];if(s->active&&s->surface_id==sid&&s->plane==plane&&s->generation==gen){s->active=0;s->pending_retire=1;const uint64_t rf=s->last_used_fence>fence?s->last_used_fence:fence;s->retire_fence=rf;t->retires++;return NVMTL_HEAP_OK;}}return NVMTL_HEAP_ERR_NOT_FOUND;}
nvmtl_heap_status nvmtl_heap_surfshare_disconnect_cleanup(nvmtl_heap_surfshare_table*t,uint64_t fence){if(!t)return NVMTL_HEAP_ERR_ARG;for(uint32_t i=0;i<t->capacity;i++){nvmtl_heap_surfshare_slot*s=&t->slots[i];if(s->active){s->active=0;s->pending_retire=1;const uint64_t rf=s->last_used_fence>fence?s->last_used_fence:fence;s->retire_fence=rf;t->retires++;}}return NVMTL_HEAP_OK;}
nvmtl_heap_status nvmtl_heap_surfshare_reclaim(nvmtl_heap_surfshare_table*t,uint64_t done,uint32_t*out){if(out)*out=0;if(!t)return NVMTL_HEAP_ERR_ARG;for(uint32_t i=0;i<t->capacity;i++){nvmtl_heap_surfshare_slot*s=&t->slots[i];if(s->pending_retire&&s->retire_fence<=done){memset(s,0,sizeof(*s));t->reclaimed++;if(out)(*out)++;}}return NVMTL_HEAP_OK;}
void nvmtl_heap_surfshare_get_stats(const nvmtl_heap_surfshare_table*t,nvmtl_heap_surfshare_stats*out){if(!out)return;memset(out,0,sizeof(*out));if(!t)return;out->capacity=t->capacity;out->binds=t->binds;out->retires=t->retires;out->reclaimed=t->reclaimed;out->rejects=t->rejects;for(uint32_t i=0;i<t->capacity;i++){if(t->slots[i].active)out->active_slots++;if(t->slots[i].pending_retire)out->pending_slots++;}}
nvmtl_heap_status nvmtl_heap_surfshare_validate(const nvmtl_heap_surfshare_table*t){if(!t||t->capacity==0||t->capacity>NVMTL_HEAP_SURFSHARE_MAX_SLOTS)return NVMTL_HEAP_ERR_ARG;for(uint32_t i=0;i<t->capacity;i++){const nvmtl_heap_surfshare_slot*a=&t->slots[i];if((a->active||a->pending_retire)&&(a->surface_id==0||a->generation==0||a->alloc_id==0))return NVMTL_HEAP_ERR_INVARIANT;for(uint32_t j=i+1;j<t->capacity;j++){const nvmtl_heap_surfshare_slot*b=&t->slots[j];if(a->active&&b->active&&a->surface_id==b->surface_id&&a->plane==b->plane&&a->generation==b->generation)return NVMTL_HEAP_ERR_INVARIANT;}}return NVMTL_HEAP_OK;}
