/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * nullarc_native_resources.c - Native 3E independent resource management:
 * Buffer, Texture and Heap ownership, generation-tagged handles, reference
 * leases, submission-bound in-flight references and deferred reclamation.
 *
 * Pure C11. Reuses the existing BO/GPUVA interface and GPUVM heap sub-allocator
 * through nvmtl_native_device.h / nvmtl_native_heap.h. Zero Vulkan, RADV,
 * Turnip, metal2vulkan, LLVM, IOKit, Metal framework or dynamic-loader calls.
 * Caller-serialized: no internal locks.
 */
#include "nullarc_native_resources.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal types -------------------------------------------------------------------------------------------- */

#define RES_INDEX_MASK    0xFFFFFFFFu
#define RES_MAX_MIPS      NULLARC_NATIVE_RES_MAX_MIPS
#define RES_PAGE_ALIGN    NULLARC_NATIVE_RES_PAGE_SIZE

typedef struct {
    uint64_t offset;
    uint64_t layer_stride;
    uint64_t slice_size;
    uint64_t row_pitch;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t pad;
} res_mip_layout;

typedef struct {
    uint32_t active;
    uint32_t generation; /* never 0 while inactive history is preserved */
    uint32_t kind;
    uint32_t state;
    uint32_t user_refs;
    uint32_t lease_count;
    uint32_t in_flight_count;
    uint32_t flags;
    uint32_t imported;
    uint32_t surface_ref_held;
    uint32_t surface_id;
    uint32_t plane;
    uint32_t hazard;
    uint32_t heap_alloc_id;
    uint32_t heap_slot;      /* parent heap slot index when heap_handle != 0 and kind != HEAP */
    uint32_t heap_type;
    uint32_t heap_child_count;
    uint32_t tex_width;
    uint32_t tex_height;
    uint32_t tex_depth;
    uint32_t tex_layers;
    uint32_t tex_mips;
    uint32_t tex_format;
    uint32_t tex_bpp;
    uint64_t gpu_va;
    uint64_t size_bytes;     /* logical resource size */
    uint64_t backing_size;   /* owning BO aligned size (or parent heap size for suballocations) */
    uint64_t alignment;
    uint64_t bo_handle;      /* standalone/heap BO handle, or copy of parent heap BO for suballoc pinning */
    nullarc_native_res_handle heap_handle;
    uint64_t heap_offset;
    uint64_t owner_queue_id;
    nvmtl_heap *heap;        /* heap metadata for kind == HEAP */
    void *cpu_ptr;           /* CPU mapping for standalone/heap; computed offset for suballocations */
    res_mip_layout mips[RES_MAX_MIPS];
} res_slot;

typedef struct {
    uint32_t active;
    uint32_t generation;
    uint32_t res_slot;
    uint32_t res_generation;
} res_lease_slot;

typedef struct {
    uint32_t active;
    uint32_t res_slot;
    uint32_t res_generation;
    uint32_t reserved;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t bo_handle;
    uint64_t offset;
    uint64_t size;
} res_usage_slot;

typedef struct {
    uint32_t active;
    uint32_t reserved;
    uint64_t queue_id;
    uint64_t max_seq_seen;
    uint64_t completed_seq;
} res_queue_slot;

struct nullarc_native_res_manager {
    uint32_t max_resources;
    uint32_t max_leases;
    uint32_t max_usage_entries;
    uint32_t max_queues;
    nullarc_native_res_device_ops device;
    nullarc_native_res_iosurface_ops iosurface;
    nullarc_native_res_notify_ops notify;
    res_slot *resources;
    res_lease_slot *leases;
    res_usage_slot *usages;
    res_queue_slot *queues;
    nullarc_native_res_stats stats;
};

#if defined(__cplusplus)
#define RES_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define RES_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif
RES_STATIC_ASSERT(sizeof(nullarc_native_res_handle) == 8, "resource handle must be 64-bit");
RES_STATIC_ASSERT(sizeof(nullarc_native_res_lease) == 8, "lease handle must be 64-bit");
RES_STATIC_ASSERT(NULLARC_NATIVE_RES_HEAP_GRANULE == NVMTL_HEAP_GRANULE_BYTES, "heap granule drift");

/* ---- Small helpers --------------------------------------------------------------------------------------------- */

static int u64_is_pow2(uint64_t v) { return v != 0ull && (v & (v - 1ull)) == 0ull; }

static nullarc_native_res_status res_fail(nullarc_native_res_manager *m, nullarc_native_res_status st)
{
    if (m) {
        switch (st) {
        case NULLARC_NATIVE_RES_ERR_INVALID:     m->stats.reject_invalid++; break;
        case NULLARC_NATIVE_RES_ERR_NOMEM:       m->stats.reject_nomem++; break;
        case NULLARC_NATIVE_RES_ERR_BUSY:        m->stats.reject_busy++; break;
        case NULLARC_NATIVE_RES_ERR_OOB:         m->stats.reject_oob++; break;
        case NULLARC_NATIVE_RES_ERR_OVERFLOW:    m->stats.reject_overflow++; break;
        case NULLARC_NATIVE_RES_ERR_STALE:       m->stats.reject_stale++; break;
        case NULLARC_NATIVE_RES_ERR_ALIAS:       m->stats.reject_alias++; break;
        case NULLARC_NATIVE_RES_ERR_ORDER:       m->stats.reject_order++; break;
        case NULLARC_NATIVE_RES_ERR_CAPACITY:    m->stats.reject_capacity++; break;
        case NULLARC_NATIVE_RES_ERR_UNSUPPORTED: m->stats.reject_unsupported++; break;
        case NULLARC_NATIVE_RES_ERR_DEVICE_LOST: m->stats.reject_device_lost++; break;
        case NULLARC_NATIVE_RES_ERR_TRANSPORT:   m->stats.reject_transport++; break;
        case NULLARC_NATIVE_RES_ERR_SURFACE:     m->stats.reject_surface++; break;
        default: break;
        }
    }
    return st;
}

static nullarc_native_res_status map_native_status(nvmtl_native_status st)
{
    switch (st) {
    case NVMTL_NATIVE_OK:               return NULLARC_NATIVE_RES_OK;
    case NVMTL_NATIVE_ERR_INVALID:      return NULLARC_NATIVE_RES_ERR_INVALID;
    case NVMTL_NATIVE_ERR_NOMEM:        return NULLARC_NATIVE_RES_ERR_NOMEM;
    case NVMTL_NATIVE_ERR_BUSY:         return NULLARC_NATIVE_RES_ERR_BUSY;
    case NVMTL_NATIVE_ERR_VA_OVERLAP:   return NULLARC_NATIVE_RES_ERR_ALIAS;
    case NVMTL_NATIVE_ERR_TIMEOUT:      return NULLARC_NATIVE_RES_ERR_BUSY;
    case NVMTL_NATIVE_ERR_STALE:        return NULLARC_NATIVE_RES_ERR_STALE;
    case NVMTL_NATIVE_ERR_OVERFLOW:     return NULLARC_NATIVE_RES_ERR_OVERFLOW;
    case NVMTL_NATIVE_ERR_DEVICE_LOST:  return NULLARC_NATIVE_RES_ERR_DEVICE_LOST;
    case NVMTL_NATIVE_ERR_TRANSPORT:    return NULLARC_NATIVE_RES_ERR_TRANSPORT;
    case NVMTL_NATIVE_ERR_UNSUPPORTED:  return NULLARC_NATIVE_RES_ERR_UNSUPPORTED;
    default:                            return NULLARC_NATIVE_RES_ERR_TRANSPORT;
    }
}

static nullarc_native_res_status map_heap_status(nvmtl_heap_status st)
{
    switch (st) {
    case NVMTL_HEAP_OK:             return NULLARC_NATIVE_RES_OK;
    case NVMTL_HEAP_ERR_ARG:        return NULLARC_NATIVE_RES_ERR_INVALID;
    case NVMTL_HEAP_ERR_ALIGN:      return NULLARC_NATIVE_RES_ERR_INVALID;
    case NVMTL_HEAP_ERR_RANGE:      return NULLARC_NATIVE_RES_ERR_OOB;
    case NVMTL_HEAP_ERR_OVERFLOW:   return NULLARC_NATIVE_RES_ERR_OVERFLOW;
    case NVMTL_HEAP_ERR_OOM:        return NULLARC_NATIVE_RES_ERR_NOMEM;
    case NVMTL_HEAP_ERR_NOT_FOUND:  return NULLARC_NATIVE_RES_ERR_STALE;
    case NVMTL_HEAP_ERR_OVERLAP:    return NULLARC_NATIVE_RES_ERR_ALIAS;
    case NVMTL_HEAP_ERR_HAZARD:     return NULLARC_NATIVE_RES_ERR_ALIAS;
    case NVMTL_HEAP_ERR_DEFERRED:   return NULLARC_NATIVE_RES_ERR_BUSY;
    case NVMTL_HEAP_ERR_CAPACITY:   return NULLARC_NATIVE_RES_ERR_CAPACITY;
    case NVMTL_HEAP_ERR_INVARIANT:  return NULLARC_NATIVE_RES_ERR_INVALID;
    default:                        return NULLARC_NATIVE_RES_ERR_INVALID;
    }
}

static int format_lookup(uint32_t fmt, uint32_t *out_bpp, uint32_t *out_depth, const char **out_name)
{
    uint32_t bpp = 0u, is_depth = 0u;
    const char *name = NULL;
    switch (fmt) {
    case NULLARC_NATIVE_RES_FMT_R8_UNORM:     bpp = 1u;  name = "R8_UNORM"; break;
    case NULLARC_NATIVE_RES_FMT_RG8_UNORM:    bpp = 2u;  name = "RG8_UNORM"; break;
    case NULLARC_NATIVE_RES_FMT_RGBA8_UNORM:  bpp = 4u;  name = "RGBA8_UNORM"; break;
    case NULLARC_NATIVE_RES_FMT_BGRA8_UNORM:  bpp = 4u;  name = "BGRA8_UNORM"; break;
    case NULLARC_NATIVE_RES_FMT_R16_UNORM:    bpp = 2u;  name = "R16_UNORM"; break;
    case NULLARC_NATIVE_RES_FMT_R32_FLOAT:    bpp = 4u;  name = "R32_FLOAT"; break;
    case NULLARC_NATIVE_RES_FMT_RGBA16_FLOAT: bpp = 8u;  name = "RGBA16_FLOAT"; break;
    case NULLARC_NATIVE_RES_FMT_RGBA32_FLOAT: bpp = 16u; name = "RGBA32_FLOAT"; break;
    case NULLARC_NATIVE_RES_FMT_D16_UNORM:    bpp = 2u;  is_depth = 1u; name = "D16_UNORM"; break;
    case NULLARC_NATIVE_RES_FMT_D32_FLOAT:    bpp = 4u;  is_depth = 1u; name = "D32_FLOAT"; break;
    default: return 0;
    }
    if (out_bpp) *out_bpp = bpp;
    if (out_depth) *out_depth = is_depth;
    if (out_name) *out_name = name;
    return 1;
}

/* ---- Handle helpers -------------------------------------------------------------------------------------------- */

nullarc_native_res_handle nullarc_native_res_handle_make(uint32_t index, uint32_t generation)
{
    if (generation == 0u) return 0ull;
    return ((uint64_t)generation << 32) | (uint64_t)(index & RES_INDEX_MASK);
}

uint32_t nullarc_native_res_handle_index(nullarc_native_res_handle handle)
{
    return (uint32_t)(handle & RES_INDEX_MASK);
}

uint32_t nullarc_native_res_handle_generation(nullarc_native_res_handle handle)
{
    return (uint32_t)(handle >> 32);
}

