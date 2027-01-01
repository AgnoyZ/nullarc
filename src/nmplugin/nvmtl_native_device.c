/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_device.c - Pure C11 standalone native device layer: generation-tagged BO table,
 * 48-bit GPUVM VA validation and overlap detection, overflow-safe wired/VRAM/ReBAR budgets,
 * IOSurface import pinning, fail-closed device-lost quarantine, mirrored PhxBringup ('N48N')
 * transport descriptor helpers, and a deterministic in-memory mock transport.
 *
 * No Vulkan, no RADV, no Mesa runtime, no IOKit calls. Caller-serialized.
 */
#include "nvmtl_native_device.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal types -------------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t active;
    uint32_t generation;
    uint64_t gpu_va;
    uint64_t size;          /* aligned reserved size */
    uint64_t alignment;     /* effective power-of-two alignment */
    uint64_t budget_bytes;  /* == size, charged to wired or VRAM budget */
    uint32_t flags;
    uint32_t refcount;
    uint32_t pin_count;
    uint32_t transport_handle;
    uint32_t surface_id;
    uint32_t next_free;     /* 1-based index of next free slot while inactive */
    void    *cpu_ptr;
    int      counts_vram;
} nvmtl_dev_slot;

struct nvmtl_native_device {
    nvmtl_native_transport_ops ops;
    nvmtl_native_device_caps caps;
    nvmtl_native_device_stats stats;

    nvmtl_dev_slot *slots;
    pthread_mutex_t bo_lock;
    uint32_t max_bos;
    uint32_t free_head;     /* 1-based slot index, 0 = empty */
    uint32_t active_count;
    uint32_t total_pins;

    uint64_t wired_budget;
    uint64_t vram_budget;
    uint64_t max_bo_bytes;
    uint32_t max_ib_dwords;

    uint64_t page_size;
    uint64_t ring_align;
    uint64_t tiled_align;

    _Atomic int quarantined;
};

static void unlock_bo_table(pthread_mutex_t **lock)
{
    pthread_mutex_unlock(*lock);
}

#define LOCK_BO_TABLE(dev) \
    pthread_mutex_t *bo_lock __attribute__((cleanup(unlock_bo_table))) = &(dev)->bo_lock; \
    pthread_mutex_lock(bo_lock)

/* ---- Small helpers --------------------------------------------------------------------------------------------- */

static int u64_is_pow2(uint64_t x) { return x != 0ull && (x & (x - 1ull)) == 0ull; }