int nullarc_native_res_handle_is_valid(nullarc_native_res_handle handle)
{
    return handle != 0ull && (uint32_t)(handle >> 32) != 0u;
}

nullarc_native_res_status nullarc_native_res_pixel_format_query(uint32_t pixel_format,
                                                            nullarc_native_res_pixel_format_info *out_info)
{
    if (!out_info) return NULLARC_NATIVE_RES_ERR_INVALID;
    memset(out_info, 0, sizeof(*out_info));
    uint32_t bpp = 0u, is_depth = 0u;
    const char *name = NULL;
    if (!format_lookup(pixel_format, &bpp, &is_depth, &name))
        return NULLARC_NATIVE_RES_ERR_INVALID;
    out_info->bytes_per_texel = bpp;
    out_info->is_depth = is_depth;
    out_info->name = name;
    return NULLARC_NATIVE_RES_OK;
}

uint32_t nullarc_native_res_abi_version(void) { return NULLARC_NATIVE_RES_ABI_VERSION; }

const char *nullarc_native_res_status_name(nullarc_native_res_status status)
{
    switch (status) {
    case NULLARC_NATIVE_RES_OK:                  return "OK";
    case NULLARC_NATIVE_RES_ERR_INVALID:         return "INVALID";
    case NULLARC_NATIVE_RES_ERR_NOMEM:           return "NOMEM";
    case NULLARC_NATIVE_RES_ERR_BUSY:            return "BUSY";
    case NULLARC_NATIVE_RES_ERR_OOB:             return "OOB";
    case NULLARC_NATIVE_RES_ERR_OVERFLOW:        return "OVERFLOW";
    case NULLARC_NATIVE_RES_ERR_STALE:           return "STALE";
    case NULLARC_NATIVE_RES_ERR_ALIAS:           return "ALIAS";
    case NULLARC_NATIVE_RES_ERR_ORDER:           return "ORDER";
    case NULLARC_NATIVE_RES_ERR_CAPACITY:        return "CAPACITY";
    case NULLARC_NATIVE_RES_ERR_UNSUPPORTED:     return "UNSUPPORTED";
    case NULLARC_NATIVE_RES_ERR_DEVICE_LOST:     return "DEVICE_LOST";
    case NULLARC_NATIVE_RES_ERR_TRANSPORT:       return "TRANSPORT";
    case NULLARC_NATIVE_RES_ERR_SURFACE:         return "SURFACE";
    default:                                     return "UNKNOWN";
    }
}

const char *nullarc_native_res_kind_name(nullarc_native_res_kind kind)
{
    switch (kind) {
    case NULLARC_NATIVE_RES_KIND_BUFFER:  return "BUFFER";
    case NULLARC_NATIVE_RES_KIND_TEXTURE: return "TEXTURE";
    case NULLARC_NATIVE_RES_KIND_HEAP:    return "HEAP";
    default:                              return "UNKNOWN";
    }
}

const char *nullarc_native_res_state_name(nullarc_native_res_state state)
{
    switch (state) {
    case NULLARC_NATIVE_RES_STATE_FREE:    return "FREE";
    case NULLARC_NATIVE_RES_STATE_LIVE:    return "LIVE";
    case NULLARC_NATIVE_RES_STATE_CLOSING: return "CLOSING";
    default:                               return "UNKNOWN";
    }
}

/* ---- Manager lifecycle ----------------------------------------------------------------------------------------- */

void nullarc_native_res_config_init(nullarc_native_res_config *config,
                                    nullarc_native_res_device_ops device)
{
    if (!config) return;
    memset(config, 0, sizeof(*config));
    config->abi_version = NULLARC_NATIVE_RES_ABI_VERSION;
    config->struct_size = (uint32_t)sizeof(*config);
    config->device = device;
}

static int device_ops_complete(const nullarc_native_res_device_ops *ops)
{
    return ops && ops->bo_alloc && ops->bo_import_iosurface && ops->bo_unref &&
           ops->bo_pin && ops->bo_unpin && ops->va_validate;
}

static int iosurface_ops_valid(const nullarc_native_res_iosurface_ops *ops)
{
    if (!ops) return 0;
    const int has_retain = ops->retain != NULL;
    const int has_release = ops->release != NULL;
    return (has_retain && has_release) || (!has_retain && !has_release);
}

static uint32_t resolve_limit(uint32_t configured, uint32_t defval, uint32_t maxval, int *ok)
{
    if (configured == 0u) configured = defval;
    if (configured == 0u || configured > maxval) *ok = 0;
    return configured;
}

nullarc_native_res_status nullarc_native_res_manager_create(const nullarc_native_res_config *config,
                                                             nullarc_native_res_manager **out_manager)
{
    if (out_manager) *out_manager = NULL;
    if (!config || !out_manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (config->abi_version != NULLARC_NATIVE_RES_ABI_VERSION ||
        config->struct_size != (uint32_t)sizeof(*config) ||
        config->flags != 0u || config->reserved != 0u) {
        return NULLARC_NATIVE_RES_ERR_INVALID;
    }
    if (!device_ops_complete(&config->device)) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!iosurface_ops_valid(&config->iosurface)) return NULLARC_NATIVE_RES_ERR_INVALID;

    int limits_ok = 1;
    uint32_t max_res = resolve_limit(config->max_resources,
                                     NULLARC_NATIVE_RES_DEFAULT_MAX_RESOURCES,
                                     NULLARC_NATIVE_RES_MAX_RESOURCES, &limits_ok);
    uint32_t max_leases = resolve_limit(config->max_leases,
                                        NULLARC_NATIVE_RES_DEFAULT_MAX_LEASES,
                                        NULLARC_NATIVE_RES_MAX_LEASES, &limits_ok);
    uint32_t max_usages = resolve_limit(config->max_usage_entries,
                                        NULLARC_NATIVE_RES_DEFAULT_MAX_USAGES,
                                        NULLARC_NATIVE_RES_MAX_USAGES, &limits_ok);
    uint32_t max_queues = resolve_limit(config->max_queues,
                                        NULLARC_NATIVE_RES_DEFAULT_MAX_QUEUES,
                                        NULLARC_NATIVE_RES_MAX_QUEUES, &limits_ok);
    if (!limits_ok) return NULLARC_NATIVE_RES_ERR_INVALID;

    nullarc_native_res_manager *m = (nullarc_native_res_manager *)calloc(1, sizeof(*m));
    if (!m) return NULLARC_NATIVE_RES_ERR_NOMEM;
    m->max_resources = max_res;
    m->max_leases = max_leases;
    m->max_usage_entries = max_usages;
    m->max_queues = max_queues;
    m->device = config->device;
    m->iosurface = config->iosurface;
    m->notify = config->notify;

    m->resources = (res_slot *)calloc((size_t)max_res, sizeof(res_slot));
    m->leases = (res_lease_slot *)calloc((size_t)max_leases, sizeof(res_lease_slot));
    m->usages = (res_usage_slot *)calloc((size_t)max_usages, sizeof(res_usage_slot));
    m->queues = (res_queue_slot *)calloc((size_t)max_queues, sizeof(res_queue_slot));
    if (!m->resources || !m->leases || !m->usages || !m->queues) {
        free(m->resources);
        free(m->leases);
        free(m->usages);
        free(m->queues);
        free(m);
        return NULLARC_NATIVE_RES_ERR_NOMEM;
    }
    for (uint32_t i = 0; i < max_res; i++) {
        m->resources[i].generation = 1u;
        m->resources[i].state = (uint32_t)NULLARC_NATIVE_RES_STATE_FREE;
    }
    for (uint32_t i = 0; i < max_leases; i++) m->leases[i].generation = 1u;
    *out_manager = m;
    return NULLARC_NATIVE_RES_OK;
}

/* ---- Lookup / range / queue helpers ---------------------------------------------------------------------------- */

static res_slot *res_find_slot(nullarc_native_res_manager *m, nullarc_native_res_handle handle,
                               uint32_t *out_idx)
{
    if (!m || handle == 0ull) return NULL;
    uint32_t gen = nullarc_native_res_handle_generation(handle);
    uint32_t idx = nullarc_native_res_handle_index(handle);
    if (gen == 0u || idx >= m->max_resources) return NULL;
    res_slot *s = &m->resources[idx];
    if (!s->active || s->generation != gen) return NULL;
    if (out_idx) *out_idx = idx;
    return s;
}

static nullarc_native_res_status res_lookup_any(nullarc_native_res_manager *m,
                                                nullarc_native_res_handle handle,
                                                res_slot **out_slot, uint32_t *out_idx)
{
    if (out_slot) *out_slot = NULL;
    if (out_idx) *out_idx = 0u;
    if (!m) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (handle == 0ull || nullarc_native_res_handle_generation(handle) == 0u ||
        nullarc_native_res_handle_index(handle) >= m->max_resources) {
        return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    }
    uint32_t idx = 0u;
    res_slot *s = res_find_slot(m, handle, &idx);
    if (!s) return res_fail(m, NULLARC_NATIVE_RES_ERR_STALE);
    if (out_slot) *out_slot = s;
    if (out_idx) *out_idx = idx;
    return NULLARC_NATIVE_RES_OK;
}

static nullarc_native_res_status res_lookup_kind(nullarc_native_res_manager *m,
                                                 nullarc_native_res_handle handle,
                                                 uint32_t kind,
                                                 res_slot **out_slot, uint32_t *out_idx)
{
    res_slot *s = NULL;
    uint32_t idx = 0u;
    nullarc_native_res_status st = res_lookup_any(m, handle, &s, &idx);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (s->kind != kind) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    if (out_slot) *out_slot = s;
    if (out_idx) *out_idx = idx;
    return NULLARC_NATIVE_RES_OK;
}

static nullarc_native_res_status res_range_check(nullarc_native_res_manager *m,
                                                 uint64_t base_va, uint64_t limit,
                                                 uint64_t offset, uint64_t size,
                                                 nullarc_native_res_byte_range *out_range)
{
    if (out_range) memset(out_range, 0, sizeof(*out_range));
    if (size == 0ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    if (offset > UINT64_MAX - size) return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    if (base_va == 0ull || limit > UINT64_MAX - base_va) return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    if (offset > limit || size > limit - offset) return res_fail(m, NULLARC_NATIVE_RES_ERR_OOB);
    if (out_range) {
        out_range->offset = offset;
        out_range->size = size;
        out_range->gpu_va = base_va + offset;
    }
    return NULLARC_NATIVE_RES_OK;
}

static uint32_t res_alloc_slot_index(const nullarc_native_res_manager *m, int *out_ok)
{
    for (uint32_t i = 0; i < m->max_resources; i++) {
        if (!m->resources[i].active) {
            if (out_ok) *out_ok = 1;
            return i;
        }
    }
    if (out_ok) *out_ok = 0;
    return 0u;
}

static void res_bump_resource_slot(nullarc_native_res_manager *m, uint32_t idx)
{
    res_slot *s = &m->resources[idx];
    uint32_t next_gen = s->generation + 1u;
    if (next_gen == 0u) next_gen = 1u;
    memset(s, 0, sizeof(*s));
    s->active = 0u;
    s->generation = next_gen;
    s->state = (uint32_t)NULLARC_NATIVE_RES_STATE_FREE;
}

static res_queue_slot *res_queue_find(nullarc_native_res_manager *m, uint64_t queue_id)
{
    for (uint32_t i = 0; i < m->max_queues; i++) {
        if (m->queues[i].active && m->queues[i].queue_id == queue_id) return &m->queues[i];
    }
    return NULL;
}

static nullarc_native_res_status res_queue_ensure(nullarc_native_res_manager *m, uint64_t queue_id,
                                                  res_queue_slot **out_queue)
{
    if (out_queue) *out_queue = NULL;
    if (queue_id == 0ull) return NULLARC_NATIVE_RES_ERR_INVALID;
    res_queue_slot *q = res_queue_find(m, queue_id);
    if (q) {
        if (out_queue) *out_queue = q;
        return NULLARC_NATIVE_RES_OK;
    }
    for (uint32_t i = 0; i < m->max_queues; i++) {
        if (!m->queues[i].active) {
            memset(&m->queues[i], 0, sizeof(m->queues[i]));
            m->queues[i].active = 1u;
            m->queues[i].queue_id = queue_id;
            m->stats.active_queues++;
            if (out_queue) *out_queue = &m->queues[i];
            return NULLARC_NATIVE_RES_OK;
        }
    }
    return NULLARC_NATIVE_RES_ERR_CAPACITY;
}

/* ---- BO / surface helpers -------------------------------------------------------------------------------------- */

static void res_safe_unref(nullarc_native_res_manager *m, uint64_t bo_handle)
{
    if (!m || bo_handle == 0ull) return;
    nvmtl_native_status st = m->device.bo_unref(m->device.ctx, bo_handle);
    if (st != NVMTL_NATIVE_OK) m->stats.bo_release_errors++;
}

static nullarc_native_res_status res_alloc_bo(nullarc_native_res_manager *m, uint64_t size,
                                              uint64_t align, uint32_t flags,
                                              uint64_t *out_bo, nvmtl_native_bo_info *out_info)
{
    if (out_bo) *out_bo = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!m || !out_bo || !out_info) return NULLARC_NATIVE_RES_ERR_INVALID;
    uint64_t bo = 0ull;
    nvmtl_native_bo_info info;
    memset(&info, 0, sizeof(info));
    nvmtl_native_status nst = m->device.bo_alloc(m->device.ctx, size, align, flags, &bo, &info);
    if (nst != NVMTL_NATIVE_OK) return res_fail(m, map_native_status(nst));
    if (bo == 0ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_TRANSPORT);
    if (info.size < size || info.gpu_va == 0ull || !u64_is_pow2(info.alignment) ||
        info.alignment < RES_PAGE_ALIGN || (info.gpu_va & (info.alignment - 1ull)) != 0ull ||
        (((flags & NVMTL_NATIVE_BO_CPU_MAPPED) != 0u) && info.cpu_ptr == NULL)) {
        res_safe_unref(m, bo);
        return res_fail(m, NULLARC_NATIVE_RES_ERR_TRANSPORT);
    }
    nst = m->device.va_validate(m->device.ctx, info.gpu_va, info.size, info.alignment);
    if (nst != NVMTL_NATIVE_OK) {
        res_safe_unref(m, bo);
        return res_fail(m, map_native_status(nst));
    }
    *out_bo = bo;
    *out_info = info;
    return NULLARC_NATIVE_RES_OK;
}

static nullarc_native_res_status res_import_bo(nullarc_native_res_manager *m, uint32_t surface_id,
                                               uint64_t size, uint64_t align, uint32_t flags,
                                               uint64_t *out_bo, nvmtl_native_bo_info *out_info)
{
    if (out_bo) *out_bo = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!m || !out_bo || !out_info) return NULLARC_NATIVE_RES_ERR_INVALID;
    uint64_t bo = 0ull;
    nvmtl_native_bo_info info;
    memset(&info, 0, sizeof(info));
    /* The existing device/BO interface owns the IOSURFACE flag: callers never pass it. */
    nvmtl_native_status nst = m->device.bo_import_iosurface(m->device.ctx, surface_id, size, align,
                                                            flags, &bo, &info);
    if (nst != NVMTL_NATIVE_OK) return res_fail(m, map_native_status(nst));
    if (bo == 0ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_TRANSPORT);
    if (info.size < size || info.gpu_va == 0ull || !u64_is_pow2(info.alignment) ||
        info.alignment < RES_PAGE_ALIGN || (info.gpu_va & (info.alignment - 1ull)) != 0ull ||
        info.cpu_ptr != NULL || (info.surface_id != 0u && info.surface_id != surface_id)) {
        res_safe_unref(m, bo);
        return res_fail(m, NULLARC_NATIVE_RES_ERR_TRANSPORT);
    }
    nst = m->device.va_validate(m->device.ctx, info.gpu_va, info.size, info.alignment);
    if (nst != NVMTL_NATIVE_OK) {
        res_safe_unref(m, bo);
        return res_fail(m, map_native_status(nst));
    }
    *out_bo = bo;
    *out_info = info;
    return NULLARC_NATIVE_RES_OK;
}

/* Releases an owned (non-heap-suballocated) BO and, for imports, the caller surface reference
 * strictly after the BO has been successfully released. Returns 1 when the BO was released. */
static int res_release_owned_bo(nullarc_native_res_manager *m, res_slot *s)
{
    int released = 0;
    if (s->bo_handle != 0ull) {
        nvmtl_native_status nst = m->device.bo_unref(m->device.ctx, s->bo_handle);
        if (nst == NVMTL_NATIVE_OK) released = 1;
        else m->stats.bo_release_errors++;
        s->bo_handle = 0ull;
    }
    if (s->imported) {
        if (released) {
            if (s->surface_ref_held && m->iosurface.release) {
                s->surface_ref_held = 0u;
                m->iosurface.release(m->iosurface.ctx, s->surface_id, s->plane);
                m->stats.iosurface_releases++;
            } else if (s->surface_ref_held) {
                s->surface_ref_held = 0u;
                m->stats.iosurface_release_skipped++;
            }
        } else if (s->surface_ref_held) {
            /* Fail-closed boundary: never tell the caller its surface pages may be freed
             * while the driver BO could not be released. */
            m->stats.iosurface_release_skipped++;
        }
    }
    return released;
}

/* ---- Descriptor validation helpers ----------------------------------------------------------------------------- */

static int validate_flags_standalone(uint32_t flags)
{
    const uint32_t allowed = NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_TILED | NVMTL_NATIVE_BO_VRAM;
    return (flags & ~allowed) == 0u;
}

static int validate_flags_heap(uint32_t flags)
{
    return (flags & ~((uint32_t)NVMTL_NATIVE_BO_TILED)) == 0u;
}