static nvmtl_native_status normalize_transport_rc(int rc)
{
    if (rc > 0) return NVMTL_NATIVE_ERR_TRANSPORT;
    if (rc == 0) return NVMTL_NATIVE_OK;
    switch (rc) {
    case NVMTL_NATIVE_ERR_INVALID:
    case NVMTL_NATIVE_ERR_NOMEM:
    case NVMTL_NATIVE_ERR_BUSY:
    case NVMTL_NATIVE_ERR_VA_OVERLAP:
    case NVMTL_NATIVE_ERR_TIMEOUT:
    case NVMTL_NATIVE_ERR_STALE:
    case NVMTL_NATIVE_ERR_OVERFLOW:
    case NVMTL_NATIVE_ERR_DEVICE_LOST:
    case NVMTL_NATIVE_ERR_TRANSPORT:
    case NVMTL_NATIVE_ERR_UNSUPPORTED:
        return (nvmtl_native_status)rc;
    default:
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
}

static int ops_all_present(const nvmtl_native_transport_ops *ops)
{
    return ops && ops->bo_alloc && ops->bo_free && ops->bo_import_iosurface &&
           ops->submit_ib && ops->query_fence && ops->wait_fence &&
           ops->query_device_caps && ops->reset_or_quarantine;
}

static uint64_t make_handle(uint32_t slot_idx, uint32_t generation)
{
    return ((uint64_t)generation << 32) | (uint64_t)(slot_idx + 1u);
}

/* Returns slot pointer only when the handle is well-formed and matches a live slot generation. */
static nvmtl_dev_slot *dev_lookup_slot(nvmtl_native_device *dev, uint64_t handle)
{
    if (!dev || !dev->slots || handle == 0ull) return NULL;
    uint32_t idx1 = (uint32_t)(handle & 0xFFFFFFFFull);
    if (idx1 == 0u || idx1 > dev->max_bos) return NULL;
    uint32_t generation = (uint32_t)(handle >> 32);
    if (generation == 0u) return NULL;
    nvmtl_dev_slot *slot = &dev->slots[idx1 - 1u];
    if (!slot->active || slot->generation != generation) return NULL;
    return slot;
}

static uint32_t dev_slot_index(const nvmtl_native_device *dev, const nvmtl_dev_slot *slot)
{
    return (uint32_t)(slot - dev->slots);
}

static void dev_fill_info(const nvmtl_native_device *dev, const nvmtl_dev_slot *slot,
                          uint64_t handle, nvmtl_native_bo_info *out_info)
{
    if (!out_info) return;
    memset(out_info, 0, sizeof(*out_info));
    out_info->handle = handle;
    out_info->gpu_va = slot->gpu_va;
    out_info->size = slot->size;
    out_info->alignment = slot->alignment;
    out_info->flags = slot->flags;
    out_info->refcount = slot->refcount;
    out_info->pin_count = slot->pin_count;
    out_info->generation = slot->generation;
    out_info->transport_handle = slot->transport_handle;
    out_info->surface_id = slot->surface_id;
    out_info->cpu_ptr = slot->cpu_ptr;
    (void)dev;
}

/* ---- 48-bit GPUVM VA helpers ----------------------------------------------------------------------------------- */

int nvmtl_native_va_is_canonical_48(uint64_t va)
{
    if (va == 0ull) return 0;
    uint64_t upper = va >> 47;
    return upper == 0ull || upper == 0x1FFFFull;
}

/* Raw canonical range check for any power-of-two alignment >= 1 (used for IB/fence VA checks too). */
static int va_raw_range_ok(uint64_t va, uint64_t size, uint64_t align)
{
    if (va == 0ull || size == 0ull) return 0;
    if (!u64_is_pow2(align)) return 0;
    if ((va & (align - 1ull)) != 0ull) return 0;
    if (!nvmtl_native_va_is_canonical_48(va)) return 0;
    if (size > UINT64_MAX - va) return 0;
    uint64_t end = va + size;
    if ((va >> 47) == 0ull) {
        /* Low canonical half [0, 2^47): the range must not cross into the non-canonical hole. */
        if (end > NVMTL_NATIVE_VA_LOW_LIMIT) return 0;
    }
    return 1;
}

nvmtl_native_status nvmtl_native_va_validate_range(uint64_t va, uint64_t size, uint64_t align)
{
    if (va == 0ull || size == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (align < NVMTL_NATIVE_PAGE_SIZE || align > (1ull << 32) || !u64_is_pow2(align))
        return NVMTL_NATIVE_ERR_INVALID;
    if ((va & (align - 1ull)) != 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (!nvmtl_native_va_is_canonical_48(va)) return NVMTL_NATIVE_ERR_INVALID;
    if (size > UINT64_MAX - va) return NVMTL_NATIVE_ERR_OVERFLOW;
    uint64_t end = va + size;
    if ((va >> 47) == 0ull) {
        if (end > NVMTL_NATIVE_VA_LOW_LIMIT) return NVMTL_NATIVE_ERR_OVERFLOW;
    }
    return NVMTL_NATIVE_OK;
}

/* Returns 1 when [va, va+size) overlaps any live slot's reserved range. */
static int dev_va_overlaps(const nvmtl_native_device *dev, uint64_t va, uint64_t size)
{
    uint64_t end = va + size;
    for (uint32_t i = 0; i < dev->max_bos; i++) {
        const nvmtl_dev_slot *s = &dev->slots[i];
        if (!s->active) continue;
        uint64_t s_end = s->gpu_va + s->size;
        if (va < s_end && s->gpu_va < end) return 1;
    }
    return 0;
}

/* ---- BO table / budget helpers --------------------------------------------------------------------------------- */

static void dev_budget_sub(nvmtl_native_device *dev, int counts_vram, uint64_t bytes)
{
    if (counts_vram) {
        if (dev->stats.vram_bytes_current >= bytes) dev->stats.vram_bytes_current -= bytes;
        else dev->stats.vram_bytes_current = 0;
    } else {
        if (dev->stats.wired_bytes_current >= bytes) dev->stats.wired_bytes_current -= bytes;
        else dev->stats.wired_bytes_current = 0;
    }
}

static void dev_budget_add(nvmtl_native_device *dev, int counts_vram, uint64_t bytes)
{
    if (counts_vram) {
        dev->stats.vram_bytes_current += bytes;
        if (dev->stats.vram_bytes_current > dev->stats.vram_bytes_peak)
            dev->stats.vram_bytes_peak = dev->stats.vram_bytes_current;
    } else {
        dev->stats.wired_bytes_current += bytes;
        if (dev->stats.wired_bytes_current > dev->stats.wired_bytes_peak)
            dev->stats.wired_bytes_peak = dev->stats.wired_bytes_current;
    }
}

static int dev_budget_fits(const nvmtl_native_device *dev, int counts_vram, uint64_t bytes)
{
    uint64_t lim = counts_vram ? dev->vram_budget : dev->wired_budget;
    uint64_t cur = counts_vram ? dev->stats.vram_bytes_current : dev->stats.wired_bytes_current;
    if (bytes > lim) return 0;
    if (cur > lim - bytes) return 0;
    return 1;
}

/* Rollback helper: frees a transport BO that was just created/rejected before becoming visible. */
static void dev_transport_rollback_free(nvmtl_native_device *dev, uint32_t transport_handle)
{
    if (!dev || !dev->ops.bo_free || transport_handle == 0u) return;
    (void)dev->ops.bo_free(dev->ops.ctx, transport_handle);
}

/* Physically releases an active slot (pin_count must be 0) and updates telemetry. */
static void dev_release_slot(nvmtl_native_device *dev, uint32_t slot_idx)
{
    nvmtl_dev_slot *slot = &dev->slots[slot_idx];
    uint32_t th = slot->transport_handle;
    uint64_t bytes = slot->budget_bytes;
    int counts_vram = slot->counts_vram;
    uint32_t next_gen = slot->generation + 1u;
    if (next_gen == 0u) next_gen = 1u;

    int rc = dev->ops.bo_free(dev->ops.ctx, th);
    if (rc == 0) dev->stats.bo_free_ok++;
    else dev->stats.bo_free_fail++;

    dev_budget_sub(dev, counts_vram, bytes);
    if (dev->active_count > 0u) dev->active_count--;
    dev->stats.active_bos = dev->active_count;

    memset(slot, 0, sizeof(*slot));
    slot->active = 0u;
    slot->generation = next_gen;
    slot->next_free = dev->free_head;
    dev->free_head = slot_idx + 1u;
}

typedef struct {
    uint64_t aligned_size;
    uint64_t eff_align;
} nvmtl_bo_geom;

/* why: 0 ok, 1 invalid size, 2 alignment, 3 overflow */
static int dev_compute_geometry(const nvmtl_native_device *dev, uint64_t size, uint64_t align,
                                uint32_t flags, nvmtl_bo_geom *out)
{
    if (size == 0ull) return 1;

    uint64_t eff = align;
    if (flags & NVMTL_NATIVE_BO_TILED) {
        if (eff == 0ull) eff = dev->tiled_align;
        else if (eff < dev->tiled_align) return 2;
    } else if (eff == 0ull) {
        eff = dev->page_size;
    }

    if (eff < dev->page_size || eff > (1ull << 32) || !u64_is_pow2(eff)) return 2;
    if (size > dev->max_bo_bytes) return 3;
    if (size > UINT64_MAX - (eff - 1ull)) return 3;
    uint64_t aligned = (size + eff - 1ull) & ~(eff - 1ull);
    if (aligned == 0ull || aligned > dev->max_bo_bytes) return 3;

    out->aligned_size = aligned;
    out->eff_align = eff;
    return 0;
}

static void dev_stats_sync(nvmtl_native_device *dev)
{
    dev->stats.active_bos = dev->active_count;
    dev->stats.total_pins = dev->total_pins;
    dev->stats.quarantined = dev->quarantined ? 1u : 0u;
}

/* ---- Status names ---------------------------------------------------------------------------------------------- */

const char *nvmtl_native_status_name(nvmtl_native_status status)
{
    switch (status) {
    case NVMTL_NATIVE_OK:              return "OK";
    case NVMTL_NATIVE_ERR_INVALID:     return "INVALID";
    case NVMTL_NATIVE_ERR_NOMEM:       return "NOMEM";
    case NVMTL_NATIVE_ERR_BUSY:        return "BUSY";
    case NVMTL_NATIVE_ERR_VA_OVERLAP:  return "VA_OVERLAP";
    case NVMTL_NATIVE_ERR_TIMEOUT:     return "TIMEOUT";
    case NVMTL_NATIVE_ERR_STALE:       return "STALE";
    case NVMTL_NATIVE_ERR_OVERFLOW:    return "OVERFLOW";
    case NVMTL_NATIVE_ERR_DEVICE_LOST: return "DEVICE_LOST";
    case NVMTL_NATIVE_ERR_TRANSPORT:   return "TRANSPORT";
    case NVMTL_NATIVE_ERR_UNSUPPORTED: return "UNSUPPORTED";
    default:                           return "UNKNOWN";
    }
}

/* ---- Device lifecycle ------------------------------------------------------------------------------------------ */

void nvmtl_native_device_config_init(nvmtl_native_device_config *cfg,
                                     nvmtl_native_transport_ops transport)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->transport = transport;
}

nvmtl_native_status nvmtl_native_device_create(const nvmtl_native_device_config *cfg,
                                               nvmtl_native_device **out_dev)
{
    if (out_dev) *out_dev = NULL;
    if (!cfg || !out_dev) return NVMTL_NATIVE_ERR_INVALID;
    if (cfg->flags != 0u) return NVMTL_NATIVE_ERR_INVALID;
    if (!ops_all_present(&cfg->transport)) return NVMTL_NATIVE_ERR_INVALID;

    nvmtl_native_device_caps caps;
    memset(&caps, 0, sizeof(caps));
    int qrc = cfg->transport.query_device_caps(cfg->transport.ctx, &caps);
    if (qrc != 0) return normalize_transport_rc(qrc);

    /* GFX1103 / Phoenix 780M identity. Build 36 host contract. */
    if (caps.gfx_ip_major != NVMTL_NATIVE_GFX_IP_MAJOR ||
        caps.gfx_ip_minor != NVMTL_NATIVE_GFX_IP_MINOR ||
        caps.gfx_ip_rev != NVMTL_NATIVE_GFX_IP_REV) {
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    }
    if (caps.cu_count == 0u || caps.cu_count > 256u) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (caps.supports_wave32 != 1u) {
        return caps.supports_wave32 == 0u ? NVMTL_NATIVE_ERR_UNSUPPORTED : NVMTL_NATIVE_ERR_INVALID;
    }
    if (caps.supports_wave64 > 1u) return NVMTL_NATIVE_ERR_INVALID;
    if (caps.max_waves_per_cu == 0u || caps.max_waves_per_cu > 1024u) return NVMTL_NATIVE_ERR_INVALID;

    uint64_t page = caps.page_size_bytes ? (uint64_t)caps.page_size_bytes : NVMTL_NATIVE_PAGE_SIZE;
    if (!u64_is_pow2(page) || page < NVMTL_NATIVE_PAGE_SIZE || page > (1ull << 20))
        return NVMTL_NATIVE_ERR_INVALID;
    uint64_t ring_align = caps.ring_alignment_bytes ? (uint64_t)caps.ring_alignment_bytes : NVMTL_NATIVE_IB_ALIGN;
    if (!u64_is_pow2(ring_align) || ring_align < NVMTL_NATIVE_IB_ALIGN || ring_align > (1ull << 20))
        return NVMTL_NATIVE_ERR_INVALID;
    uint64_t tiled_align = caps.tiled_alignment_bytes ? (uint64_t)caps.tiled_alignment_bytes
                                                      : NVMTL_NATIVE_TILED_ALIGN;
    if (!u64_is_pow2(tiled_align) || tiled_align < page || tiled_align > (1ull << 26))
        return NVMTL_NATIVE_ERR_INVALID;

    if (caps.max_ib_dwords < 16u || caps.max_ib_dwords > NVMTL_NATIVE_MAX_IB_DWORDS_CAP)
        return NVMTL_NATIVE_ERR_INVALID;
    if (caps.max_ibs_per_submit == 0u || caps.max_ibs_per_submit > 1024u) return NVMTL_NATIVE_ERR_INVALID;
    if (caps.max_ring_dwords == 0u) return NVMTL_NATIVE_ERR_INVALID;
    if (caps.max_doorbell_slots == 0u) return NVMTL_NATIVE_ERR_INVALID;
    if (caps.max_fence_slots == 0u) return NVMTL_NATIVE_ERR_INVALID;
    if (caps.max_bos == 0u || caps.max_bos > NVMTL_NATIVE_MAX_BOS_LIMIT) return NVMTL_NATIVE_ERR_INVALID;

    /* VA windows (optional in caps: both zero means unspecified; partial/garbage rejected). */
    if ((caps.va_low_first == 0ull) != (caps.va_low_last == 0ull)) return NVMTL_NATIVE_ERR_INVALID;
    if (caps.va_low_first != 0ull) {
        if (caps.va_low_first > caps.va_low_last ||
            caps.va_low_last >= NVMTL_NATIVE_VA_LOW_LIMIT ||
            !nvmtl_native_va_is_canonical_48(caps.va_low_first) ||
            !nvmtl_native_va_is_canonical_48(caps.va_low_last)) {
            return NVMTL_NATIVE_ERR_INVALID;
        }
    }
    if ((caps.va_high_first == 0ull) != (caps.va_high_last == 0ull)) return NVMTL_NATIVE_ERR_INVALID;
    if (caps.va_high_first != 0ull) {
        if (caps.va_high_first < NVMTL_NATIVE_VA_HIGH_BASE ||
            caps.va_high_first > caps.va_high_last ||
            !nvmtl_native_va_is_canonical_48(caps.va_high_first) ||
            !nvmtl_native_va_is_canonical_48(caps.va_high_last)) {
            return NVMTL_NATIVE_ERR_INVALID;
        }
    }

    /* Budgets. */
    if (caps.vram_bytes != 0ull && caps.vram_visible_bytes != 0ull &&
        caps.vram_visible_bytes > caps.vram_bytes) {
        return NVMTL_NATIVE_ERR_INVALID;
    }
    uint64_t cap_vram = 0ull;
    if (caps.vram_bytes != 0ull && caps.vram_visible_bytes != 0ull)
        cap_vram = caps.vram_bytes < caps.vram_visible_bytes ? caps.vram_bytes : caps.vram_visible_bytes;
    else if (caps.vram_bytes != 0ull)
        cap_vram = caps.vram_bytes;
    else
        cap_vram = caps.vram_visible_bytes;

    uint64_t cap_wired = 0ull;
    if (caps.gtt_bytes != 0ull && caps.wired_budget_bytes != 0ull)
        cap_wired = caps.gtt_bytes < caps.wired_budget_bytes ? caps.gtt_bytes : caps.wired_budget_bytes;
    else if (caps.gtt_bytes != 0ull)
        cap_wired = caps.gtt_bytes;
    else
        cap_wired = caps.wired_budget_bytes;

    uint64_t eff_wired = cfg->wired_budget_bytes;
    if (eff_wired == 0ull || (cap_wired != 0ull && eff_wired > cap_wired)) eff_wired = cap_wired;
    uint64_t eff_vram = cfg->vram_budget_bytes;
    if (eff_vram == 0ull || (cap_vram != 0ull && eff_vram > cap_vram)) eff_vram = cap_vram;
    if (eff_wired == 0ull && eff_vram == 0ull) return NVMTL_NATIVE_ERR_INVALID;

    /* Per-BO cap (sanity capped at 64 GiB). */
    uint64_t cap_bo = caps.max_bo_bytes ? caps.max_bo_bytes : NVMTL_NATIVE_MAX_BO_BYTES;
    if (cap_bo > NVMTL_NATIVE_MAX_BO_BYTES) return NVMTL_NATIVE_ERR_INVALID;
    uint64_t eff_max_bo = cfg->max_bo_bytes ? cfg->max_bo_bytes : cap_bo;
    if (eff_max_bo > cap_bo) eff_max_bo = cap_bo;
    if (eff_max_bo < page) return NVMTL_NATIVE_ERR_INVALID;

    /* Effective IB dword limit and BO table size. */
    uint32_t eff_max_ib = cfg->max_ib_dwords ? cfg->max_ib_dwords : caps.max_ib_dwords;
    if (eff_max_ib < 16u || eff_max_ib > caps.max_ib_dwords) return NVMTL_NATIVE_ERR_INVALID;
    uint32_t eff_max_bos = cfg->max_bos ? cfg->max_bos : caps.max_bos;
    if (eff_max_bos == 0u || eff_max_bos > caps.max_bos ||
        eff_max_bos > NVMTL_NATIVE_MAX_BOS_LIMIT) {
        return NVMTL_NATIVE_ERR_INVALID;
    }

    nvmtl_native_device *dev = (nvmtl_native_device *)calloc(1, sizeof(*dev));
    if (!dev) return NVMTL_NATIVE_ERR_NOMEM;
    nvmtl_dev_slot *slots = (nvmtl_dev_slot *)calloc(eff_max_bos, sizeof(*slots));
    if (!slots) {
        free(dev);
        return NVMTL_NATIVE_ERR_NOMEM;
    }
    if (pthread_mutex_init(&dev->bo_lock, NULL) != 0) {
        free(slots);
        free(dev);
        return NVMTL_NATIVE_ERR_NOMEM;
    }

    dev->ops = cfg->transport;
    dev->slots = slots;
    dev->max_bos = eff_max_bos;
    dev->wired_budget = eff_wired;
    dev->vram_budget = eff_vram;
    dev->max_bo_bytes = eff_max_bo;
    dev->max_ib_dwords = eff_max_ib;
    dev->page_size = page;
    dev->ring_align = ring_align;
    dev->tiled_align = tiled_align;

    /* Normalized effective capabilities. */
    caps.page_size_bytes = (uint32_t)page;
    caps.ring_alignment_bytes = (uint32_t)ring_align;
    caps.tiled_alignment_bytes = (uint32_t)tiled_align;
    caps.max_bos = eff_max_bos;
    caps.max_ib_dwords = eff_max_ib;
    caps.max_bo_bytes = eff_max_bo;
    caps.wired_budget_bytes = eff_wired;
    dev->caps = caps;

    /* Indexed slot table initialized as a 1-based free-list; first generation is 1. */
    for (uint32_t i = 0; i < eff_max_bos; i++) {
        slots[i].active = 0u;
        slots[i].generation = 1u;
        slots[i].next_free = (i + 1u < eff_max_bos) ? (i + 2u) : 0u;
    }
    dev->free_head = 1u;
    dev->active_count = 0u;
    dev->total_pins = 0u;
    atomic_init(&dev->quarantined, 0);
    dev_stats_sync(dev);

    *out_dev = dev;
    return NVMTL_NATIVE_OK;
}

void nvmtl_native_device_destroy(nvmtl_native_device *dev)
{
    if (!dev) return;
    if (dev->slots) {
        for (uint32_t i = 0; i < dev->max_bos; i++) {
            nvmtl_dev_slot *slot = &dev->slots[i];
            if (slot->active && slot->transport_handle != 0u && dev->ops.bo_free) {
                (void)dev->ops.bo_free(dev->ops.ctx, slot->transport_handle);
            }
            slot->active = 0u;
        }
    }
    free(dev->slots);
    pthread_mutex_destroy(&dev->bo_lock);
    free(dev);
}

nvmtl_native_status nvmtl_native_device_query_caps(const nvmtl_native_device *dev,
                                                   nvmtl_native_device_caps *out_caps)
{
    if (!dev || !out_caps) return NVMTL_NATIVE_ERR_INVALID;
    *out_caps = dev->caps;
    return NVMTL_NATIVE_OK;
}

int nvmtl_native_device_is_quarantined(const nvmtl_native_device *dev)
{
    return dev && dev->quarantined;
}

nvmtl_native_status nvmtl_native_device_quarantine(nvmtl_native_device *dev,
                                                   nvmtl_native_queue_kind queue_kind,
                                                   uint32_t reason_code)
{
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;

    {
        LOCK_BO_TABLE(dev);
        dev->stats.quarantine_events++;
        if (!atomic_exchange(&dev->quarantined, 1)) dev->stats.device_lost_count++;
        dev->stats.quarantined = 1u;
        dev->stats.last_fault_queue = queue_kind;
        dev->stats.last_fault_reason = reason_code;
    }

    int rc = dev->ops.reset_or_quarantine(dev->ops.ctx, queue_kind, reason_code);
    return normalize_transport_rc(rc);
}

/* ---- BO allocation / import / ref / pin ------------------------------------------------------------------------ */

static nvmtl_native_status dev_alloc_common(nvmtl_native_device *dev, int is_import,
                                            uint32_t surface_id, uint64_t size, uint64_t align,
                                            uint32_t flags, uint64_t *out_handle,
                                            nvmtl_native_bo_info *out_info, const nvmtl_native_iosurface_layout *layout)
{
    LOCK_BO_TABLE(dev);
    uint64_t *fail_counter = is_import ? &dev->stats.iosurface_import_fail : &dev->stats.bo_alloc_fail;
    if (dev->quarantined) {
        dev->stats.post_quarantine_rejects++;
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }

    /* Flags validation. */
    if ((flags & ~NVMTL_NATIVE_BO_KNOWN_MASK) != 0u) {
        dev->stats.flag_rejects++;
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (is_import) {
        if (surface_id == 0u) {
            (*fail_counter)++;
            return NVMTL_NATIVE_ERR_INVALID;
        }
        if ((flags & (NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_HIGH_VA)) != 0u) {
            dev->stats.flag_rejects++;
            (*fail_counter)++;
            return NVMTL_NATIVE_ERR_INVALID;
        }
        flags |= NVMTL_NATIVE_BO_IOSURFACE;
    } else {
        if ((flags & NVMTL_NATIVE_BO_IOSURFACE) != 0u) {
            dev->stats.flag_rejects++;
            (*fail_counter)++;
            return NVMTL_NATIVE_ERR_INVALID;
        }
    }

    nvmtl_bo_geom geom;
    int why = dev_compute_geometry(dev, size, align, flags, &geom);
    if (why == 1) {
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (why == 2) {
        dev->stats.alignment_rejects++;
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (why == 3) {
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_OVERFLOW;
    }

    /* Table capacity (free_head lookup without popping until success). */
    if (dev->free_head == 0u) {
        dev->stats.table_full_rejects++;
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_NOMEM;
    }
    uint32_t slot_idx = dev->free_head - 1u;

    int counts_vram = ((flags & NVMTL_NATIVE_BO_VRAM) != 0u) ? 1 : 0;
    if (!dev_budget_fits(dev, counts_vram, geom.aligned_size)) {
        dev->stats.budget_rejects++;
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_NOMEM;
    }

    uint32_t th = 0u;
    uint64_t gpu_va = 0ull;
    void *cpu_ptr = NULL;
    int rc;
    if (layout) {
        rc = dev->ops.bo_export_iosurface(dev->ops.ctx, surface_id, geom.aligned_size,
                                          geom.eff_align, flags, layout, &th, &gpu_va);
    } else if (is_import) {
        rc = dev->ops.bo_import_iosurface(dev->ops.ctx, surface_id, geom.aligned_size,
                                          geom.eff_align, flags, &th, &gpu_va);
    } else {
        rc = dev->ops.bo_alloc(dev->ops.ctx, geom.aligned_size, geom.eff_align, flags,
                               &th, &gpu_va, &cpu_ptr);
    }
    if (rc != 0) {
        (*fail_counter)++;
        return normalize_transport_rc(rc);
    }
    if (th == 0u) {
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }

    nvmtl_native_status vrc = nvmtl_native_va_validate_range(gpu_va, geom.aligned_size, geom.eff_align);
    if (vrc != NVMTL_NATIVE_OK ||
        ((flags & NVMTL_NATIVE_BO_HIGH_VA) && (gpu_va >> 32) != 0xFFFF8000ull)) {
        dev_transport_rollback_free(dev, th);
        dev->stats.va_invalid_rejects++;
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    if (dev_va_overlaps(dev, gpu_va, geom.aligned_size)) {
        dev_transport_rollback_free(dev, th);
        dev->stats.va_overlap_rejects++;
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_VA_OVERLAP;
    }
    if (!is_import && (flags & NVMTL_NATIVE_BO_CPU_MAPPED) != 0u && cpu_ptr == NULL) {
        dev_transport_rollback_free(dev, th);
        (*fail_counter)++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }

    /* Commit into the indexed slot table. */
    nvmtl_dev_slot *slot = &dev->slots[slot_idx];
    dev->free_head = slot->next_free;
    uint32_t generation = slot->generation;
    memset(slot, 0, sizeof(*slot));
    slot->active = 1u;
    slot->generation = generation;
    slot->gpu_va = gpu_va;
    slot->size = geom.aligned_size;
    slot->alignment = geom.eff_align;
    slot->budget_bytes = geom.aligned_size;
    slot->flags = flags;
    slot->refcount = 1u;
    slot->pin_count = 0u;
    slot->transport_handle = th;
    slot->surface_id = is_import ? surface_id : 0u;
    slot->cpu_ptr = is_import ? NULL : cpu_ptr;
    slot->counts_vram = counts_vram;
    slot->next_free = 0u;

    dev->active_count++;
    dev_budget_add(dev, counts_vram, geom.aligned_size);
    if (is_import) dev->stats.iosurface_imports++;
    else dev->stats.bo_alloc_ok++;
    dev_stats_sync(dev);

    uint64_t handle = make_handle(slot_idx, generation);
    if (out_handle) *out_handle = handle;
    dev_fill_info(dev, slot, handle, out_info);
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_device_bo_alloc(nvmtl_native_device *dev, uint64_t size, uint64_t align,
                                                 uint32_t flags, uint64_t *out_handle,
                                                 nvmtl_native_bo_info *out_info)
{
    if (!dev || !out_handle) return NVMTL_NATIVE_ERR_INVALID;
    *out_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    return dev_alloc_common(dev, 0, 0u, size, align, flags, out_handle, out_info, NULL);
}

nvmtl_native_status nvmtl_native_device_bo_import_iosurface(nvmtl_native_device *dev, uint32_t surface_id,
                                                            uint64_t size, uint64_t align, uint32_t flags,
                                                            uint64_t *out_handle,
                                                            nvmtl_native_bo_info *out_info)
{
    if (!dev || !out_handle) return NVMTL_NATIVE_ERR_INVALID;
    *out_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    return dev_alloc_common(dev, 1, surface_id, size, align, flags, out_handle, out_info, NULL);
}

nvmtl_native_status nvmtl_native_device_bo_export_iosurface(nvmtl_native_device *dev, uint32_t surface_id,
    uint64_t size, const nvmtl_native_iosurface_layout *layout, uint64_t *out_handle, nvmtl_native_bo_info *out_info)
{
    if (!dev || !out_handle || !layout || !layout->width || !layout->height ||
        !layout->pitch || !layout->format || layout->height > size / layout->pitch)
        return NVMTL_NATIVE_ERR_INVALID;
    *out_handle = 0;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!dev->ops.bo_export_iosurface) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    return dev_alloc_common(dev, 1, surface_id, size, NVMTL_NATIVE_PAGE_SIZE, NVMTL_NATIVE_BO_IOSURFACE,
                            out_handle, out_info, layout);
}

nvmtl_native_status nvmtl_native_device_bo_get(nvmtl_native_device *dev, uint64_t handle,
                                               nvmtl_native_bo_info *out_info)
{
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    LOCK_BO_TABLE(dev);
    nvmtl_dev_slot *slot = dev_lookup_slot(dev, handle);
    if (!slot) {
        dev->stats.handle_stale_rejects++;
        if (out_info) memset(out_info, 0, sizeof(*out_info));
        return NVMTL_NATIVE_ERR_STALE;
    }
    dev_fill_info(dev, slot, handle, out_info);
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_device_bo_ref(nvmtl_native_device *dev, uint64_t handle)
{
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    LOCK_BO_TABLE(dev);
    nvmtl_dev_slot *slot = dev_lookup_slot(dev, handle);
    if (!slot) {
        dev->stats.handle_stale_rejects++;
        return NVMTL_NATIVE_ERR_STALE;
    }
    if (slot->refcount == UINT32_MAX) return NVMTL_NATIVE_ERR_OVERFLOW;
    slot->refcount++;
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_device_bo_unref(nvmtl_native_device *dev, uint64_t handle)
{
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    LOCK_BO_TABLE(dev);
    nvmtl_dev_slot *slot = dev_lookup_slot(dev, handle);
    if (!slot) {
        dev->stats.bo_free_stale_reject++;
        return NVMTL_NATIVE_ERR_STALE;
    }
    if (slot->refcount == 0u) {
        /* Double unref while the BO is still alive only because it is pinned. */
        dev->stats.bo_free_stale_reject++;
        return NVMTL_NATIVE_ERR_STALE;
    }
    slot->refcount--;
    if (slot->refcount == 0u && slot->pin_count == 0u) {
        dev_release_slot(dev, dev_slot_index(dev, slot));
    }
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_device_bo_pin(nvmtl_native_device *dev, uint64_t handle)
{
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    LOCK_BO_TABLE(dev);
    if (dev->quarantined) {
        dev->stats.post_quarantine_rejects++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    nvmtl_dev_slot *slot = dev_lookup_slot(dev, handle);
    if (!slot) {
        dev->stats.handle_stale_rejects++;
        return NVMTL_NATIVE_ERR_STALE;
    }
    if (slot->pin_count == UINT32_MAX || dev->total_pins == UINT32_MAX)
        return NVMTL_NATIVE_ERR_OVERFLOW;
    slot->pin_count++;
    dev->total_pins++;
    dev_stats_sync(dev);
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_device_bo_unpin(nvmtl_native_device *dev, uint64_t handle)
{
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    LOCK_BO_TABLE(dev);
    /* Cleanup (unpin) remains permitted while quarantined so in-flight pins can always be released. */
    nvmtl_dev_slot *slot = dev_lookup_slot(dev, handle);
    if (!slot) {
        dev->stats.handle_stale_rejects++;
        return NVMTL_NATIVE_ERR_STALE;
    }
    if (slot->pin_count == 0u) {
        dev->stats.pin_underflow_rejects++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    slot->pin_count--;
    if (dev->total_pins > 0u) dev->total_pins--;
    dev_stats_sync(dev);
    /* A BO whose logical refcount already hit 0 while pinned now retires physically. */
    if (slot->pin_count == 0u && slot->refcount == 0u) {
        dev_release_slot(dev, dev_slot_index(dev, slot));
    }
    return NVMTL_NATIVE_OK;
}

/* ---- Device transport wrappers --------------------------------------------------------------------------------- */

nvmtl_native_status nvmtl_native_device_submit_ib(nvmtl_native_device *dev,
                                                  nvmtl_native_queue_kind queue_kind,
                                                  uint64_t ib_va, uint32_t ib_dwords,
                                                  uint64_t fence_va, uint64_t fence_seq,
                                                  uint64_t *out_submit_id)
{
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    if (dev->quarantined) {
        dev->stats.post_quarantine_rejects++;
        dev->stats.submit_fail++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (ib_dwords == 0u || fence_seq == 0ull) {
        dev->stats.submit_fail++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (ib_dwords > dev->max_ib_dwords) {
        dev->stats.submit_fail++;
        return NVMTL_NATIVE_ERR_OVERFLOW;
    }
    if (!va_raw_range_ok(ib_va, (uint64_t)ib_dwords * 4ull, 4ull) ||
        !va_raw_range_ok(fence_va, NVMTL_NATIVE_FENCE_ALIGN, NVMTL_NATIVE_FENCE_ALIGN)) {
        dev->stats.submit_fail++;
        return NVMTL_NATIVE_ERR_INVALID;
    }

    uint64_t submit_id = 0ull;
    int rc = dev->ops.submit_ib(dev->ops.ctx, queue_kind, ib_va, ib_dwords, fence_va,
                                fence_seq, &submit_id);
    if (rc != 0) {
        dev->stats.submit_fail++;
        nvmtl_native_status st = normalize_transport_rc(rc);
        if (st == NVMTL_NATIVE_ERR_DEVICE_LOST) {
            (void)nvmtl_native_device_quarantine(dev, queue_kind, NVMTL_NATIVE_FAULT_REASON_TRANSPORT);
            return NVMTL_NATIVE_ERR_DEVICE_LOST;
        }
        return st;
    }
    dev->stats.submit_ok++;
    if (out_submit_id) *out_submit_id = submit_id;
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_device_query_fence(nvmtl_native_device *dev,
                                                    nvmtl_native_queue_kind queue_kind,
                                                    uint64_t fence_va, uint64_t *out_completed_seq)
{
    if (!dev || !out_completed_seq) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    if (dev->quarantined) {
        dev->stats.post_quarantine_rejects++;
        dev->stats.fence_query_fail++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (!va_raw_range_ok(fence_va, NVMTL_NATIVE_FENCE_ALIGN, NVMTL_NATIVE_FENCE_ALIGN)) {
        dev->stats.fence_query_fail++;
        return NVMTL_NATIVE_ERR_INVALID;
    }

    uint64_t completed = 0ull;
    int rc = dev->ops.query_fence(dev->ops.ctx, queue_kind, fence_va, &completed);
    if (rc != 0) {
        dev->stats.fence_query_fail++;
        nvmtl_native_status st = normalize_transport_rc(rc);
        if (st == NVMTL_NATIVE_ERR_DEVICE_LOST) {
            (void)nvmtl_native_device_quarantine(dev, queue_kind, NVMTL_NATIVE_FAULT_REASON_TRANSPORT);
            return NVMTL_NATIVE_ERR_DEVICE_LOST;
        }
        return st;
    }
    dev->stats.fence_query_ok++;
    *out_completed_seq = completed;
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_device_wait_fence(nvmtl_native_device *dev,
                                                   nvmtl_native_queue_kind queue_kind,
                                                   uint64_t fence_va, uint64_t target_seq,
                                                   uint64_t timeout_ns)
{
    if (!dev) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    if (dev->quarantined) {
        dev->stats.post_quarantine_rejects++;
        dev->stats.fence_waits_error++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (target_seq == 0ull ||
        !va_raw_range_ok(fence_va, NVMTL_NATIVE_FENCE_ALIGN, NVMTL_NATIVE_FENCE_ALIGN)) {
        dev->stats.fence_waits_error++;
        return NVMTL_NATIVE_ERR_INVALID;
    }

    int rc = dev->ops.wait_fence(dev->ops.ctx, queue_kind, fence_va, target_seq, timeout_ns);
    nvmtl_native_status st = normalize_transport_rc(rc);
    if (st == NVMTL_NATIVE_OK) {
        dev->stats.fence_waits_ok++;
        return NVMTL_NATIVE_OK;
    }
    if (st == NVMTL_NATIVE_ERR_TIMEOUT) {
        dev->stats.fence_waits_timeout++;
        return NVMTL_NATIVE_ERR_TIMEOUT;
    }
    dev->stats.fence_waits_error++;
    if (st == NVMTL_NATIVE_ERR_DEVICE_LOST) {
        (void)nvmtl_native_device_quarantine(dev, queue_kind, NVMTL_NATIVE_FAULT_REASON_TRANSPORT);
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    return st;
}

void nvmtl_native_device_get_stats(const nvmtl_native_device *dev, nvmtl_native_device_stats *out_stats)
{
    if (!out_stats) return;
    if (!dev) {
        memset(out_stats, 0, sizeof(*out_stats));
        return;
    }
    *out_stats = dev->stats;
}

/* ---- PhxBringup ('N48N') transport descriptor helpers --------------------------------------------------------- */

static int phxn_va_window_valid(uint64_t first, uint64_t last, int high)
{
    if (first == 0ull && last == 0ull) return 1;
    if (first == 0ull || last == 0ull) return 0;
    if (first > last) return 0;
    if (!nvmtl_native_va_is_canonical_48(first) || !nvmtl_native_va_is_canonical_48(last)) return 0;
    if (high) {
        return first >= NVMTL_NATIVE_VA_HIGH_BASE;
    }
    return last < NVMTL_NATIVE_VA_LOW_LIMIT;
}

nvmtl_native_status nvmtl_phxbringup_desc_to_caps(const nvmtl_phxbringup_transport_desc *desc,
                                                  nvmtl_native_device_caps *out_caps)
{
    if (!desc || !out_caps) return NVMTL_NATIVE_ERR_INVALID;
    if (desc->uc_type != NVMTL_PHXN_UC_TYPE) return NVMTL_NATIVE_ERR_INVALID;
    if (desc->abi_version != NVMTL_PHXN_ABI_VERSION) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (desc->abi_minor < NVMTL_PHXN_ABI_MINOR) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (desc->kext_build != NVMTL_PHXN_KEXT_BUILD) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (desc->vmid != NVMTL_PHXN_VMID) return NVMTL_NATIVE_ERR_INVALID;

    if (desc->cu_count == 0u || desc->cu_count > 256u) return NVMTL_NATIVE_ERR_INVALID;
    if (desc->supports_wave32 != 1u) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (desc->supports_wave64 > 1u) return NVMTL_NATIVE_ERR_INVALID;
    if (desc->max_ib_dwords < 16u || desc->max_ib_dwords > NVMTL_NATIVE_MAX_IB_DWORDS_CAP)
        return NVMTL_NATIVE_ERR_INVALID;
    if (desc->max_bos == 0u || desc->max_bos > NVMTL_PHXN_MAX_BOS) return NVMTL_NATIVE_ERR_INVALID;
    if (desc->fence_slots == 0u || desc->fence_slots > NVMTL_PHXN_FENCE_SLOTS)
        return NVMTL_NATIVE_ERR_INVALID;
    if (desc->ring_size_dwords == 0u) return NVMTL_NATIVE_ERR_INVALID;
    if (desc->max_doorbell_slots == 0u) return NVMTL_NATIVE_ERR_INVALID;

    if (desc->vram_bytes != 0ull && desc->vram_visible_bytes != 0ull &&
        desc->vram_visible_bytes > desc->vram_bytes) {
        return NVMTL_NATIVE_ERR_INVALID;
    }
    uint64_t wired = desc->wired_budget_bytes ? desc->wired_budget_bytes : desc->gtt_bytes;
    if (desc->gtt_bytes != 0ull && wired > desc->gtt_bytes) return NVMTL_NATIVE_ERR_INVALID;
    if (desc->vram_bytes == 0ull && desc->vram_visible_bytes == 0ull && wired == 0ull)
        return NVMTL_NATIVE_ERR_INVALID;

    if (!phxn_va_window_valid(desc->va_low_first, desc->va_low_last, 0))
        return NVMTL_NATIVE_ERR_INVALID;
    if (!phxn_va_window_valid(desc->va_high_first, desc->va_high_last, 1))
        return NVMTL_NATIVE_ERR_INVALID;

    memset(out_caps, 0, sizeof(*out_caps));
    out_caps->gfx_ip_major = NVMTL_NATIVE_GFX_IP_MAJOR;
    out_caps->gfx_ip_minor = NVMTL_NATIVE_GFX_IP_MINOR;
    out_caps->gfx_ip_rev = NVMTL_NATIVE_GFX_IP_REV;
    out_caps->cu_count = desc->cu_count;
    out_caps->max_waves_per_cu = 32u;
    out_caps->supports_wave32 = desc->supports_wave32;
    out_caps->supports_wave64 = desc->supports_wave64;
    out_caps->vram_bytes = desc->vram_bytes;
    out_caps->vram_visible_bytes = desc->vram_visible_bytes;
    out_caps->gtt_bytes = desc->gtt_bytes;
    out_caps->wired_budget_bytes = wired;
    out_caps->max_bo_bytes = NVMTL_NATIVE_MAX_BO_BYTES;
    out_caps->max_ib_dwords = desc->max_ib_dwords;
    out_caps->max_ibs_per_submit = NVMTL_PHXN_MAX_IBS;
    out_caps->max_ring_dwords = desc->ring_size_dwords;
    out_caps->max_doorbell_slots = desc->max_doorbell_slots;
    out_caps->max_fence_slots = desc->fence_slots;
    out_caps->max_bos = desc->max_bos;
    out_caps->page_size_bytes = (uint32_t)NVMTL_NATIVE_PAGE_SIZE;
    out_caps->ring_alignment_bytes = NVMTL_NATIVE_IB_ALIGN;
    out_caps->tiled_alignment_bytes = (uint32_t)NVMTL_NATIVE_TILED_ALIGN;
    out_caps->va_low_first = desc->va_low_first;
    out_caps->va_low_last = desc->va_low_last;
    out_caps->va_high_first = desc->va_high_first;
    out_caps->va_high_last = desc->va_high_last;
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_phxbringup_desc_from_info(nvmtl_phxbringup_transport_desc *out_desc,
                                                    const nvmtl_phxn_info *info,
                                                    uint32_t cu_count, uint32_t supports_wave32,
                                                    uint32_t supports_wave64)
{
    if (!out_desc || !info) return NVMTL_NATIVE_ERR_INVALID;
    memset(out_desc, 0, sizeof(*out_desc));

    if (info->abi_version != NVMTL_PHXN_ABI_VERSION) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (info->kext_build != NVMTL_PHXN_KEXT_BUILD) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (info->vmid != NVMTL_PHXN_VMID) return NVMTL_NATIVE_ERR_INVALID;
    if (info->max_ibs == 0u || info->max_ibs > NVMTL_PHXN_MAX_IBS) return NVMTL_NATIVE_ERR_INVALID;
    if (info->ring_size_dw < 16u) return NVMTL_NATIVE_ERR_INVALID;
    if (info->max_bos > NVMTL_PHXN_MAX_BOS) return NVMTL_NATIVE_ERR_INVALID;
    if (info->fence_slots > NVMTL_PHXN_FENCE_SLOTS) return NVMTL_NATIVE_ERR_INVALID;

    uint32_t max_bos = info->max_bos ? info->max_bos : NVMTL_PHXN_MAX_BOS;
    uint32_t fence_slots = info->fence_slots ? info->fence_slots : NVMTL_PHXN_FENCE_SLOTS;
    uint32_t max_ib = info->ring_size_dw;
    if (max_ib > NVMTL_NATIVE_MAX_IB_DWORDS_CAP) max_ib = NVMTL_NATIVE_MAX_IB_DWORDS_CAP;
    uint64_t vram_total = info->vram_vis_total;
    if (info->vram_hi_total > vram_total) vram_total = info->vram_hi_total;

    nvmtl_phxbringup_transport_desc d;
    memset(&d, 0, sizeof(d));
    d.uc_type = NVMTL_PHXN_UC_TYPE;
    d.abi_version = NVMTL_PHXN_ABI_VERSION;
    d.abi_minor = NVMTL_PHXN_ABI_MINOR;
    d.kext_build = NVMTL_PHXN_KEXT_BUILD;
    d.vmid = NVMTL_PHXN_VMID;
    d.cu_count = cu_count;
    d.supports_wave32 = supports_wave32;
    d.supports_wave64 = supports_wave64;
    d.max_ib_dwords = max_ib;
    d.max_bos = max_bos;
    d.fence_slots = fence_slots;
    d.ring_size_dwords = info->ring_size_dw;
    d.max_doorbell_slots = fence_slots;
    d.vram_bytes = vram_total;
    d.vram_visible_bytes = info->vram_vis_total;
    d.gtt_bytes = info->gtt_cap;
    d.wired_budget_bytes = info->gtt_cap;
    d.va_low_first = info->va_low_first;
    d.va_low_last = info->va_low_last;
    d.va_high_first = info->va_high_first;
    d.va_high_last = info->va_high_last;

    nvmtl_native_device_caps check;
    nvmtl_native_status rc = nvmtl_phxbringup_desc_to_caps(&d, &check);
    if (rc != NVMTL_NATIVE_OK) return rc;
    *out_desc = d;
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_device_config_from_phxbringup(
    const nvmtl_phxbringup_transport_desc *desc,
    nvmtl_native_device_config *out_cfg)
{
    if (!desc || !out_cfg) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_native_device_caps caps;
    nvmtl_native_status rc = nvmtl_phxbringup_desc_to_caps(desc, &caps);
    if (rc != NVMTL_NATIVE_OK) return rc;
    if (!ops_all_present(&desc->ops)) return NVMTL_NATIVE_ERR_INVALID;
    memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->transport = desc->ops;
    return NVMTL_NATIVE_OK;
}

/* ---- Deterministic in-memory mock transport -------------------------------------------------------------------- */

static uint64_t mock_align_up(uint64_t v, uint64_t a)
{
    if (a <= 1ull) return v;
    return (v + (a - 1ull)) & ~(a - 1ull);
}

/* Allocate from the requested canonical VA window. */
static uint64_t mock_alloc_va(nvmtl_native_mock_transport *m, uint64_t size, uint64_t align, uint32_t flags)
{
    if (m->override_next_va) {
        m->override_next_va = 0;
        return m->next_alloc_va;
    }
    uint64_t stride_align = align >= NVMTL_NATIVE_MOCK_VA_STRIDE ? align : NVMTL_NATIVE_MOCK_VA_STRIDE;
    uint64_t *next = (flags & NVMTL_NATIVE_BO_HIGH_VA) ? &m->next_high_va : &m->next_va;
    uint64_t va = mock_align_up(*next, stride_align);
    *next = mock_align_up(va + size, stride_align);
    return va;
}

static int mock_find_free_slot(const nvmtl_native_mock_transport *m)
{
    for (uint32_t i = 0; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        if (!m->bos[i].live) return (int)i;
    }
    return -1;
}

static int mock_bo_alloc(void *ctx, uint64_t size, uint64_t align, uint32_t flags,
                         uint32_t *out_bo_handle, uint64_t *out_gpu_va, void **out_cpu_ptr)
{
    nvmtl_native_mock_transport *m = (nvmtl_native_mock_transport *)ctx;
    if (!m || !out_bo_handle || !out_gpu_va || !out_cpu_ptr) return NVMTL_NATIVE_ERR_INVALID;
    if (m->fail_bo_alloc) return NVMTL_NATIVE_ERR_TRANSPORT;
    if (size == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (align == 0ull) align = NVMTL_NATIVE_PAGE_SIZE;

    int slot = mock_find_free_slot(m);
    if (slot < 0) return NVMTL_NATIVE_ERR_NOMEM;

    void *cpu = NULL;
    if ((flags & NVMTL_NATIVE_BO_CPU_MAPPED) != 0u) {
        if (size > (uint64_t)SIZE_MAX) return NVMTL_NATIVE_ERR_OVERFLOW;
        cpu = calloc(1, (size_t)size);
        if (!cpu) return NVMTL_NATIVE_ERR_NOMEM;
    }
    uint64_t va = mock_alloc_va(m, size, align, flags);
    uint32_t handle = (uint32_t)slot + 1u;
    nvmtl_native_mock_bo *bo = &m->bos[slot];
    memset(bo, 0, sizeof(*bo));
    bo->handle = handle;
    bo->surface_id = 0u;
    bo->flags = flags;
    bo->live = 1;
    bo->size = size;
    bo->gpu_va = va;
    bo->cpu_ptr = cpu;

    m->total_bo_allocs++;
    m->live_bos++;
    *out_bo_handle = handle;
    *out_gpu_va = va;
    *out_cpu_ptr = cpu;
    return NVMTL_NATIVE_OK;
}

static int mock_bo_free(void *ctx, uint32_t bo_handle)
{
    nvmtl_native_mock_transport *m = (nvmtl_native_mock_transport *)ctx;
    if (!m) return NVMTL_NATIVE_ERR_INVALID;
    m->bo_free_calls++;
    if (m->fail_bo_free) return NVMTL_NATIVE_ERR_TRANSPORT;
    if (bo_handle == 0u || bo_handle > NVMTL_NATIVE_MOCK_MAX_BOS) return NVMTL_NATIVE_ERR_STALE;
    nvmtl_native_mock_bo *bo = &m->bos[bo_handle - 1u];
    if (!bo->live || bo->handle != bo_handle) return NVMTL_NATIVE_ERR_STALE;
    if (bo->cpu_ptr) free(bo->cpu_ptr);
    memset(bo, 0, sizeof(*bo));
    if (m->live_bos > 0u) m->live_bos--;
    m->total_bo_frees++;
    return NVMTL_NATIVE_OK;
}

static int mock_bo_import_iosurface(void *ctx, uint32_t surface_id, uint64_t size, uint64_t align,
                                    uint32_t flags, uint32_t *out_bo_handle, uint64_t *out_gpu_va)
{
    nvmtl_native_mock_transport *m = (nvmtl_native_mock_transport *)ctx;
    if (!m || !out_bo_handle || !out_gpu_va) return NVMTL_NATIVE_ERR_INVALID;
    if (m->fail_import) return NVMTL_NATIVE_ERR_TRANSPORT;
    if (surface_id == 0u || size == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (align == 0ull) align = NVMTL_NATIVE_PAGE_SIZE;

    int slot = mock_find_free_slot(m);
    if (slot < 0) return NVMTL_NATIVE_ERR_NOMEM;

    uint64_t va = mock_alloc_va(m, size, align, flags);
    uint32_t handle = (uint32_t)slot + 1u;
    nvmtl_native_mock_bo *bo = &m->bos[slot];
    memset(bo, 0, sizeof(*bo));
    bo->handle = handle;
    bo->surface_id = surface_id;
    bo->flags = flags | NVMTL_NATIVE_BO_IOSURFACE;
    bo->live = 1;
    bo->size = size;
    bo->gpu_va = va;
    bo->cpu_ptr = NULL;

    m->total_imports++;
    m->live_bos++;
    *out_bo_handle = handle;
    *out_gpu_va = va;
    return NVMTL_NATIVE_OK;
}

static int mock_bo_export_iosurface(void *ctx, uint32_t id, uint64_t size, uint64_t align,
    uint32_t flags, const nvmtl_native_iosurface_layout *layout, uint32_t *handle, uint64_t *va)
{
    if (!layout) return NVMTL_NATIVE_ERR_INVALID;
    return mock_bo_import_iosurface(ctx, id, size, align, flags, handle, va);
}

static int mock_register_fence(nvmtl_native_mock_transport *m, nvmtl_native_queue_kind q,
                               uint64_t fence_va)
{
    uint32_t qi = (uint32_t)q;
    if (fence_va == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (m->queue_fence_registered[qi]) {
        return m->queue_fence_va[qi] == fence_va ? NVMTL_NATIVE_OK : NVMTL_NATIVE_ERR_INVALID;
    }
    m->queue_fence_registered[qi] = 1;
    m->queue_fence_va[qi] = fence_va;
    return NVMTL_NATIVE_OK;
}

static int mock_submit_ib(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t ib_va,
                          uint32_t ib_dwords, uint64_t fence_va, uint64_t fence_seq,
                          uint64_t *out_submit_id)
{
    nvmtl_native_mock_transport *m = (nvmtl_native_mock_transport *)ctx;
    if (!m) return NVMTL_NATIVE_ERR_INVALID;
    if (m->fail_submit) return NVMTL_NATIVE_ERR_TRANSPORT;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    if (ib_va == 0ull || ib_dwords == 0u || fence_seq == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    int frc = mock_register_fence(m, queue_kind, fence_va);
    if (frc != 0) return frc;

    uint32_t qi = (uint32_t)queue_kind;
    if (fence_seq <= m->current_fence_seq[qi]) return NVMTL_NATIVE_ERR_INVALID;
    m->current_fence_seq[qi] = fence_seq;
    if (m->auto_complete) m->completed_seq[qi] = fence_seq;

    uint64_t nth = m->total_submits;
    uint64_t submit_id = ++m->next_submit_id;
    nvmtl_native_mock_submit *ent = &m->submit_log[nth % NVMTL_NATIVE_MOCK_LOG_CAP];
    ent->submit_id = submit_id;
    ent->queue_kind = queue_kind;
    ent->ib_va = ib_va;
    ent->ib_dwords = ib_dwords;
    ent->fence_va = fence_va;
    ent->fence_seq = fence_seq;

    m->total_submits++;
    if (m->total_submits > NVMTL_NATIVE_MOCK_LOG_CAP)
        m->submit_log_base = m->total_submits - NVMTL_NATIVE_MOCK_LOG_CAP;
    if (out_submit_id) *out_submit_id = submit_id;
    return NVMTL_NATIVE_OK;
}

static int mock_query_fence(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t fence_va,
                            uint64_t *out_completed_seq)
{
    nvmtl_native_mock_transport *m = (nvmtl_native_mock_transport *)ctx;
    if (!m || !out_completed_seq) return NVMTL_NATIVE_ERR_INVALID;
    if (m->fail_query) return NVMTL_NATIVE_ERR_TRANSPORT;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    int frc = mock_register_fence(m, queue_kind, fence_va);
    if (frc != 0) return frc;
    *out_completed_seq = m->completed_seq[(uint32_t)queue_kind];
    return NVMTL_NATIVE_OK;
}

static int mock_wait_fence(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t fence_va,
                           uint64_t target_seq, uint64_t timeout_ns)
{
    (void)timeout_ns;
    nvmtl_native_mock_transport *m = (nvmtl_native_mock_transport *)ctx;
    if (!m) return NVMTL_NATIVE_ERR_INVALID;
    if (m->fail_wait) return NVMTL_NATIVE_ERR_TRANSPORT;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    int frc = mock_register_fence(m, queue_kind, fence_va);
    if (frc != 0) return frc;
    if (target_seq == 0ull) return NVMTL_NATIVE_ERR_INVALID;

    uint32_t qi = (uint32_t)queue_kind;
    if (m->completed_seq[qi] >= target_seq) return NVMTL_NATIVE_OK;
    if (m->wait_completes_pending && target_seq <= m->current_fence_seq[qi]) {
        m->completed_seq[qi] = target_seq;
        return NVMTL_NATIVE_OK;
    }
    return NVMTL_NATIVE_ERR_TIMEOUT;
}

static int mock_query_device_caps(void *ctx, nvmtl_native_device_caps *out_caps)
{
    nvmtl_native_mock_transport *m = (nvmtl_native_mock_transport *)ctx;
    if (!m || !out_caps) return NVMTL_NATIVE_ERR_INVALID;
    if (m->fail_caps) return NVMTL_NATIVE_ERR_TRANSPORT;
    *out_caps = m->caps;
    return NVMTL_NATIVE_OK;
}

static int mock_reset_or_quarantine(void *ctx, nvmtl_native_queue_kind queue_kind, uint32_t reason_code)
{
    nvmtl_native_mock_transport *m = (nvmtl_native_mock_transport *)ctx;
    if (!m) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    m->reset_calls++;
    m->reset_queue_count[(uint32_t)queue_kind]++;
    m->last_reset_queue = queue_kind;
    m->last_reset_reason = reason_code;
    if (m->fail_reset) return NVMTL_NATIVE_ERR_TRANSPORT;
    return NVMTL_NATIVE_OK;
}

void nvmtl_native_mock_init(nvmtl_native_mock_transport *m)
{
    if (!m) return;
    memset(m, 0, sizeof(*m));
    nvmtl_native_device_caps *c = &m->caps;
    c->gfx_ip_major = NVMTL_NATIVE_GFX_IP_MAJOR;
    c->gfx_ip_minor = NVMTL_NATIVE_GFX_IP_MINOR;
    c->gfx_ip_rev = NVMTL_NATIVE_GFX_IP_REV;
    c->cu_count = NVMTL_NATIVE_GFX1103_CU_COUNT;
    c->max_waves_per_cu = 32u;
    c->supports_wave32 = 1u;
    c->supports_wave64 = 1u;
    c->vram_bytes = 4ull << 30;                /* 4 GiB carved-out UMA VRAM */
    c->vram_visible_bytes = 4032ull << 20;     /* ReBAR / visible aperture */
    c->gtt_bytes = 8ull << 30;                 /* 8 GiB GTT */
    c->wired_budget_bytes = 2ull << 30;        /* 2 GiB wired UMA host budget */
    c->max_bo_bytes = NVMTL_NATIVE_MAX_BO_BYTES;
    c->max_ib_dwords = 131072u;                /* 128K dwords = 512 KiB */
    c->max_ibs_per_submit = NVMTL_PHXN_MAX_IBS;
    c->max_ring_dwords = 1u << 20;             /* 1M dwords = 4 MiB */
    c->max_doorbell_slots = 16u;
    c->max_fence_slots = NVMTL_PHXN_FENCE_SLOTS;
    c->max_bos = NVMTL_NATIVE_MOCK_MAX_BOS;
    c->page_size_bytes = (uint32_t)NVMTL_NATIVE_PAGE_SIZE;
    c->ring_alignment_bytes = NVMTL_NATIVE_IB_ALIGN;
    c->tiled_alignment_bytes = (uint32_t)NVMTL_NATIVE_TILED_ALIGN;
    c->va_low_first = 0x0000000000010000ull;
    c->va_low_last = NVMTL_NATIVE_VA_LOW_LIMIT - 1ull;
    c->va_high_first = NVMTL_NATIVE_VA_HIGH_BASE;
    c->va_high_last = 0xFFFFFFFFFFFFF000ull;

    m->next_va = NVMTL_NATIVE_MOCK_VA_BASE;
    m->next_high_va = NVMTL_NATIVE_VA_HIGH_BASE;
    m->last_reset_queue = NVMTL_NATIVE_QUEUE_GFX;
}

void nvmtl_native_mock_cleanup(nvmtl_native_mock_transport *m)
{
    if (!m) return;
    for (uint32_t i = 0; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        if (m->bos[i].live && m->bos[i].cpu_ptr) free(m->bos[i].cpu_ptr);
    }
    memset(m, 0, sizeof(*m));
}

nvmtl_native_transport_ops nvmtl_native_mock_ops(nvmtl_native_mock_transport *m)
{
    nvmtl_native_transport_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.bo_alloc = mock_bo_alloc;
    ops.bo_free = mock_bo_free;
    ops.bo_import_iosurface = mock_bo_import_iosurface;
    ops.bo_export_iosurface = mock_bo_export_iosurface;
    ops.submit_ib = mock_submit_ib;
    ops.query_fence = mock_query_fence;
    ops.wait_fence = mock_wait_fence;
    ops.query_device_caps = mock_query_device_caps;
    ops.reset_or_quarantine = mock_reset_or_quarantine;
    ops.ctx = m;
    return ops;
}

nvmtl_native_status nvmtl_native_mock_complete_up_to(nvmtl_native_mock_transport *m,
                                                     nvmtl_native_queue_kind queue_kind,
                                                     uint64_t seq)
{
    if (!m || (unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT)
        return NVMTL_NATIVE_ERR_INVALID;
    uint32_t qi = (uint32_t)queue_kind;
    if (seq > m->current_fence_seq[qi]) seq = m->current_fence_seq[qi];
    if (seq > m->completed_seq[qi]) m->completed_seq[qi] = seq;
    return NVMTL_NATIVE_OK;
}

const nvmtl_native_mock_submit *nvmtl_native_mock_submit_nth(const nvmtl_native_mock_transport *m,
                                                             uint64_t nth)
{
    if (!m) return NULL;
    if (nth < m->submit_log_base || nth >= m->total_submits) return NULL;
    return &m->submit_log[nth % NVMTL_NATIVE_MOCK_LOG_CAP];
}

const nvmtl_native_mock_bo *nvmtl_native_mock_find_bo_va(const nvmtl_native_mock_transport *m,
                                                         uint64_t gpu_va)
{
    if (!m || gpu_va == 0ull) return NULL;
    for (uint32_t i = 0; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        if (m->bos[i].live && m->bos[i].gpu_va == gpu_va) return &m->bos[i];
    }
    return NULL;
}