static nullarc_native_res_status plan_buffer(nullarc_native_res_manager *m,
                                             const nullarc_native_res_buffer_desc *desc,
                                             int heap_mode, uint64_t *out_align)
{
    if (!desc) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->reserved != 0u) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->size == 0ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->size > NULLARC_NATIVE_RES_MAX_BO_BYTES)
        return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    if (heap_mode ? !validate_flags_heap(desc->flags) : !validate_flags_standalone(desc->flags))
        return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    const int tiled = (desc->flags & NVMTL_NATIVE_BO_TILED) != 0u;
    uint64_t align = desc->alignment;
    if (heap_mode) {
        if (align == 0ull) align = tiled ? 65536ull : (uint64_t)NVMTL_HEAP_MIN_ALIGN;
        if (!u64_is_pow2(align) || align < NVMTL_HEAP_MIN_ALIGN || align > NVMTL_HEAP_MAX_ALIGN)
            return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
        if (tiled && align < 65536ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    } else {
        if (align == 0ull) align = tiled ? 65536ull : RES_PAGE_ALIGN;
        if (!u64_is_pow2(align) || align < RES_PAGE_ALIGN || align > (1ull << 32))
            return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
        if (tiled && align < 65536ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    }
    if (desc->size > UINT64_MAX - (align - 1ull)) return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    uint64_t aligned = (desc->size + (align - 1ull)) & ~(align - 1ull);
    if (aligned == 0ull || aligned > NULLARC_NATIVE_RES_MAX_BO_BYTES)
        return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    if (out_align) *out_align = align;
    return NULLARC_NATIVE_RES_OK;
}

static nullarc_native_res_status plan_texture(nullarc_native_res_manager *m,
                                              const nullarc_native_res_texture_desc *desc,
                                              int heap_mode, res_mip_layout *out_mips,
                                              uint64_t *out_total, uint64_t *out_align)
{
    if (out_mips) memset(out_mips, 0, RES_MAX_MIPS * sizeof(res_mip_layout));
    if (out_total) *out_total = 0ull;
    if (out_align) *out_align = 0ull;
    if (!desc) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->reserved != 0u) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->width == 0u || desc->height == 0u ||
        desc->width > NULLARC_NATIVE_RES_TEXTURE_MAX_DIM ||
        desc->height > NULLARC_NATIVE_RES_TEXTURE_MAX_DIM)
        return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    if (heap_mode ? !validate_flags_heap(desc->flags) : !validate_flags_standalone(desc->flags))
        return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);

    uint64_t depth = desc->depth ? (uint64_t)desc->depth : 1ull;
    uint64_t layers = desc->array_layers ? (uint64_t)desc->array_layers : 1ull;
    uint64_t mip_levels = desc->mip_levels ? (uint64_t)desc->mip_levels : 1ull;
    if (depth > NULLARC_NATIVE_RES_TEXTURE_MAX_DEPTH ||
        layers > NULLARC_NATIVE_RES_TEXTURE_MAX_LAYERS ||
        mip_levels > NULLARC_NATIVE_RES_TEXTURE_MAX_MIPS)
        return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    uint32_t max_dim = desc->width > desc->height ? desc->width : desc->height;
    uint32_t max_levels = 1u;
    while (max_dim > 1u) {
        max_dim >>= 1u;
        max_levels++;
    }
    if (mip_levels > (uint64_t)max_levels) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);

    uint32_t bpp = 0u, is_depth = 0u;
    if (!format_lookup(desc->pixel_format, &bpp, &is_depth, NULL))
        return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    (void)is_depth;

    const int tiled = (desc->flags & NVMTL_NATIVE_BO_TILED) != 0u;
    uint64_t align = desc->alignment;
    if (heap_mode) {
        if (align == 0ull) align = tiled ? 65536ull : (uint64_t)NVMTL_HEAP_MIN_ALIGN;
        if (!u64_is_pow2(align) || align < NVMTL_HEAP_MIN_ALIGN || align > NVMTL_HEAP_MAX_ALIGN)
            return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
        if (tiled && align < 65536ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    } else {
        if (align == 0ull) align = tiled ? 65536ull : RES_PAGE_ALIGN;
        if (!u64_is_pow2(align) || align < RES_PAGE_ALIGN || align > (1ull << 32))
            return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
        if (tiled && align < 65536ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_INVALID);
    }

    uint64_t total = 0ull;
    for (uint32_t l = 0; l < (uint32_t)mip_levels; l++) {
        uint32_t lw = (desc->width >> l) ? (desc->width >> l) : 1u;
        uint32_t lh = (desc->height >> l) ? (desc->height >> l) : 1u;
        uint64_t shifted_d = depth >> l;
        uint32_t ld = shifted_d ? (uint32_t)shifted_d : 1u;
        uint64_t row_bytes = (uint64_t)lw * (uint64_t)bpp;
        if (row_bytes > UINT64_MAX - ((uint64_t)NULLARC_NATIVE_RES_TEXTURE_ROW_ALIGN - 1ull))
            return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
        uint64_t row_pitch = (row_bytes + ((uint64_t)NULLARC_NATIVE_RES_TEXTURE_ROW_ALIGN - 1ull)) &
                             ~((uint64_t)NULLARC_NATIVE_RES_TEXTURE_ROW_ALIGN - 1ull);
        if (row_pitch == 0ull || (uint64_t)lh > UINT64_MAX / row_pitch)
            return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
        uint64_t slice_size = row_pitch * (uint64_t)lh;
        if (slice_size == 0ull || (uint64_t)ld > UINT64_MAX / slice_size)
            return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
        uint64_t layer_stride = slice_size * (uint64_t)ld;
        if (layer_stride == 0ull || layers > UINT64_MAX / layer_stride)
            return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
        uint64_t level_size = layer_stride * layers;
        if (total > UINT64_MAX - level_size)
            return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
        if (level_size > NULLARC_NATIVE_RES_MAX_BO_BYTES ||
            total > NULLARC_NATIVE_RES_MAX_BO_BYTES - level_size)
            return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
        out_mips[l].offset = total;
        out_mips[l].layer_stride = layer_stride;
        out_mips[l].slice_size = slice_size;
        out_mips[l].row_pitch = row_pitch;
        out_mips[l].width = lw;
        out_mips[l].height = lh;
        out_mips[l].depth = ld;
        total += level_size;
    }
    if (total == 0ull) return res_fail(m, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    if (out_total) *out_total = total;
    if (out_align) *out_align = align;
    return NULLARC_NATIVE_RES_OK;
}

/* ---- Normal reclaim path --------------------------------------------------------------------------------------- */

static void res_fill_event(nullarc_native_res_reclaim_event *ev,
                           nullarc_native_res_handle handle, uint32_t kind,
                           nullarc_native_res_reclaim_kind reclaim_kind,
                           uint64_t queue_id, uint64_t seq,
                           uint32_t terminal_state, uint32_t terminal_reason)
{
    memset(ev, 0, sizeof(*ev));
    ev->abi_version = NULLARC_NATIVE_RES_ABI_VERSION;
    ev->struct_size = (uint32_t)sizeof(*ev);
    ev->handle = handle;
    ev->kind = (nullarc_native_res_kind)kind;
    ev->reclaim_kind = reclaim_kind;
    ev->terminal_state = terminal_state;
    ev->queue_id = queue_id;
    ev->seq = seq;
    ev->terminal_reason = terminal_reason;
}

static void res_emit_reclaim(nullarc_native_res_manager *m,
                             const nullarc_native_res_reclaim_event *ev)
{
    m->stats.reclaim_notifications++;
    if (ev->reclaim_kind == NULLARC_NATIVE_RES_RECLAIM_DEFERRED) m->stats.deferred_reclaims++;
    if (m->notify.on_reclaimed) m->notify.on_reclaimed(m->notify.ctx, ev);
}

/* Frees a heap sub-allocation owned by `s`. Returns 1 on success; sets *out_deferred when the
 * existing nvmtl_heap parked the range in its EOP-fence deferred queue. */
static int res_release_heap_child(nullarc_native_res_manager *m, res_slot *s,
                                  int *out_deferred, uint64_t *out_fence)
{
    if (out_deferred) *out_deferred = 0;
    if (out_fence) *out_fence = 0ull;
    if (!m || !s) return 0;
    if (s->heap_slot >= m->max_resources) {
        m->stats.heap_free_errors++;
        return 0;
    }
    res_slot *parent = &m->resources[s->heap_slot];
    if (!parent->active || parent->kind != (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP || !parent->heap) {
        m->stats.heap_free_errors++;
        return 0;
    }
    uint64_t last_fence = 0ull;
    nvmtl_heap_alloc_info ainfo;
    memset(&ainfo, 0, sizeof(ainfo));
    if (nvmtl_heap_lookup(parent->heap, s->heap_alloc_id, &ainfo) == NVMTL_HEAP_OK)
        last_fence = ainfo.last_used_fence;
    nvmtl_heap_status hst = nvmtl_heap_free(parent->heap, s->heap_alloc_id);
    if (hst != NVMTL_HEAP_OK) {
        m->stats.heap_free_errors++;
        return 0;
    }
    if (last_fence > parent->heap->completed_fence) {
        if (out_deferred) *out_deferred = 1;
        if (out_fence) *out_fence = last_fence;
    }
    if (parent->heap_child_count > 0u) parent->heap_child_count--;
    return 1;
}

static void res_try_reclaim(nullarc_native_res_manager *m, uint32_t idx,
                            nullarc_native_res_reclaim_kind trigger_kind,
                            uint64_t queue_id, uint64_t seq,
                            uint32_t terminal_state, uint32_t terminal_reason)
{
    if (!m || idx >= m->max_resources) return;
    res_slot *s = &m->resources[idx];
    if (!s->active) return;
    if (s->user_refs != 0u || s->lease_count != 0u || s->in_flight_count != 0u) return;

    const nullarc_native_res_handle handle =
        nullarc_native_res_handle_make(idx, s->generation);
    const uint32_t kind = s->kind;

    if (kind == (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP) {
        if (s->heap_child_count != 0u) return;
        if (!s->heap) {
            /* Should not happen, but fail closed without losing the BO. */
            res_safe_unref(m, s->bo_handle);
            s->bo_handle = 0ull;
            m->stats.heaps_reclaimed++;
            if (m->stats.active_heaps > 0u) m->stats.active_heaps--;
            if (m->stats.active_resources > 0u) m->stats.active_resources--;
            nullarc_native_res_reclaim_event ev;
            res_fill_event(&ev, handle, kind, trigger_kind, queue_id, seq,
                           terminal_state, terminal_reason);
            res_bump_resource_slot(m, idx);
            res_emit_reclaim(m, &ev);
            return;
        }
        nvmtl_heap_stats hst;
        memset(&hst, 0, sizeof(hst));
        nvmtl_heap_get_stats(s->heap, &hst);
        if (hst.live_alloc_count != 0u || hst.deferred_count != 0u) return;
        if (nvmtl_heap_validate(s->heap) != NVMTL_HEAP_OK) {
            m->stats.heap_free_errors++;
            return;
        }
        if (s->bo_handle != 0ull) res_safe_unref(m, s->bo_handle);
        s->bo_handle = 0ull;
        free(s->heap);
        s->heap = NULL;
        m->stats.heaps_reclaimed++;
        if (m->stats.active_heaps > 0u) m->stats.active_heaps--;
        if (m->stats.active_resources > 0u) m->stats.active_resources--;
        nullarc_native_res_reclaim_event ev;
        res_fill_event(&ev, handle, kind, trigger_kind, queue_id, seq,
                       terminal_state, terminal_reason);
        res_bump_resource_slot(m, idx);
        res_emit_reclaim(m, &ev);
        return;
    }

    /* BUFFER or TEXTURE */
    nullarc_native_res_reclaim_event ev;
    res_fill_event(&ev, handle, kind, trigger_kind, queue_id, seq,
                   terminal_state, terminal_reason);

    uint32_t parent_idx = 0u;
    int has_parent = 0;
    if ((s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER ||
         s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_TEXTURE) &&
        s->heap_handle != 0ull) {
        /* heap-backed sub-allocation */
        int deferred = 0;
        uint64_t fence = 0ull;
        if (s->heap_slot < m->max_resources) {
            res_slot *parent = &m->resources[s->heap_slot];
            if (parent->active && parent->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP &&
                parent->heap) {
                parent_idx = s->heap_slot;
                has_parent = 1;
            }
        }
        if (!res_release_heap_child(m, s, &deferred, &fence)) {
            /* Keep the still-live sub-allocation/closure until a later retry or destroy. */
            return;
        }
        if (deferred) {
            ev.reclaim_kind = NULLARC_NATIVE_RES_RECLAIM_DEFERRED;
            if (ev.queue_id == 0ull && has_parent) {
                res_slot *parent = &m->resources[parent_idx];
                ev.queue_id = parent->owner_queue_id;
                ev.seq = fence;
            }
        }
        m->stats.heap_suballocs_reclaimed++;
        if (s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER) m->stats.buffers_reclaimed++;
        else m->stats.textures_reclaimed++;
    } else {
        (void)res_release_owned_bo(m, s);
        if (s->imported) {
            if (m->stats.active_imports > 0u) m->stats.active_imports--;
        }
        if (s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER) m->stats.buffers_reclaimed++;
        else m->stats.textures_reclaimed++;
    }

    if (m->stats.active_resources > 0u) m->stats.active_resources--;
    res_bump_resource_slot(m, idx);
    res_emit_reclaim(m, &ev);

    if (has_parent) {
        res_try_reclaim(m, parent_idx, trigger_kind, queue_id, seq,
                        terminal_state, terminal_reason);
    }
}

/* ---- Creation: Buffer ------------------------------------------------------------------------------------------- */

nullarc_native_res_status nullarc_native_res_buffer_create(nullarc_native_res_manager *manager,
                                                           const nullarc_native_res_buffer_desc *desc,
                                                           nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    uint64_t align = 0ull;
    nullarc_native_res_status st = plan_buffer(manager, desc, 0, &align);
    if (st != NULLARC_NATIVE_RES_OK) return st;

    int have_slot = 0;
    uint32_t idx = res_alloc_slot_index(manager, &have_slot);
    if (!have_slot) return res_fail(manager, NULLARC_NATIVE_RES_ERR_CAPACITY);

    uint64_t bo_handle = 0ull;
    nvmtl_native_bo_info info;
    st = res_alloc_bo(manager, desc->size, align, desc->flags, &bo_handle, &info);
    if (st != NULLARC_NATIVE_RES_OK) return st;

    res_slot *s = &manager->resources[idx];
    const uint32_t gen = s->generation ? s->generation : 1u;
    memset(s, 0, sizeof(*s));
    s->active = 1u;
    s->generation = gen;
    s->kind = (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER;
    s->state = (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE;
    s->user_refs = 1u;
    s->flags = desc->flags;
    s->gpu_va = info.gpu_va;
    s->size_bytes = desc->size;
    s->backing_size = info.size;
    s->alignment = info.alignment;
    s->bo_handle = bo_handle;
    s->cpu_ptr = info.cpu_ptr;

    manager->stats.buffers_created++;
    manager->stats.active_resources++;
    *out_handle = nullarc_native_res_handle_make(idx, gen);
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_buffer_import_iosurface(
    nullarc_native_res_manager *manager,
    const nullarc_native_res_iosurface_desc *desc,
    nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (!manager->iosurface.retain || !manager->iosurface.release)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_UNSUPPORTED);
    if (desc->reserved != 0u || desc->surface_id == 0u || desc->plane != 0u)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->size == 0ull) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->size > NULLARC_NATIVE_RES_MAX_BO_BYTES)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    const uint32_t allowed_flags = NVMTL_NATIVE_BO_TILED | NVMTL_NATIVE_BO_VRAM;
    if ((desc->flags & ~allowed_flags) != 0u)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    const int tiled = (desc->flags & NVMTL_NATIVE_BO_TILED) != 0u;
    uint64_t align = desc->alignment;
    if (align == 0ull) align = tiled ? 65536ull : RES_PAGE_ALIGN;
    if (!u64_is_pow2(align) || align < RES_PAGE_ALIGN || align > (1ull << 32))
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (tiled && align < 65536ull) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->size > UINT64_MAX - (align - 1ull))
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    uint64_t aligned = (desc->size + (align - 1ull)) & ~(align - 1ull);
    if (aligned == 0ull || aligned > NULLARC_NATIVE_RES_MAX_BO_BYTES)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);

    int have_slot = 0;
    uint32_t idx = res_alloc_slot_index(manager, &have_slot);
    if (!have_slot) return res_fail(manager, NULLARC_NATIVE_RES_ERR_CAPACITY);

    uint64_t bo_handle = 0ull;
    nvmtl_native_bo_info info;
    nullarc_native_res_status st = res_import_bo(manager, desc->surface_id, desc->size, align,
                                                 desc->flags, &bo_handle, &info);
    if (st != NULLARC_NATIVE_RES_OK) return st;

    if (manager->iosurface.retain(manager->iosurface.ctx, desc->surface_id, desc->plane) != 0) {
        manager->stats.surface_retain_failures++;
        res_safe_unref(manager, bo_handle);
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_SURFACE);
    }

    res_slot *s = &manager->resources[idx];
    const uint32_t gen = s->generation ? s->generation : 1u;
    memset(s, 0, sizeof(*s));
    s->active = 1u;
    s->generation = gen;
    s->kind = (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER;
    s->state = (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE;
    s->user_refs = 1u;
    s->flags = desc->flags;
    s->imported = 1u;
    s->surface_ref_held = 1u;
    s->surface_id = desc->surface_id;
    s->plane = desc->plane;
    s->gpu_va = info.gpu_va;
    s->size_bytes = desc->size;
    s->backing_size = info.size;
    s->alignment = info.alignment;
    s->bo_handle = bo_handle;
    s->cpu_ptr = NULL;

    manager->stats.buffers_created++;
    manager->stats.iosurface_imports++;
    manager->stats.active_imports++;
    manager->stats.active_resources++;
    *out_handle = nullarc_native_res_handle_make(idx, gen);
    return NULLARC_NATIVE_RES_OK;
}

/* ---- Creation: Texture ----------------------------------------------------------------------------------------- */

static nullarc_native_res_status texture_create_common(nullarc_native_res_manager *manager,
                                                      const nullarc_native_res_texture_desc *desc,
                                                      int imported, uint32_t surface_id,
                                                      uint32_t plane,
                                                      nullarc_native_res_handle *out_handle)
{
    if (imported) {
        if (!manager->iosurface.retain || !manager->iosurface.release)
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_UNSUPPORTED);
        if (surface_id == 0u || plane != 0u)
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    }
    res_mip_layout mips[RES_MAX_MIPS];
    uint64_t total = 0ull, align = 0ull;
    nullarc_native_res_status st = plan_texture(manager, desc, 0, mips, &total, &align);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (imported) {
        if ((desc->flags & (NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_TILED)) != 0u ||
            (desc->flags & ~((uint32_t)NVMTL_NATIVE_BO_VRAM)) != 0u)
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    }

    int have_slot = 0;
    uint32_t idx = res_alloc_slot_index(manager, &have_slot);
    if (!have_slot) return res_fail(manager, NULLARC_NATIVE_RES_ERR_CAPACITY);

    uint64_t bo_handle = 0ull;
    nvmtl_native_bo_info info;
    if (imported) {
        st = res_import_bo(manager, surface_id, total, align, desc->flags, &bo_handle, &info);
    } else {
        st = res_alloc_bo(manager, total, align, desc->flags, &bo_handle, &info);
    }
    if (st != NULLARC_NATIVE_RES_OK) return st;

    if (imported) {
        if (manager->iosurface.retain(manager->iosurface.ctx, surface_id, plane) != 0) {
            manager->stats.surface_retain_failures++;
            res_safe_unref(manager, bo_handle);
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_SURFACE);
        }
    }

    uint32_t bpp = 0u, is_depth = 0u;
    (void)format_lookup(desc->pixel_format, &bpp, &is_depth, NULL);
    const uint32_t depth = desc->depth ? desc->depth : 1u;
    const uint32_t layers = desc->array_layers ? desc->array_layers : 1u;
    const uint32_t levels = desc->mip_levels ? desc->mip_levels : 1u;

    res_slot *s = &manager->resources[idx];
    const uint32_t gen = s->generation ? s->generation : 1u;
    memset(s, 0, sizeof(*s));
    s->active = 1u;
    s->generation = gen;
    s->kind = (uint32_t)NULLARC_NATIVE_RES_KIND_TEXTURE;
    s->state = (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE;
    s->user_refs = 1u;
    s->flags = desc->flags;
    if (imported) {
        s->imported = 1u;
        s->surface_ref_held = 1u;
        s->surface_id = surface_id;
        s->plane = plane;
    }
    s->gpu_va = info.gpu_va;
    s->size_bytes = total;
    s->backing_size = info.size;
    s->alignment = info.alignment;
    s->bo_handle = bo_handle;
    s->cpu_ptr = info.cpu_ptr;
    s->tex_width = desc->width;
    s->tex_height = desc->height;
    s->tex_depth = depth;
    s->tex_layers = layers;
    s->tex_mips = levels;
    s->tex_format = desc->pixel_format;
    s->tex_bpp = bpp;
    memcpy(s->mips, mips, (size_t)levels * sizeof(res_mip_layout));

    manager->stats.textures_created++;
    if (imported) {
        manager->stats.iosurface_imports++;
        manager->stats.active_imports++;
    }
    manager->stats.active_resources++;
    *out_handle = nullarc_native_res_handle_make(idx, gen);
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_texture_create(nullarc_native_res_manager *manager,
                                                            const nullarc_native_res_texture_desc *desc,
                                                            nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    return texture_create_common(manager, desc, 0, 0u, 0u, out_handle);
}

nullarc_native_res_status nullarc_native_res_texture_import_iosurface(
    nullarc_native_res_manager *manager,
    const nullarc_native_res_texture_desc *desc,
    uint32_t surface_id, uint32_t plane,
    nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    return texture_create_common(manager, desc, 1, surface_id, plane, out_handle);
}

/* ---- Creation: Heap & heap sub-allocations --------------------------------------------------------------------- */

nullarc_native_res_status nullarc_native_res_heap_create(nullarc_native_res_manager *manager,
                                                         const nullarc_native_res_heap_desc *desc,
                                                         nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->reserved != 0u) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->size_bytes == 0ull || (desc->size_bytes & (NULLARC_NATIVE_RES_HEAP_GRANULE - 1ull)) != 0ull)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->size_bytes > NULLARC_NATIVE_RES_MAX_BO_BYTES)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    if (!validate_flags_standalone(desc->flags))
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->owner_queue_id == 0ull) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->type != NVMTL_HEAP_TYPE_AUTOMATIC && desc->type != NVMTL_HEAP_TYPE_PLACEMENT)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    const int tiled = (desc->flags & NVMTL_NATIVE_BO_TILED) != 0u;
    uint64_t align = desc->alignment;
    if (align == 0ull) align = tiled ? 65536ull : RES_PAGE_ALIGN;
    if (!u64_is_pow2(align) || align < RES_PAGE_ALIGN || align > (1ull << 32))
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (tiled && align < 65536ull) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (desc->size_bytes > UINT64_MAX - (align - 1ull))
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    uint64_t aligned = (desc->size_bytes + (align - 1ull)) & ~(align - 1ull);
    if (aligned == 0ull || aligned > NULLARC_NATIVE_RES_MAX_BO_BYTES)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);

    int have_slot = 0;
    uint32_t idx = res_alloc_slot_index(manager, &have_slot);
    if (!have_slot) return res_fail(manager, NULLARC_NATIVE_RES_ERR_CAPACITY);

    uint64_t bo_handle = 0ull;
    nvmtl_native_bo_info info;
    nullarc_native_res_status st = res_alloc_bo(manager, desc->size_bytes, align, desc->flags,
                                                &bo_handle, &info);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if ((info.gpu_va & (NULLARC_NATIVE_RES_HEAP_GRANULE - 1ull)) != 0ull) {
        res_safe_unref(manager, bo_handle);
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_TRANSPORT);
    }

    nvmtl_heap *heap = (nvmtl_heap *)calloc(1, sizeof(*heap));
    if (!heap) {
        res_safe_unref(manager, bo_handle);
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_NOMEM);
    }
    nvmtl_heap_status hst = nvmtl_heap_init(heap, info.gpu_va, desc->size_bytes, desc->type);
    if (hst != NVMTL_HEAP_OK) {
        free(heap);
        res_safe_unref(manager, bo_handle);
        return res_fail(manager, map_heap_status(hst));
    }
    res_queue_slot *q = NULL;
    st = res_queue_ensure(manager, desc->owner_queue_id, &q);
    if (st != NULLARC_NATIVE_RES_OK) {
        free(heap);
        res_safe_unref(manager, bo_handle);
        return res_fail(manager, st);
    }

    res_slot *s = &manager->resources[idx];
    const uint32_t gen = s->generation ? s->generation : 1u;
    memset(s, 0, sizeof(*s));
    s->active = 1u;
    s->generation = gen;
    s->kind = (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP;
    s->state = (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE;
    s->user_refs = 1u;
    s->flags = desc->flags;
    s->gpu_va = info.gpu_va;
    s->size_bytes = desc->size_bytes;
    s->backing_size = info.size;
    s->alignment = info.alignment;
    s->bo_handle = bo_handle;
    s->heap = heap;
    s->heap_type = (uint32_t)desc->type;
    s->owner_queue_id = desc->owner_queue_id;
    s->cpu_ptr = info.cpu_ptr;

    manager->stats.heaps_created++;
    manager->stats.active_heaps++;
    manager->stats.active_resources++;
    *out_handle = nullarc_native_res_handle_make(idx, gen);
    return NULLARC_NATIVE_RES_OK;
}

static nullarc_native_res_status heap_suballoc_common(nullarc_native_res_manager *manager,
                                                      nullarc_native_res_handle heap_handle,
                                                      int placement, uint64_t offset,
                                                      uint32_t kind,
                                                      const nullarc_native_res_buffer_desc *bdesc,
                                                      const nullarc_native_res_texture_desc *tdesc,
                                                      nvmtl_heap_hazard_mode hazard,
                                                      nullarc_native_res_handle *out_handle)
{
    res_slot *heap_slot = NULL;
    uint32_t heap_idx = 0u;
    nullarc_native_res_status st = res_lookup_kind(manager, heap_handle,
                                                   (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP,
                                                   &heap_slot, &heap_idx);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (heap_slot->state != (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE || !heap_slot->heap)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    if (hazard != NVMTL_HEAP_HAZARD_TRACKED && hazard != NVMTL_HEAP_HAZARD_UNTRACKED)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);

    res_mip_layout mips[RES_MAX_MIPS];
    memset(mips, 0, sizeof(mips));
    uint64_t size_bytes = 0ull, align = 0ull;
    uint32_t flags = 0u;
    uint32_t bpp = 0u, tex_depth = 0u, tex_layers = 0u, tex_levels = 0u, tex_format = 0u;
    if (kind == (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER) {
        if (!bdesc) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
        st = plan_buffer(manager, bdesc, 1, &align);
        if (st != NULLARC_NATIVE_RES_OK) return st;
        size_bytes = bdesc->size;
        flags = bdesc->flags;
    } else {
        if (!tdesc) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
        uint64_t total = 0ull;
        st = plan_texture(manager, tdesc, 1, mips, &total, &align);
        if (st != NULLARC_NATIVE_RES_OK) return st;
        size_bytes = total;
        flags = tdesc->flags;
        (void)format_lookup(tdesc->pixel_format, &bpp, NULL, NULL);
        tex_depth = tdesc->depth ? tdesc->depth : 1u;
        tex_layers = tdesc->array_layers ? tdesc->array_layers : 1u;
        tex_levels = tdesc->mip_levels ? tdesc->mip_levels : 1u;
        tex_format = tdesc->pixel_format;
    }

    uint64_t fence = 0ull;
    if (placement) {
        res_queue_slot *q = res_queue_find(manager, heap_slot->owner_queue_id);
        if (!q) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
        if (q->max_seq_seen == UINT64_MAX)
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
        fence = q->max_seq_seen + 1ull;
        if (offset > heap_slot->size_bytes)
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    }

    int have_slot = 0;
    uint32_t idx = res_alloc_slot_index(manager, &have_slot);
    if (!have_slot) return res_fail(manager, NULLARC_NATIVE_RES_ERR_CAPACITY);

    nvmtl_heap_alloc_info ainfo;
    memset(&ainfo, 0, sizeof(ainfo));
    nvmtl_heap_status hst;
    if (placement) {
        hst = nvmtl_heap_alloc_placement(heap_slot->heap, offset, size_bytes,
                                         (uint32_t)align, hazard, fence, &ainfo);
    } else {
        hst = nvmtl_heap_alloc(heap_slot->heap, size_bytes, (uint32_t)align, hazard, 0ull,
                               &ainfo);
    }
    if (hst != NVMTL_HEAP_OK) return res_fail(manager, map_heap_status(hst));
    if (ainfo.id == 0u || ainfo.offset > heap_slot->size_bytes ||
        ainfo.size > heap_slot->size_bytes - ainfo.offset ||
        ainfo.va != heap_slot->gpu_va + ainfo.offset) {
        (void)nvmtl_heap_free(heap_slot->heap, ainfo.id);
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    }

    res_slot *s = &manager->resources[idx];
    const uint32_t gen = s->generation ? s->generation : 1u;
    memset(s, 0, sizeof(*s));
    s->active = 1u;
    s->generation = gen;
    s->kind = kind;
    s->state = (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE;
    s->user_refs = 1u;
    s->flags = flags;
    s->hazard = (uint32_t)hazard;
    s->heap_alloc_id = ainfo.id;
    s->heap_slot = heap_idx;
    s->gpu_va = ainfo.va;
    s->size_bytes = size_bytes;
    s->backing_size = heap_slot->backing_size;
    s->alignment = align;
    s->bo_handle = heap_slot->bo_handle; /* copy for pin/unpin; parent outlives the child */
    s->heap_handle = heap_handle;
    s->heap_offset = ainfo.offset;
    s->owner_queue_id = heap_slot->owner_queue_id;
    if (heap_slot->cpu_ptr && ainfo.offset <= heap_slot->backing_size)
        s->cpu_ptr = (uint8_t *)heap_slot->cpu_ptr + ainfo.offset;
    if (kind == (uint32_t)NULLARC_NATIVE_RES_KIND_TEXTURE) {
        s->tex_width = tdesc->width;
        s->tex_height = tdesc->height;
        s->tex_depth = tex_depth;
        s->tex_layers = tex_layers;
        s->tex_mips = tex_levels;
        s->tex_format = tex_format;
        s->tex_bpp = bpp;
        memcpy(s->mips, mips, (size_t)tex_levels * sizeof(res_mip_layout));
    }
    heap_slot->heap_child_count++;

    manager->stats.heap_suballocs_created++;
    if (kind == (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER) manager->stats.buffers_created++;
    else manager->stats.textures_created++;
    manager->stats.active_resources++;
    *out_handle = nullarc_native_res_handle_make(idx, gen);
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_heap_alloc_buffer(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap,
    const nullarc_native_res_buffer_desc *desc, nvmtl_heap_hazard_mode hazard,
    nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    return heap_suballoc_common(manager, heap, 0, 0ull,
                                (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER,
                                desc, NULL, hazard, out_handle);
}

nullarc_native_res_status nullarc_native_res_heap_place_buffer(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap, uint64_t offset,
    const nullarc_native_res_buffer_desc *desc, nvmtl_heap_hazard_mode hazard,
    nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    return heap_suballoc_common(manager, heap, 1, offset,
                                (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER,
                                desc, NULL, hazard, out_handle);
}

nullarc_native_res_status nullarc_native_res_heap_alloc_texture(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap,
    const nullarc_native_res_texture_desc *desc, nvmtl_heap_hazard_mode hazard,
    nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    return heap_suballoc_common(manager, heap, 0, 0ull,
                                (uint32_t)NULLARC_NATIVE_RES_KIND_TEXTURE,
                                NULL, desc, hazard, out_handle);
}

nullarc_native_res_status nullarc_native_res_heap_place_texture(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap, uint64_t offset,
    const nullarc_native_res_texture_desc *desc, nvmtl_heap_hazard_mode hazard,
    nullarc_native_res_handle *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!desc || !out_handle) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    return heap_suballoc_common(manager, heap, 1, offset,
                                (uint32_t)NULLARC_NATIVE_RES_KIND_TEXTURE,
                                NULL, desc, hazard, out_handle);
}

nullarc_native_res_status nullarc_native_res_heap_make_aliasable(
    nullarc_native_res_manager *manager, nullarc_native_res_handle resource)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    res_slot *s = NULL;
    uint32_t idx = 0u;
    nullarc_native_res_status st = res_lookup_any(manager, resource, &s, &idx);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    (void)idx;
    if (s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP || s->heap_handle == 0ull)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (s->state != (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    if (s->heap_slot >= manager->max_resources) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    res_slot *parent = &manager->resources[s->heap_slot];
    if (!parent->active || parent->kind != (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP || !parent->heap)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    nvmtl_heap_status hst = nvmtl_heap_make_aliasable(parent->heap, s->heap_alloc_id);
    if (hst != NVMTL_HEAP_OK) return res_fail(manager, map_heap_status(hst));
    manager->stats.make_aliasable_ok++;
    return NULLARC_NATIVE_RES_OK;
}

/* ---- Ownership, leases, validation, queries -------------------------------------------------------------------- */

nullarc_native_res_status nullarc_native_res_retain(nullarc_native_res_manager *manager,
                                                    nullarc_native_res_handle handle)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    res_slot *s = NULL;
    nullarc_native_res_status st = res_lookup_any(manager, handle, &s, NULL);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (s->state != (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    if (s->user_refs == UINT32_MAX) return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    s->user_refs++;
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_release(nullarc_native_res_manager *manager,
                                                     nullarc_native_res_handle handle)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    res_slot *s = NULL;
    uint32_t idx = 0u;
    nullarc_native_res_status st = res_lookup_any(manager, handle, &s, &idx);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (s->user_refs == 0u) return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    s->user_refs--;
    if (s->user_refs == 0u) {
        s->state = (uint32_t)NULLARC_NATIVE_RES_STATE_CLOSING;
        res_try_reclaim(manager, idx, NULLARC_NATIVE_RES_RECLAIM_IMMEDIATE, 0ull, 0ull, 0u, 0u);
    }
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_validate(nullarc_native_res_manager *manager,
                                                      nullarc_native_res_handle handle)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    res_slot *s = NULL;
    nullarc_native_res_status st = res_lookup_any(manager, handle, &s, NULL);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (s->state == (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE) return NULLARC_NATIVE_RES_OK;
    if (s->state == (uint32_t)NULLARC_NATIVE_RES_STATE_CLOSING && s->lease_count > 0u)
        return NULLARC_NATIVE_RES_OK;
    return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
}

static res_lease_slot *res_lease_find(nullarc_native_res_manager *m, nullarc_native_res_lease lease)
{
    if (!m || lease == 0ull) return NULL;
    uint32_t gen = nullarc_native_res_handle_generation(lease);
    uint32_t idx = nullarc_native_res_handle_index(lease);
    if (gen == 0u || idx >= m->max_leases) return NULL;
    res_lease_slot *l = &m->leases[idx];
    if (!l->active || l->generation != gen) return NULL;
    return l;
}

nullarc_native_res_status nullarc_native_res_lease_acquire(nullarc_native_res_manager *manager,
                                                           nullarc_native_res_handle handle,
                                                           nullarc_native_res_lease *out_lease)
{
    if (out_lease) *out_lease = 0ull;
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!out_lease) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    res_slot *s = NULL;
    uint32_t idx = 0u;
    nullarc_native_res_status st = res_lookup_any(manager, handle, &s, &idx);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (s->state != (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    if (s->lease_count == UINT32_MAX) return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    uint32_t free_idx = manager->max_leases;
    for (uint32_t i = 0; i < manager->max_leases; i++) {
        if (!manager->leases[i].active) { free_idx = i; break; }
    }
    if (free_idx == manager->max_leases)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_CAPACITY);
    res_lease_slot *l = &manager->leases[free_idx];
    const uint32_t lgen = l->generation ? l->generation : 1u;
    l->active = 1u;
    l->generation = lgen;
    l->res_slot = idx;
    l->res_generation = s->generation;
    s->lease_count++;
    manager->stats.leases_acquired++;
    manager->stats.active_leases++;
    *out_lease = nullarc_native_res_handle_make(free_idx, lgen);
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_lease_release(nullarc_native_res_manager *manager,
                                                           nullarc_native_res_lease lease)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (lease == 0ull || nullarc_native_res_handle_generation(lease) == 0u ||
        nullarc_native_res_handle_index(lease) >= manager->max_leases)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    res_lease_slot *l = res_lease_find(manager, lease);
    if (!l) return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    const uint32_t res_idx = l->res_slot;
    const uint32_t res_gen = l->res_generation;
    const uint32_t lgen = l->generation + 1u;
    memset(l, 0, sizeof(*l));
    l->active = 0u;
    l->generation = lgen ? lgen : 1u;
    if (manager->stats.active_leases > 0u) manager->stats.active_leases--;
    manager->stats.leases_released++;
    if (res_idx < manager->max_resources) {
        res_slot *s = &manager->resources[res_idx];
        if (s->active && s->generation == res_gen) {
            if (s->lease_count > 0u) s->lease_count--;
            res_try_reclaim(manager, res_idx, NULLARC_NATIVE_RES_RECLAIM_IMMEDIATE,
                            0ull, 0ull, 0u, 0u);
        }
    }
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_lease_describe(nullarc_native_res_manager *manager,
                                                            nullarc_native_res_lease lease,
                                                            nullarc_native_res_lease_info *out_info)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!out_info) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    memset(out_info, 0, sizeof(*out_info));
    res_lease_slot *l = res_lease_find(manager, lease);
    if (!l) return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    if (l->res_slot >= manager->max_resources) return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    res_slot *s = &manager->resources[l->res_slot];
    if (!s->active || s->generation != l->res_generation)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    out_info->abi_version = NULLARC_NATIVE_RES_ABI_VERSION;
    out_info->struct_size = (uint32_t)sizeof(*out_info);
    out_info->lease = lease;
    out_info->resource = nullarc_native_res_handle_make(l->res_slot, l->res_generation);
    out_info->kind = (nullarc_native_res_kind)s->kind;
    out_info->gpu_va = s->gpu_va;
    out_info->size_bytes = s->size_bytes;
    out_info->alignment = s->alignment;
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_query(nullarc_native_res_manager *manager,
                                                   nullarc_native_res_handle handle,
                                                   nullarc_native_res_info *out_info)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!out_info) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    memset(out_info, 0, sizeof(*out_info));
    res_slot *s = NULL;
    uint32_t idx = 0u;
    nullarc_native_res_status st = res_lookup_any(manager, handle, &s, &idx);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    out_info->abi_version = NULLARC_NATIVE_RES_ABI_VERSION;
    out_info->struct_size = (uint32_t)sizeof(*out_info);
    out_info->handle = handle;
    out_info->kind = (nullarc_native_res_kind)s->kind;
    out_info->state = (nullarc_native_res_state)s->state;
    out_info->generation = s->generation;
    out_info->flags = s->flags;
    out_info->imported = s->imported;
    out_info->surface_id = s->surface_id;
    out_info->plane = s->plane;
    out_info->heap_type = s->heap_type;
    out_info->hazard = s->hazard;
    out_info->heap_alloc_id = s->heap_alloc_id;
    out_info->tex_width = s->tex_width;
    out_info->tex_height = s->tex_height;
    out_info->tex_depth = s->tex_depth;
    out_info->tex_layers = s->tex_layers;
    out_info->tex_mips = s->tex_mips;
    out_info->tex_pixel_format = s->tex_format;
    out_info->user_refs = s->user_refs;
    out_info->lease_count = s->lease_count;
    out_info->in_flight_count = s->in_flight_count;
    out_info->gpu_va = s->gpu_va;
    out_info->size_bytes = s->size_bytes;
    out_info->backing_size = s->backing_size;
    out_info->alignment = s->alignment;
    out_info->heap_handle = s->heap_handle;
    out_info->heap_offset = s->heap_offset;
    out_info->owner_queue_id = s->owner_queue_id;
    out_info->cpu_ptr = s->cpu_ptr;
    (void)idx;
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_heap_query(nullarc_native_res_manager *manager,
                                                        nullarc_native_res_handle heap_handle,
                                                        nullarc_native_res_heap_info *out_info)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!out_info) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    memset(out_info, 0, sizeof(*out_info));
    res_slot *s = NULL;
    nullarc_native_res_status st = res_lookup_kind(manager, heap_handle,
                                                   (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP,
                                                   &s, NULL);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    out_info->abi_version = NULLARC_NATIVE_RES_ABI_VERSION;
    out_info->struct_size = (uint32_t)sizeof(*out_info);
    out_info->heap_handle = heap_handle;
    out_info->state = s->state;
    out_info->heap_type = s->heap_type;
    out_info->flags = s->flags;
    out_info->child_count = s->heap_child_count;
    out_info->backing_bo_handle = s->bo_handle;
    out_info->base_va = s->gpu_va;
    out_info->total_bytes = s->size_bytes;
    out_info->alignment = s->alignment;
    out_info->owner_queue_id = s->owner_queue_id;
    out_info->cpu_ptr = s->cpu_ptr;
    if (s->heap) nvmtl_heap_get_stats(s->heap, &out_info->stats);
    return NULLARC_NATIVE_RES_OK;
}

/* ---- Range / texture bounds ------------------------------------------------------------------------------------ */

nullarc_native_res_status nullarc_native_res_buffer_validate_range(
    nullarc_native_res_manager *manager, nullarc_native_res_handle buffer_handle,
    uint64_t offset, uint64_t size, nullarc_native_res_byte_range *out_range)
{
    if (out_range) memset(out_range, 0, sizeof(*out_range));
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    res_slot *s = NULL;
    nullarc_native_res_status st = res_lookup_kind(manager, buffer_handle,
                                                   (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER,
                                                   &s, NULL);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    return res_range_check(manager, s->gpu_va, s->size_bytes, offset, size, out_range);
}

nullarc_native_res_status nullarc_native_res_heap_validate_range(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap_handle,
    uint64_t offset, uint64_t size, nullarc_native_res_byte_range *out_range)
{
    if (out_range) memset(out_range, 0, sizeof(*out_range));
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    res_slot *s = NULL;
    nullarc_native_res_status st = res_lookup_kind(manager, heap_handle,
                                                   (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP,
                                                   &s, NULL);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    return res_range_check(manager, s->gpu_va, s->size_bytes, offset, size, out_range);
}

nullarc_native_res_status nullarc_native_res_texture_subresource(
    nullarc_native_res_manager *manager, nullarc_native_res_handle texture_handle,
    uint32_t mip_level, uint32_t array_layer, uint32_t depth_slice,
    nullarc_native_res_texture_subresource_info *out_subresource)
{
    if (out_subresource) memset(out_subresource, 0, sizeof(*out_subresource));
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!out_subresource) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    res_slot *s = NULL;
    nullarc_native_res_status st = res_lookup_kind(manager, texture_handle,
                                                   (uint32_t)NULLARC_NATIVE_RES_KIND_TEXTURE,
                                                   &s, NULL);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (mip_level >= s->tex_mips || array_layer >= s->tex_layers)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    const res_mip_layout *m = &s->mips[mip_level];
    if (depth_slice >= m->depth) return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    uint64_t off = m->offset + (uint64_t)array_layer * m->layer_stride +
                   (uint64_t)depth_slice * m->slice_size;
    if (off > s->size_bytes || m->slice_size > s->size_bytes - off)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    if (s->gpu_va == 0ull || off > UINT64_MAX - s->gpu_va)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    out_subresource->offset = off;
    out_subresource->size = m->slice_size;
    out_subresource->row_pitch = m->row_pitch;
    out_subresource->gpu_va = s->gpu_va + off;
    out_subresource->width = m->width;
    out_subresource->height = m->height;
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_texture_validate_region(
    nullarc_native_res_manager *manager, nullarc_native_res_handle texture_handle,
    const nullarc_native_res_texture_region *region,
    nullarc_native_res_byte_range *out_range)
{
    if (out_range) memset(out_range, 0, sizeof(*out_range));
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (!region) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    res_slot *s = NULL;
    nullarc_native_res_status st = res_lookup_kind(manager, texture_handle,
                                                   (uint32_t)NULLARC_NATIVE_RES_KIND_TEXTURE,
                                                   &s, NULL);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    if (region->depth != 1u) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (region->width == 0u || region->height == 0u)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (region->mip_level >= s->tex_mips || region->array_layer >= s->tex_layers)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    const res_mip_layout *m = &s->mips[region->mip_level];
    if (region->depth_slice >= m->depth) return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    if ((uint64_t)region->x > (uint64_t)m->width ||
        (uint64_t)region->width > (uint64_t)m->width - (uint64_t)region->x)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    if ((uint64_t)region->y > (uint64_t)m->height ||
        (uint64_t)region->height > (uint64_t)m->height - (uint64_t)region->y)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    uint64_t base = m->offset + (uint64_t)region->array_layer * m->layer_stride +
                    (uint64_t)region->depth_slice * m->slice_size;
    uint64_t row_start = (uint64_t)region->y * m->row_pitch;
    uint64_t col_start = (uint64_t)region->x * (uint64_t)s->tex_bpp;
    if (base > UINT64_MAX - row_start) return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    uint64_t off = base + row_start;
    if (off > UINT64_MAX - col_start) return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    off += col_start;
    uint64_t span_rows = (uint64_t)(region->height - 1u) * m->row_pitch;
    uint64_t span_last = (uint64_t)region->width * (uint64_t)s->tex_bpp;
    if (span_rows > UINT64_MAX - span_last) return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    uint64_t size = span_rows + span_last;
    if (size == 0ull) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (off > s->size_bytes || size > s->size_bytes - off)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OOB);
    if (s->gpu_va == 0ull || off > UINT64_MAX - s->gpu_va)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    if (out_range) {
        out_range->offset = off;
        out_range->size = size;
        out_range->gpu_va = s->gpu_va + off;
    }
    return NULLARC_NATIVE_RES_OK;
}

/* ---- Submission acquire / completion / retirement -------------------------------------------------------------- */

static int usage_duplicate_exists(const nullarc_native_res_manager *m, uint32_t res_idx,
                                  uint32_t res_gen, uint64_t queue_id, uint64_t seq)
{
    for (uint32_t i = 0; i < m->max_usage_entries; i++) {
        const res_usage_slot *u = &m->usages[i];
        if (!u->active) continue;
        if (u->res_slot == res_idx && u->res_generation == res_gen &&
            u->queue_id == queue_id && u->seq == seq)
            return 1;
    }
    return 0;
}

static void res_rollback_acquired(nullarc_native_res_manager *m, uint64_t queue_id, uint64_t seq,
                                  const nullarc_native_res_binding *bindings, uint32_t done)
{
    for (uint32_t i = 0; i < done; i++) {
        res_slot *s = res_find_slot(m, bindings[i].handle, NULL);
        if (!s) continue;
        for (uint32_t ui = 0; ui < m->max_usage_entries; ui++) {
            res_usage_slot *u = &m->usages[ui];
            if (!u->active) continue;
            if (u->queue_id != queue_id || u->seq != seq) continue;
            if (u->res_generation != s->generation) continue;
            if (u->res_slot != nullarc_native_res_handle_index(bindings[i].handle)) continue;
            nvmtl_native_status nst = m->device.bo_unpin(m->device.ctx, u->bo_handle);
            if (nst == NVMTL_NATIVE_OK) m->stats.unpins_ok++;
            else m->stats.unpins_failed++;
            if (s->in_flight_count > 0u) s->in_flight_count--;
            if (m->stats.active_usages > 0u) m->stats.active_usages--;
            if (m->stats.submission_bindings_acquired > 0u)
                m->stats.submission_bindings_acquired--;
            memset(u, 0, sizeof(*u));
        }
    }
}

nullarc_native_res_status nullarc_native_res_submission_acquire(
    nullarc_native_res_manager *manager,
    uint64_t queue_id, uint64_t seq,
    const nullarc_native_res_binding *bindings, uint32_t binding_count)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (queue_id == 0ull || seq == 0ull || !bindings || binding_count == 0u)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (binding_count > manager->max_usage_entries ||
        (uint64_t)manager->stats.active_usages + (uint64_t)binding_count >
            (uint64_t)manager->max_usage_entries)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_CAPACITY);

    /* Pass 1: validate every binding before any state change or pin. */
    for (uint32_t i = 0; i < binding_count; i++) {
        const nullarc_native_res_binding *b = &bindings[i];
        res_slot *s = NULL;
        uint32_t idx = 0u;
        nullarc_native_res_status st = res_lookup_any(manager, b->handle, &s, &idx);
        if (st != NULLARC_NATIVE_RES_OK) return st;
        if (!(s->state == (uint32_t)NULLARC_NATIVE_RES_STATE_LIVE ||
              (s->state == (uint32_t)NULLARC_NATIVE_RES_STATE_CLOSING && s->lease_count > 0u)))
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
        if (s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP || s->heap_handle != 0ull) {
            if (s->owner_queue_id != queue_id)
                return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
            if (s->heap_handle != 0ull) {
                if (s->heap_slot >= manager->max_resources) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
                res_slot *parent = &manager->resources[s->heap_slot];
                if (!parent->active || parent->kind != (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP ||
                    !parent->heap)
                    return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
            }
        }
        uint64_t off = b->offset;
        uint64_t sz = b->size;
        if (sz == 0ull) {
            if (off != 0ull) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
            sz = s->size_bytes;
        }
        st = res_range_check(manager, s->gpu_va, s->size_bytes, off, sz, NULL);
        if (st != NULLARC_NATIVE_RES_OK) return st;
        for (uint32_t j = 0; j < i; j++) {
            if (bindings[j].handle == b->handle)
                return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
        }
        if (usage_duplicate_exists(manager, idx, s->generation, queue_id, seq))
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
        if (s->in_flight_count == UINT32_MAX)
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_OVERFLOW);
    }

    res_queue_slot *q = NULL;
    nullarc_native_res_status st = res_queue_ensure(manager, queue_id, &q);
    if (st != NULLARC_NATIVE_RES_OK) return res_fail(manager, st);
    if (seq <= q->completed_seq) return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    if (seq < q->max_seq_seen) return res_fail(manager, NULLARC_NATIVE_RES_ERR_ORDER);

    uint32_t done = 0u;
    for (uint32_t i = 0; i < binding_count; i++) {
        const nullarc_native_res_binding *b = &bindings[i];
        res_slot *s = NULL;
        uint32_t idx = 0u;
        st = res_lookup_any(manager, b->handle, &s, &idx);
        if (st != NULLARC_NATIVE_RES_OK) {
            res_rollback_acquired(manager, queue_id, seq, bindings, done);
            return st;
        }
        uint64_t off = b->offset;
        uint64_t sz = b->size;
        if (sz == 0ull) { off = 0ull; sz = s->size_bytes; }

        uint32_t us = manager->max_usage_entries;
        for (uint32_t ui = 0; ui < manager->max_usage_entries; ui++) {
            if (!manager->usages[ui].active) { us = ui; break; }
        }
        if (us == manager->max_usage_entries) {
            res_rollback_acquired(manager, queue_id, seq, bindings, done);
            return res_fail(manager, NULLARC_NATIVE_RES_ERR_CAPACITY);
        }

        nvmtl_native_status nst = manager->device.bo_pin(manager->device.ctx, s->bo_handle);
        if (nst != NVMTL_NATIVE_OK) {
            manager->stats.pins_failed++;
            res_rollback_acquired(manager, queue_id, seq, bindings, done);
            return res_fail(manager, map_native_status(nst));
        }
        manager->stats.pins_ok++;

        if (s->kind != (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP && s->heap_handle != 0ull) {
            res_slot *parent = &manager->resources[s->heap_slot];
            nvmtl_heap_status hst = nvmtl_heap_use(parent->heap, s->heap_alloc_id, seq);
            if (hst != NVMTL_HEAP_OK) {
                nst = manager->device.bo_unpin(manager->device.ctx, s->bo_handle);
                if (nst == NVMTL_NATIVE_OK) manager->stats.unpins_ok++;
                else manager->stats.unpins_failed++;
                res_rollback_acquired(manager, queue_id, seq, bindings, done);
                return res_fail(manager, map_heap_status(hst));
            }
        }

        res_usage_slot *u = &manager->usages[us];
        memset(u, 0, sizeof(*u));
        u->active = 1u;
        u->res_slot = idx;
        u->res_generation = s->generation;
        u->queue_id = queue_id;
        u->seq = seq;
        u->bo_handle = s->bo_handle;
        u->offset = off;
        u->size = sz;
        s->in_flight_count++;
        manager->stats.active_usages++;
        manager->stats.submission_bindings_acquired++;
        done++;
    }

    if (seq > q->max_seq_seen) q->max_seq_seen = seq;
    manager->stats.submissions_acquired++;
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_notify_completion(
    nullarc_native_res_manager *manager,
    uint64_t queue_id, uint64_t completed_seq)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (queue_id == 0ull || completed_seq == 0ull)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    res_queue_slot *q = NULL;
    nullarc_native_res_status st = res_queue_ensure(manager, queue_id, &q);
    if (st != NULLARC_NATIVE_RES_OK) return res_fail(manager, st);
    if (completed_seq < q->completed_seq)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_ORDER);
    if (completed_seq == q->completed_seq) {
        manager->stats.completion_duplicates++;
        return NULLARC_NATIVE_RES_OK;
    }
    q->completed_seq = completed_seq;
    manager->stats.completion_notifications++;

    for (uint32_t ui = 0; ui < manager->max_usage_entries; ui++) {
        res_usage_slot *u = &manager->usages[ui];
        if (!u->active || u->queue_id != queue_id || u->seq > completed_seq) continue;
        const uint32_t res_idx = u->res_slot;
        const uint32_t res_gen = u->res_generation;
        nvmtl_native_status nst = manager->device.bo_unpin(manager->device.ctx, u->bo_handle);
        if (nst == NVMTL_NATIVE_OK) manager->stats.unpins_ok++;
        else manager->stats.unpins_failed++;
        memset(u, 0, sizeof(*u));
        if (manager->stats.active_usages > 0u) manager->stats.active_usages--;
        manager->stats.submission_bindings_retired++;
        if (res_idx < manager->max_resources) {
            res_slot *s = &manager->resources[res_idx];
            if (s->active && s->generation == res_gen) {
                if (s->in_flight_count > 0u) s->in_flight_count--;
                res_try_reclaim(manager, res_idx, NULLARC_NATIVE_RES_RECLAIM_DEFERRED,
                                queue_id, completed_seq,
                                (uint32_t)NULLARC_NATIVE_RES_TERMINAL_SUCCESS,
                                (uint32_t)NULLARC_NATIVE_RES_REASON_NONE);
            }
        }
    }

    for (uint32_t i = 0; i < manager->max_resources; i++) {
        res_slot *s = &manager->resources[i];
        if (!s->active || s->kind != (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP || !s->heap) continue;
        if (s->owner_queue_id != queue_id) continue;
        (void)nvmtl_heap_complete_fence(s->heap, completed_seq);
        res_try_reclaim(manager, i, NULLARC_NATIVE_RES_RECLAIM_DEFERRED, queue_id, completed_seq,
                        (uint32_t)NULLARC_NATIVE_RES_TERMINAL_SUCCESS,
                        (uint32_t)NULLARC_NATIVE_RES_REASON_NONE);
    }
    return NULLARC_NATIVE_RES_OK;
}

nullarc_native_res_status nullarc_native_res_retire_submission_resource(
    nullarc_native_res_manager *manager,
    nullarc_native_res_handle resource,
    uint64_t queue_id, uint64_t seq,
    uint32_t terminal_state, uint32_t terminal_reason)
{
    if (!manager) return NULLARC_NATIVE_RES_ERR_INVALID;
    if (queue_id == 0ull || seq == 0ull) return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    if (terminal_state != (uint32_t)NULLARC_NATIVE_RES_TERMINAL_SUCCESS &&
        terminal_state != (uint32_t)NULLARC_NATIVE_RES_TERMINAL_UNSUBMITTED &&
        terminal_state != (uint32_t)NULLARC_NATIVE_RES_TERMINAL_TERMINATED)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_INVALID);
    res_slot *s = NULL;
    uint32_t idx = 0u;
    nullarc_native_res_status st = res_lookup_any(manager, resource, &s, &idx);
    if (st != NULLARC_NATIVE_RES_OK) return st;
    uint32_t usage_idx = manager->max_usage_entries;
    for (uint32_t ui = 0; ui < manager->max_usage_entries; ui++) {
        res_usage_slot *u = &manager->usages[ui];
        if (!u->active) continue;
        if (u->res_slot == idx && u->res_generation == s->generation &&
            u->queue_id == queue_id && u->seq == seq) {
            usage_idx = ui;
            break;
        }
    }
    if (usage_idx == manager->max_usage_entries)
        return res_fail(manager, NULLARC_NATIVE_RES_ERR_STALE);
    res_usage_slot *u = &manager->usages[usage_idx];
    nvmtl_native_status nst = manager->device.bo_unpin(manager->device.ctx, u->bo_handle);
    if (nst == NVMTL_NATIVE_OK) manager->stats.unpins_ok++;
    else manager->stats.unpins_failed++;
    memset(u, 0, sizeof(*u));
    if (manager->stats.active_usages > 0u) manager->stats.active_usages--;
    manager->stats.submission_bindings_retired++;
    manager->stats.submission_retire_calls++;
    if (s->in_flight_count > 0u) s->in_flight_count--;
    res_try_reclaim(manager, idx, NULLARC_NATIVE_RES_RECLAIM_DEFERRED, queue_id, seq,
                    terminal_state, terminal_reason);
    return NULLARC_NATIVE_RES_OK;
}

int nullarc_native_res_sync_validate_resource(void *ctx, uint64_t resource)
{
    nullarc_native_res_manager *m = (nullarc_native_res_manager *)ctx;
    if (!m) return -1;
    return nullarc_native_res_validate(m, resource) == NULLARC_NATIVE_RES_OK ? 0 : -1;
}

/* ---- Telemetry & teardown -------------------------------------------------------------------------------------- */

void nullarc_native_res_get_stats(const nullarc_native_res_manager *manager,
                                  nullarc_native_res_stats *out_stats)
{
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!manager) return;
    *out_stats = manager->stats;
}

void nullarc_native_res_manager_destroy(nullarc_native_res_manager *manager)
{
    if (!manager) return;

    /* Retire all outstanding pins first so the device never leaks a BO pin. */
    for (uint32_t ui = 0; ui < manager->max_usage_entries; ui++) {
        res_usage_slot *u = &manager->usages[ui];
        if (!u->active) continue;
        nvmtl_native_status nst = manager->device.bo_unpin(manager->device.ctx, u->bo_handle);
        if (nst == NVMTL_NATIVE_OK) manager->stats.unpins_ok++;
        else manager->stats.unpins_failed++;
        memset(u, 0, sizeof(*u));
        if (manager->stats.active_usages > 0u) manager->stats.active_usages--;
    }

    /* Make any deferred heap ranges immediately retirable. */
    for (uint32_t i = 0; i < manager->max_resources; i++) {
        res_slot *s = &manager->resources[i];
        if (s->active && s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP && s->heap)
            (void)nvmtl_heap_complete_fence(s->heap, UINT64_MAX);
    }

    /* Release non-heap resources first (heap children return ranges to their parent heap). */
    for (uint32_t i = 0; i < manager->max_resources; i++) {
        res_slot *s = &manager->resources[i];
        if (!s->active || s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP) continue;
        nullarc_native_res_reclaim_event ev;
        res_fill_event(&ev, nullarc_native_res_handle_make(i, s->generation), s->kind,
                       NULLARC_NATIVE_RES_RECLAIM_DESTROY, 0ull, 0ull, 0u, 0u);
        if (s->heap_handle != 0ull) {
            res_slot *parent = (s->heap_slot < manager->max_resources)
                                   ? &manager->resources[s->heap_slot] : NULL;
            if (parent && parent->active && parent->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP &&
                parent->heap) {
                if (nvmtl_heap_free(parent->heap, s->heap_alloc_id) != NVMTL_HEAP_OK)
                    manager->stats.heap_free_errors++;
                if (parent->heap_child_count > 0u) parent->heap_child_count--;
                manager->stats.heap_suballocs_reclaimed++;
            } else {
                manager->stats.heap_free_errors++;
            }
            if (s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER) manager->stats.buffers_reclaimed++;
            else manager->stats.textures_reclaimed++;
        } else {
            (void)res_release_owned_bo(manager, s);
            if (s->imported && manager->stats.active_imports > 0u) manager->stats.active_imports--;
            if (s->kind == (uint32_t)NULLARC_NATIVE_RES_KIND_BUFFER) manager->stats.buffers_reclaimed++;
            else manager->stats.textures_reclaimed++;
        }
        if (manager->stats.active_resources > 0u) manager->stats.active_resources--;
        res_bump_resource_slot(manager, i);
        res_emit_reclaim(manager, &ev);
    }

    /* Release heaps after their children. */
    for (uint32_t i = 0; i < manager->max_resources; i++) {
        res_slot *s = &manager->resources[i];
        if (!s->active || s->kind != (uint32_t)NULLARC_NATIVE_RES_KIND_HEAP) continue;
        nullarc_native_res_reclaim_event ev;
        res_fill_event(&ev, nullarc_native_res_handle_make(i, s->generation), s->kind,
                       NULLARC_NATIVE_RES_RECLAIM_DESTROY, 0ull, 0ull, 0u, 0u);
        if (s->bo_handle != 0ull) res_safe_unref(manager, s->bo_handle);
        s->bo_handle = 0ull;
        if (s->heap) {
            free(s->heap);
            s->heap = NULL;
        }
        manager->stats.heaps_reclaimed++;
        if (manager->stats.active_heaps > 0u) manager->stats.active_heaps--;
        if (manager->stats.active_resources > 0u) manager->stats.active_resources--;
        res_bump_resource_slot(manager, i);
        res_emit_reclaim(manager, &ev);
    }

    free(manager->resources);
    free(manager->leases);
    free(manager->usages);
    free(manager->queues);
    free(manager);
}
