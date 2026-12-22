/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_core_runtime.c - Item 189 (P8-4): Pure C11 Standalone Native
 * Metal Core Runtime Orchestrator composing:
 *   - nvmtl_native_device
 *   - nvmtl_native_cmdsched
 *   - nvmtl_native_isa_cache
 *   - nvmtl_native_scratch
 *   - nvmtl_native_heap
 *   - nvmtl_native_sync
 *
 * Zero Vulkan, zero RADV, zero Mesa runtime, zero Objective-C, zero IOKit.
 */
#include "nvmtl_native_core_runtime.h"

#include <stdlib.h>
#include <string.h>

/* ---- Internal Data Structures ---------------------------------------------------------------------------------- */

typedef struct {
    int used;
    uint32_t generation;
    uint32_t refcount;
    nvmtl_isa_cache_key_t key;
    nvmtl_isa_entry_meta_t meta;
    uint64_t isa_bo_handle;
    uint64_t isa_gpu_va;
    uint64_t isa_bo_size;
    uint32_t scratch_bytes_per_wave;
    int from_disk_cache;
    int from_prewarm;
} core_pipeline_slot;

/* Check whether a queue's active scratch BO is already referenced by this command buffer or
 * another in-flight command buffer so scratch growth defers properly. */

typedef struct {
    int                     used;
    uint32_t                generation;
    uint64_t                bo_handle;
    nvmtl_native_queue_kind owner_queue;
    nvmtl_heap              heap;
} core_heap_slot;

typedef struct {
    int      used;
    uint64_t bo_handle;
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint64_t retire_fence;
} core_scratch_bo_retire;

typedef struct {
    nvmtl_scratch_allocator alloc;
    int                     has_active_bo;
    uint64_t                active_bo_handle;
    uint64_t                active_bo_va;
    uint64_t                active_bo_size;
    uint64_t                active_bound_fence;
    core_scratch_bo_retire  retired_bos[NVMTL_SCRATCH_MAX_RETIRED];
    uint32_t                retired_bo_count;
} core_queue_scratch;

typedef struct {
    uint32_t event_id;
    uint64_t value;
} core_pending_signal;

typedef struct {
    int                     used;
    nvmtl_native_queue_kind queue_kind;
    uint64_t                submit_seq;
    uint32_t                n_signals;
    core_pending_signal     signals[NVMTL_CORE_RT_MAX_CMDBUF_SIGNALS];
} core_signal_retire_rec;

typedef struct {
    int                          used;
    nvmtl_native_core_runtime   *rt;
    nvmtl_native_core_cmdbuf_cb  user_cb;
    void                        *user_ctx;
} core_submit_cb_ctx;

typedef struct {
    uint64_t heap_handle;
    uint32_t alloc_id;
} core_cmdbuf_heap_ref;

struct nvmtl_native_core_runtime {
    nvmtl_native_device   *device;
    nvmtl_native_cmdsched *cmdsched;
    nvmtl_isa_cache_t     *isa_cache;
    int                    isa_cache_enabled;
    int                    isa_require_wave32;
    uint32_t               max_user_ib_dwords;
    uint32_t               max_pinned_bos;
    uint64_t               default_timeout_ns;

    core_queue_scratch     scratch[NVMTL_NATIVE_QUEUE_COUNT];

    nvmtl_sync_engine      sync;
    uint32_t               sync_queue_idx[NVMTL_NATIVE_QUEUE_COUNT];
    uint64_t               sync_mem_bo_handle;
    uint64_t               sync_mem_gpu_va;
    void                  *sync_mem_cpu;
    uint64_t               sync_mem_size;
    uint32_t               next_sync_slot;

    core_pipeline_slot     pipelines[NVMTL_CORE_RT_MAX_PIPELINES];
    core_heap_slot         heaps[NVMTL_CORE_RT_MAX_HEAPS];

    core_signal_retire_rec pending_signals[NVMTL_NATIVE_QUEUE_COUNT][NVMTL_CORE_RT_MAX_CMDBUF_RETIRE_TRACK];
    uint32_t               pending_signal_count[NVMTL_NATIVE_QUEUE_COUNT];

    core_submit_cb_ctx     cb_slots[NVMTL_NATIVE_QUEUE_COUNT * NVMTL_NATIVE_SCHED_MAX_RETIRE_DEPTH];

    /* Aggregate counters */
    uint64_t pipeline_resolutions;
    uint64_t pipeline_resident_hits;
    uint64_t pipeline_disk_cache_hits;
    uint64_t pipeline_disk_cache_misses;
    uint64_t pipeline_compile_calls;
    uint64_t pipeline_compile_failures;
    uint64_t pipeline_isa_upload_bytes;
    uint64_t isa_prewarm_loaded;
    uint64_t isa_prewarm_bytes;

    uint64_t scratch_growth_events;
    uint64_t scratch_bos_allocated;
    uint64_t scratch_bos_retired;

    uint64_t heap_reclaimed_total;

    uint64_t cmdbufs_created;
    uint64_t cmdbufs_committed;
    uint64_t cmdbufs_rejected;
    uint64_t poll_calls;
    uint64_t wait_calls;
    uint64_t event_signals_retired;
    uint64_t post_quarantine_rejects;
    int      quarantined;
};

struct nvmtl_native_core_cmdbuf {
    nvmtl_native_core_runtime *rt;
    nvmtl_native_queue_kind    queue_kind;
    int                        ended;
    int                        committed;
    uint64_t                   submit_seq;
    uint64_t                   provisional_seq;

    uint32_t                  *ib;
    uint32_t                   ib_cap;
    uint32_t                   ib_len;

    uint64_t                   pinned_bos[NVMTL_CORE_RT_MAX_CMDBUF_PINNED_BOS];
    uint32_t                   n_pinned_bos;

    core_cmdbuf_heap_ref       heap_refs[NVMTL_CORE_RT_MAX_CMDBUF_PINNED_BOS];
    uint32_t                   n_heap_refs;

    core_pending_signal        encoded_signals[NVMTL_CORE_RT_MAX_CMDBUF_SIGNALS];
    uint32_t                   n_encoded_signals;

    /* Deferred cross-queue dependency wait inferred from wait_event */
    int                        has_dep;
    nvmtl_native_queue_kind    dep_queue;
    uint64_t                   dep_seq;
    int                        bound_scratch_bo;
};

/* ---- Handle Encoding & Status Translation ---------------------------------------------------------------------- */

static uint64_t make_handle(uint32_t generation, uint32_t idx)
{
    return ((uint64_t)generation << 32) | (uint64_t)(idx + 1u);
}

static int decode_handle(uint64_t handle, uint32_t max_slots,
                         uint32_t *out_gen, uint32_t *out_idx)
{
    uint32_t raw_idx = (uint32_t)(handle & 0xFFFFFFFFull);
    uint32_t gen = (uint32_t)(handle >> 32);
    if (raw_idx == 0u || gen == 0u) return 0;
    uint32_t idx = raw_idx - 1u;
    if (idx >= max_slots) return 0;
    *out_gen = gen;
    *out_idx = idx;
    return 1;
}

static uint32_t next_gen(uint32_t g)
{
    g++;
    return g == 0u ? 1u : g;
}

const char *nvmtl_native_core_runtime_status_name(nvmtl_native_core_runtime_status st)
{
    switch (st) {
    case NVMTL_CORE_RT_OK:                return "OK";
    case NVMTL_CORE_RT_ERR_INVALID:       return "ERR_INVALID";
    case NVMTL_CORE_RT_ERR_NOMEM:         return "ERR_NOMEM";
    case NVMTL_CORE_RT_ERR_BUSY:          return "ERR_BUSY";
    case NVMTL_CORE_RT_ERR_TIMEOUT:       return "ERR_TIMEOUT";
    case NVMTL_CORE_RT_ERR_DEVICE_LOST:   return "ERR_DEVICE_LOST";
    case NVMTL_CORE_RT_ERR_DEADLOCK:      return "ERR_DEADLOCK";
    case NVMTL_CORE_RT_ERR_MONOTONIC:     return "ERR_MONOTONIC";
    case NVMTL_CORE_RT_ERR_FENCE_SCOPE:   return "ERR_FENCE_SCOPE";
    case NVMTL_CORE_RT_ERR_ORDER:         return "ERR_ORDER";
    case NVMTL_CORE_RT_ERR_HAZARD:        return "ERR_HAZARD";
    case NVMTL_CORE_RT_ERR_DEFERRED:      return "ERR_DEFERRED";
    case NVMTL_CORE_RT_ERR_OVERLAP:       return "ERR_OVERLAP";
    case NVMTL_CORE_RT_ERR_CAPACITY:      return "ERR_CAPACITY";
    case NVMTL_CORE_RT_ERR_COMPILE:       return "ERR_COMPILE";
    case NVMTL_CORE_RT_ERR_CACHE:         return "ERR_CACHE";
    case NVMTL_CORE_RT_ERR_SCRATCH:       return "ERR_SCRATCH";
    case NVMTL_CORE_RT_ERR_NOT_FOUND:     return "ERR_NOT_FOUND";
    case NVMTL_CORE_RT_ERR_MALFORMED_PM4: return "ERR_MALFORMED_PM4";
    case NVMTL_CORE_RT_ERR_TRANSPORT:     return "ERR_TRANSPORT";
    default:                              return "ERR_UNKNOWN";
    }
}

static nvmtl_native_core_runtime_status map_device_status(nvmtl_native_status st)
{
    switch (st) {
    case NVMTL_NATIVE_OK:              return NVMTL_CORE_RT_OK;
    case NVMTL_NATIVE_ERR_INVALID:     return NVMTL_CORE_RT_ERR_INVALID;
    case NVMTL_NATIVE_ERR_NOMEM:       return NVMTL_CORE_RT_ERR_NOMEM;
    case NVMTL_NATIVE_ERR_BUSY:        return NVMTL_CORE_RT_ERR_BUSY;
    case NVMTL_NATIVE_ERR_TIMEOUT:     return NVMTL_CORE_RT_ERR_TIMEOUT;
    case NVMTL_NATIVE_ERR_DEVICE_LOST: return NVMTL_CORE_RT_ERR_DEVICE_LOST;
    case NVMTL_NATIVE_ERR_STALE:       return NVMTL_CORE_RT_ERR_NOT_FOUND;
    case NVMTL_NATIVE_ERR_OVERFLOW:    return NVMTL_CORE_RT_ERR_CAPACITY;
    case NVMTL_NATIVE_ERR_VA_OVERLAP:  return NVMTL_CORE_RT_ERR_OVERLAP;
    case NVMTL_NATIVE_ERR_TRANSPORT:   return NVMTL_CORE_RT_ERR_TRANSPORT;
    case NVMTL_NATIVE_ERR_UNSUPPORTED: return NVMTL_CORE_RT_ERR_INVALID;
    default:                           return NVMTL_CORE_RT_ERR_TRANSPORT;
    }
}

static nvmtl_native_core_runtime_status map_heap_status(nvmtl_heap_status st)
{
    switch (st) {
    case NVMTL_HEAP_OK:            return NVMTL_CORE_RT_OK;
    case NVMTL_HEAP_ERR_ARG:
    case NVMTL_HEAP_ERR_ALIGN:
    case NVMTL_HEAP_ERR_RANGE:
    case NVMTL_HEAP_ERR_OVERFLOW:  return NVMTL_CORE_RT_ERR_INVALID;
    case NVMTL_HEAP_ERR_OOM:       return NVMTL_CORE_RT_ERR_NOMEM;
    case NVMTL_HEAP_ERR_NOT_FOUND: return NVMTL_CORE_RT_ERR_NOT_FOUND;
    case NVMTL_HEAP_ERR_OVERLAP:   return NVMTL_CORE_RT_ERR_OVERLAP;
    case NVMTL_HEAP_ERR_HAZARD:    return NVMTL_CORE_RT_ERR_HAZARD;
    case NVMTL_HEAP_ERR_DEFERRED:  return NVMTL_CORE_RT_ERR_DEFERRED;
    case NVMTL_HEAP_ERR_CAPACITY:  return NVMTL_CORE_RT_ERR_CAPACITY;
    case NVMTL_HEAP_ERR_INVARIANT: return NVMTL_CORE_RT_ERR_INVALID;
    default:                       return NVMTL_CORE_RT_ERR_INVALID;
    }
}

static nvmtl_native_core_runtime_status map_sync_status(nvmtl_sync_status st)
{
    switch (st) {
    case NVMTL_SYNC_OK:              return NVMTL_CORE_RT_OK;
    case NVMTL_SYNC_ERR_ARG:
    case NVMTL_SYNC_ERR_DOMAIN:
    case NVMTL_SYNC_ERR_ALIGN:       return NVMTL_CORE_RT_ERR_INVALID;
    case NVMTL_SYNC_ERR_OVERFLOW:
    case NVMTL_SYNC_ERR_CAPACITY:    return NVMTL_CORE_RT_ERR_CAPACITY;
    case NVMTL_SYNC_ERR_MONOTONIC:   return NVMTL_CORE_RT_ERR_MONOTONIC;
    case NVMTL_SYNC_ERR_DEADLOCK:    return NVMTL_CORE_RT_ERR_DEADLOCK;
    case NVMTL_SYNC_ERR_NOT_FOUND:   return NVMTL_CORE_RT_ERR_NOT_FOUND;
    case NVMTL_SYNC_ERR_ORDER:       return NVMTL_CORE_RT_ERR_ORDER;
    case NVMTL_SYNC_ERR_FENCE_SCOPE: return NVMTL_CORE_RT_ERR_FENCE_SCOPE;
    default:                         return NVMTL_CORE_RT_ERR_INVALID;
    }
}

static int valid_queue(nvmtl_native_queue_kind q)
{
    return (unsigned)q < (unsigned)NVMTL_NATIVE_QUEUE_COUNT;
}

static uint64_t align_up_u64(uint64_t v, uint64_t align)
{
    if (align == 0ull || (align & (align - 1ull)) != 0ull) return 0ull;
    if (v > UINT64_MAX - (align - 1ull)) return 0ull;
    return (v + (align - 1ull)) & ~(align - 1ull);
}

static void sync_quarantine_state(nvmtl_native_core_runtime *rt)
{
    if (!rt) return;
    if (!rt->quarantined) {
        if ((rt->device && nvmtl_native_device_is_quarantined(rt->device)) ||
            (rt->cmdsched && nvmtl_native_cmdsched_is_quarantined(rt->cmdsched))) {
            rt->quarantined = 1;
        }
    }
}

static nvmtl_native_core_runtime_status check_not_quarantined(nvmtl_native_core_runtime *rt)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    sync_quarantine_state(rt);
    if (rt->quarantined) {
        rt->post_quarantine_rejects++;
        return NVMTL_CORE_RT_ERR_DEVICE_LOST;
    }
    return NVMTL_CORE_RT_OK;
}

/* Validate GFX11 PM4 Type-3 packet framing (matches cmdsched validation rules). */
static int validate_pm4_stream(const uint32_t *dw, uint32_t count)
{
    if (!dw || count == 0u) return 0;
    uint32_t pos = 0u;
    while (pos < count) {
        uint32_t hdr = dw[pos];
        uint32_t type = (hdr >> 30) & 0x3u;
        if (type != NVMTL_NATIVE_PM4_TYPE3) return 0;
        uint32_t op = (hdr >> 8) & 0xFFu;
        uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        if (op == 0u) return 0;
        if (op == NVMTL_NATIVE_PM4_OP_NOP && cnt == 0x3FFFu) return 0;
        uint32_t payload = cnt + 1u;
        size_t next = (size_t)pos + 1u + (size_t)payload;
        if (next > (size_t)count) return 0;
        pos = (uint32_t)next;
    }
    return 1;
}

/* ---- Pipeline Table & Prewarm Helpers -------------------------------------------------------------------------- */

static int find_pipeline_by_key(const nvmtl_native_core_runtime *rt,
                                const nvmtl_isa_cache_key_t *key)
{
    for (uint32_t i = 0u; i < NVMTL_CORE_RT_MAX_PIPELINES; i++) {
        if (rt->pipelines[i].used &&
            memcmp(rt->pipelines[i].key.bytes, key->bytes, NVMTL_ISA_SHA256_BYTES) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int find_free_pipeline_slot(const nvmtl_native_core_runtime *rt)
{
    for (uint32_t i = 0u; i < NVMTL_CORE_RT_MAX_PIPELINES; i++) {
        if (!rt->pipelines[i].used) return (int)i;
    }
    return -1;
}

static void fill_pipeline_info(const core_pipeline_slot *slot, uint32_t idx,
                               nvmtl_native_core_pipeline_info *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->handle = make_handle(slot->generation, idx);
    out->key = slot->key;
    out->meta = slot->meta;
    out->isa_bo_handle = slot->isa_bo_handle;
    out->isa_gpu_va = slot->isa_gpu_va;
    out->isa_bo_size = slot->isa_bo_size;
    out->scratch_bytes_per_wave = slot->scratch_bytes_per_wave;
    out->from_disk_cache = slot->from_disk_cache;
    out->from_prewarm = slot->from_prewarm;
}

/* Allocate a CPU-mapped BO for executable GFX11 ISA, upload `code`, and install into pipeline table. */
static nvmtl_native_core_runtime_status install_pipeline_entry(
    nvmtl_native_core_runtime *rt,
    const nvmtl_isa_cache_key_t *key,
    const nvmtl_isa_entry_meta_t *meta,
    const uint8_t *code,
    size_t code_size,
    int from_disk_cache,
    int from_prewarm,
    uint32_t *out_slot_idx)
{
    if (!rt || !key || !meta || !code || code_size == 0u || code_size > NVMTL_ISA_MAX_CODE_BYTES)
        return NVMTL_CORE_RT_ERR_INVALID;

    if (rt->isa_require_wave32 && meta->wave_size != 32u)
        return NVMTL_CORE_RT_ERR_INVALID;

    uint32_t aligned_scratch = 0u;
    if (meta->scratch_bytes > 0u) {
        if (nvmtl_scratch_align_wavesize(meta->scratch_bytes, &aligned_scratch) != NVMTL_SCRATCH_OK)
            return NVMTL_CORE_RT_ERR_SCRATCH;
    }

    int slot_idx = find_free_pipeline_slot(rt);
    if (slot_idx < 0) return NVMTL_CORE_RT_ERR_CAPACITY;

    uint64_t bo_bytes = align_up_u64((uint64_t)code_size, NVMTL_CORE_RT_ISA_BO_ALIGN);
    if (bo_bytes == 0ull) return NVMTL_CORE_RT_ERR_INVALID;

    uint64_t bo_handle = 0ull;
    nvmtl_native_bo_info bo_info;
    memset(&bo_info, 0, sizeof(bo_info));
    nvmtl_native_status drc = nvmtl_native_device_bo_alloc(
        rt->device, bo_bytes, NVMTL_CORE_RT_ISA_BO_ALIGN,
        NVMTL_NATIVE_BO_CPU_MAPPED, &bo_handle, &bo_info);
    if (drc != NVMTL_NATIVE_OK) {
        sync_quarantine_state(rt);
        return map_device_status(drc);
    }

    if (!bo_info.cpu_ptr) {
        (void)nvmtl_native_device_bo_unref(rt->device, bo_handle);
        return NVMTL_CORE_RT_ERR_TRANSPORT;
    }

    /* Upload ISA and zero-pad remainder of the page. */
    memcpy(bo_info.cpu_ptr, code, code_size);
    if (bo_info.size > (uint64_t)code_size) {
        memset((uint8_t *)bo_info.cpu_ptr + code_size, 0, (size_t)(bo_info.size - (uint64_t)code_size));
    }

    core_pipeline_slot *slot = &rt->pipelines[(uint32_t)slot_idx];
    uint32_t gen = next_gen(slot->generation);
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    slot->generation = gen;
    slot->refcount = 1u;
    slot->key = *key;
    slot->meta = *meta;
    slot->meta.code_size = (uint32_t)code_size;
    slot->isa_bo_handle = bo_handle;
    slot->isa_gpu_va = bo_info.gpu_va;
    slot->isa_bo_size = bo_info.size;
    slot->scratch_bytes_per_wave = aligned_scratch;
    slot->from_disk_cache = from_disk_cache;
    slot->from_prewarm = from_prewarm;

    rt->pipeline_isa_upload_bytes += (uint64_t)code_size;
    if (out_slot_idx) *out_slot_idx = (uint32_t)slot_idx;
    return NVMTL_CORE_RT_OK;
}

static void core_prewarm_cb(const nvmtl_isa_cache_key_t *key,
                            const nvmtl_isa_entry_meta_t *meta,
                            const uint8_t *code, size_t code_size,
                            const uint8_t *resource_table,
                            size_t resource_table_size,
                            void *user_ctx)
{
    (void)resource_table;
    (void)resource_table_size;
    nvmtl_native_core_runtime *rt = (nvmtl_native_core_runtime *)user_ctx;
    if (!rt || !key || !meta || !code || code_size == 0u) return;
    if (find_pipeline_by_key(rt, key) >= 0) return;

    uint32_t idx = 0u;
    if (install_pipeline_entry(rt, key, meta, code, code_size, 1, 1, &idx) == NVMTL_CORE_RT_OK) {
        rt->isa_prewarm_loaded++;
        rt->isa_prewarm_bytes += (uint64_t)code_size;
    }
}

/* ---- Subsystem Retirement Synchronization ---------------------------------------------------------------------- */

static uint32_t retire_queue_scratch_bos(nvmtl_native_core_runtime *rt,
                                         nvmtl_native_queue_kind qk,
                                         uint64_t completed_seq)
{
    core_queue_scratch *qs = &rt->scratch[(uint32_t)qk];
    (void)nvmtl_scratch_complete(&qs->alloc, completed_seq);

    uint32_t retired_now = 0u;
    uint32_t write_idx = 0u;
    for (uint32_t i = 0u; i < qs->retired_bo_count; i++) {
        core_scratch_bo_retire *ent = &qs->retired_bos[i];
        if (ent->used && ent->retire_fence <= completed_seq) {
            if (ent->bo_handle != 0ull) {
                (void)nvmtl_native_device_bo_unref(rt->device, ent->bo_handle);
            }
            retired_now++;
            rt->scratch_bos_retired++;
        } else if (ent->used) {
            if (write_idx != i) qs->retired_bos[write_idx] = *ent;
            write_idx++;
        }
    }
    for (uint32_t i = write_idx; i < qs->retired_bo_count; i++) {
        memset(&qs->retired_bos[i], 0, sizeof(qs->retired_bos[i]));
    }
    qs->retired_bo_count = write_idx;
    return retired_now;
}

static uint32_t retire_queue_heaps(nvmtl_native_core_runtime *rt,
                                   nvmtl_native_queue_kind qk,
                                   uint64_t completed_seq)
{
    uint32_t retired_total = 0u;
    for (uint32_t i = 0u; i < NVMTL_CORE_RT_MAX_HEAPS; i++) {
        core_heap_slot *hs = &rt->heaps[i];
        if (!hs->used || hs->owner_queue != qk) continue;
        uint64_t before = hs->heap.deferred_retire_count;
        (void)nvmtl_heap_complete_fence(&hs->heap, completed_seq);
        uint64_t delta = hs->heap.deferred_retire_count - before;
        retired_total += (uint32_t)delta;
        rt->heap_reclaimed_total += delta;
    }
    return retired_total;
}

static uint32_t retire_queue_signals(nvmtl_native_core_runtime *rt,
                                     nvmtl_native_queue_kind qk,
                                     uint64_t completed_seq)
{
    uint32_t qi = (uint32_t)qk;
    uint32_t retired_now = 0u;
    uint32_t write_idx = 0u;
    uint32_t count = rt->pending_signal_count[qi];

    for (uint32_t i = 0u; i < count; i++) {
        core_signal_retire_rec *rec = &rt->pending_signals[qi][i];
        if (rec->used && rec->submit_seq <= completed_seq) {
            for (uint32_t s = 0u; s < rec->n_signals; s++) {
                nvmtl_sync_status sst = nvmtl_sync_retire_signal(
                    &rt->sync, rec->signals[s].event_id, rec->signals[s].value);
                if (sst == NVMTL_SYNC_OK) {
                    retired_now++;
                    rt->event_signals_retired++;
                }
            }
        } else if (rec->used) {
            if (write_idx != i) rt->pending_signals[qi][write_idx] = *rec;
            write_idx++;
        }
    }
    for (uint32_t i = write_idx; i < count; i++) {
        memset(&rt->pending_signals[qi][i], 0, sizeof(rt->pending_signals[qi][i]));
    }
    rt->pending_signal_count[qi] = write_idx;
    return retired_now;
}

static void sync_all_queue_retirements(nvmtl_native_core_runtime *rt,
                                       nvmtl_native_core_poll_result *out_res)
{
    for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
        nvmtl_native_queue_kind qk = (nvmtl_native_queue_kind)qi;
        uint64_t cseq = nvmtl_native_cmdsched_completed_seq(rt->cmdsched, qk);
        uint32_t s_ret = retire_queue_scratch_bos(rt, qk, cseq);
        uint32_t h_ret = retire_queue_heaps(rt, qk, cseq);
        uint32_t e_ret = retire_queue_signals(rt, qk, cseq);
        if (out_res) {
            out_res->scratch_bos_retired += s_ret;
            out_res->heap_entries_retired += h_ret;
            out_res->event_signals_retired += e_ret;
        }
    }
}

/* ---- Runtime Lifecycle ----------------------------------------------------------------------------------------- */

void nvmtl_native_core_runtime_config_init(nvmtl_native_core_runtime_config *cfg,
                                           nvmtl_native_transport_ops transport)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    nvmtl_native_device_config_init(&cfg->device_cfg, transport);
    cfg->isa_cache_require_wave32 = 1u;
    cfg->isa_cache_fsync_writes = 1u;
    cfg->isa_cache_auto_prewarm = 1;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_create(
    const nvmtl_native_core_runtime_config *cfg,
    nvmtl_native_core_runtime **out_rt)
{
    if (out_rt) *out_rt = NULL;
    if (!cfg || !out_rt || cfg->flags != 0u) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime *rt = (nvmtl_native_core_runtime *)calloc(1u, sizeof(*rt));
    if (!rt) return NVMTL_CORE_RT_ERR_NOMEM;

    rt->isa_require_wave32 = cfg->isa_cache_require_wave32 ? 1 : 0;

    /* 1. Initialize standalone native device. */
    nvmtl_native_status drc = nvmtl_native_device_create(&cfg->device_cfg, &rt->device);
    if (drc != NVMTL_NATIVE_OK) {
        free(rt);
        return map_device_status(drc);
    }

    /* 2. Initialize GFX + Compute multi-queue command scheduler. */
    nvmtl_native_cmdsched_config scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.device = rt->device;
    scfg.ring_slot_count = cfg->ring_slot_count;
    scfg.max_ib_dwords = cfg->max_ib_dwords;
    scfg.max_pinned_bos = cfg->max_pinned_bos;
    scfg.retire_depth = cfg->retire_depth;
    scfg.hang_timeout_threshold = cfg->hang_timeout_threshold;
    scfg.default_timeout_ns = cfg->default_timeout_ns;

    nvmtl_native_status src = nvmtl_native_cmdsched_create(&scfg, &rt->cmdsched);
    if (src != NVMTL_NATIVE_OK) {
        nvmtl_native_device_destroy(rt->device);
        free(rt);
        return map_device_status(src);
    }

    nvmtl_native_queue_info qi_info;
    if (nvmtl_native_cmdsched_get_queue_info(rt->cmdsched, NVMTL_NATIVE_QUEUE_GFX, &qi_info) == NVMTL_NATIVE_OK &&
        qi_info.max_ib_dwords > NVMTL_NATIVE_EOP_FENCE_DWORDS) {
        rt->max_user_ib_dwords = qi_info.max_ib_dwords - NVMTL_NATIVE_EOP_FENCE_DWORDS;
    } else {
        rt->max_user_ib_dwords = NVMTL_CORE_RT_DEFAULT_IB_CAP_DWORDS - NVMTL_NATIVE_EOP_FENCE_DWORDS;
    }
    rt->max_pinned_bos = cfg->max_pinned_bos ? cfg->max_pinned_bos : NVMTL_NATIVE_SCHED_DEFAULT_PINNED_BOS;
    if (rt->max_pinned_bos > NVMTL_CORE_RT_MAX_CMDBUF_PINNED_BOS)
        rt->max_pinned_bos = NVMTL_CORE_RT_MAX_CMDBUF_PINNED_BOS;
    rt->default_timeout_ns = cfg->default_timeout_ns ? cfg->default_timeout_ns : NVMTL_NATIVE_SCHED_DEFAULT_TIMEOUT_NS;

    /* 3. Initialize per-queue GFX11 scratch allocators (GFX & Compute). */
    const nvmtl_scratch_gpu_info *gpu_info = cfg->has_scratch_gpu_info ? &cfg->scratch_gpu_info : NULL;
    for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
        nvmtl_scratch_status sst = nvmtl_scratch_init(&rt->scratch[qi].alloc, gpu_info);
        if (sst != NVMTL_SCRATCH_OK) {
            nvmtl_native_core_runtime_destroy(rt);
            return NVMTL_CORE_RT_ERR_SCRATCH;
        }
        if (cfg->scratch_budget_bytes != 0ull) {
            sst = nvmtl_scratch_set_budget(&rt->scratch[qi].alloc, cfg->scratch_budget_bytes);
            if (sst != NVMTL_SCRATCH_OK) {
                nvmtl_native_core_runtime_destroy(rt);
                return NVMTL_CORE_RT_ERR_SCRATCH;
            }
        }
    }

    /* 4. Initialize cross-queue sync engine (GFX + Compute queues) & backing timeline page BO. */
    nvmtl_sync_engine_init(&rt->sync);
    if (nvmtl_sync_add_queue(&rt->sync, NVMTL_SYNC_DOMAIN_GFX,
                             &rt->sync_queue_idx[NVMTL_NATIVE_QUEUE_GFX]) != NVMTL_SYNC_OK ||
        nvmtl_sync_add_queue(&rt->sync, NVMTL_SYNC_DOMAIN_COMPUTE,
                             &rt->sync_queue_idx[NVMTL_NATIVE_QUEUE_COMPUTE]) != NVMTL_SYNC_OK) {
        nvmtl_native_core_runtime_destroy(rt);
        return NVMTL_CORE_RT_ERR_INVALID;
    }

    nvmtl_native_bo_info sync_bo_info;
    memset(&sync_bo_info, 0, sizeof(sync_bo_info));
    drc = nvmtl_native_device_bo_alloc(rt->device, NVMTL_CORE_RT_SYNC_BO_ALIGN,
                                       NVMTL_CORE_RT_SYNC_BO_ALIGN, NVMTL_NATIVE_BO_CPU_MAPPED,
                                       &rt->sync_mem_bo_handle, &sync_bo_info);
    if (drc != NVMTL_NATIVE_OK) {
        nvmtl_native_core_runtime_destroy(rt);
        return map_device_status(drc);
    }
    rt->sync_mem_gpu_va = sync_bo_info.gpu_va;
    rt->sync_mem_cpu = sync_bo_info.cpu_ptr;
    rt->sync_mem_size = sync_bo_info.size;
    if (sync_bo_info.cpu_ptr) {
        memset(sync_bo_info.cpu_ptr, 0, (size_t)sync_bo_info.size);
    }

    /* 5. Optional standalone GFX11 ISA disk cache + startup prewarm. */
    if (cfg->isa_cache_dir[0] != '\0') {
        nvmtl_isa_cache_config_t ccfg;
        nvmtl_isa_cache_config_init(&ccfg, cfg->isa_cache_dir);
        if (cfg->isa_cache_max_bytes != 0ull) ccfg.max_bytes = cfg->isa_cache_max_bytes;
        if (cfg->isa_cache_max_entries != 0u) ccfg.max_entries = cfg->isa_cache_max_entries;
        ccfg.require_wave32 = cfg->isa_cache_require_wave32 ? 1u : 0u;
        ccfg.fsync_writes = cfg->isa_cache_fsync_writes ? 1u : 0u;
        if (cfg->isa_cache_prewarm_max_keys != 0u) ccfg.prewarm_max_keys = cfg->isa_cache_prewarm_max_keys;

        nvmtl_isa_status_t ist = nvmtl_isa_cache_open(&ccfg, &rt->isa_cache);
        if (ist != NVMTL_ISA_OK) {
            nvmtl_native_core_runtime_destroy(rt);
            return NVMTL_CORE_RT_ERR_CACHE;
        }
        rt->isa_cache_enabled = 1;

        if (cfg->isa_cache_auto_prewarm) {
            nvmtl_isa_prewarm_report_t prep;
            memset(&prep, 0, sizeof(prep));
            (void)nvmtl_isa_cache_prewarm(rt->isa_cache, 0u, core_prewarm_cb, rt, &prep);
        }
    }

    *out_rt = rt;
    return NVMTL_CORE_RT_OK;
}

void nvmtl_native_core_runtime_destroy(nvmtl_native_core_runtime *rt)
{
    if (!rt) return;

    /* Best-effort completion poll if healthy so retired work cleans up normally before teardown. */
    if (rt->cmdsched && !nvmtl_native_cmdsched_is_quarantined(rt->cmdsched)) {
        (void)nvmtl_native_core_runtime_poll(rt, NULL);
    }

    /* Destroy scheduler first so all in-flight BO pins are released cleanly. */
    if (rt->cmdsched) {
        nvmtl_native_cmdsched_destroy(rt->cmdsched);
        rt->cmdsched = NULL;
    }

    /* Flush and close ISA disk cache (persists prewarm index). */
    if (rt->isa_cache) {
        (void)nvmtl_isa_cache_flush_index(rt->isa_cache);
        nvmtl_isa_cache_close(rt->isa_cache);
        rt->isa_cache = NULL;
        rt->isa_cache_enabled = 0;
    }

    /* Release every resident pipeline ISA BO. */
    for (uint32_t i = 0u; i < NVMTL_CORE_RT_MAX_PIPELINES; i++) {
        if (rt->pipelines[i].used && rt->pipelines[i].isa_bo_handle != 0ull && rt->device) {
            (void)nvmtl_native_device_bo_unref(rt->device, rt->pipelines[i].isa_bo_handle);
        }
        rt->pipelines[i].used = 0;
    }

    /* Release every heap backing BO (retiring remaining deferred entries logically). */
    for (uint32_t i = 0u; i < NVMTL_CORE_RT_MAX_HEAPS; i++) {
        if (rt->heaps[i].used) {
            (void)nvmtl_heap_complete_fence(&rt->heaps[i].heap, UINT64_MAX);
            if (rt->heaps[i].bo_handle != 0ull && rt->device) {
                (void)nvmtl_native_device_bo_unref(rt->device, rt->heaps[i].bo_handle);
            }
            rt->heaps[i].used = 0;
        }
    }

    /* Release active + deferred scratch BOs across both queues. */
    for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
        core_queue_scratch *qs = &rt->scratch[qi];
        if (qs->has_active_bo && qs->active_bo_handle != 0ull && rt->device) {
            (void)nvmtl_native_device_bo_unref(rt->device, qs->active_bo_handle);
            qs->has_active_bo = 0;
            qs->active_bo_handle = 0ull;
        }
        for (uint32_t r = 0u; r < qs->retired_bo_count; r++) {
            if (qs->retired_bos[r].used && qs->retired_bos[r].bo_handle != 0ull && rt->device) {
                (void)nvmtl_native_device_bo_unref(rt->device, qs->retired_bos[r].bo_handle);
            }
            qs->retired_bos[r].used = 0;
        }
        qs->retired_bo_count = 0u;
    }

    /* Release timeline sync memory page BO. */
    if (rt->sync_mem_bo_handle != 0ull && rt->device) {
        (void)nvmtl_native_device_bo_unref(rt->device, rt->sync_mem_bo_handle);
        rt->sync_mem_bo_handle = 0ull;
    }

    /* Destroy device last (guarantees zero leaked transport BOs). */
    if (rt->device) {
        nvmtl_native_device_destroy(rt->device);
        rt->device = NULL;
    }

    free(rt);
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_query_caps(
    const nvmtl_native_core_runtime *rt,
    nvmtl_native_device_caps *out_caps)
{
    if (!rt || !out_caps) return NVMTL_CORE_RT_ERR_INVALID;
    return map_device_status(nvmtl_native_device_query_caps(rt->device, out_caps));
}

int nvmtl_native_core_runtime_is_quarantined(const nvmtl_native_core_runtime *rt)
{
    if (!rt) return 0;
    return rt->quarantined ||
           (rt->device && nvmtl_native_device_is_quarantined(rt->device)) ||
           (rt->cmdsched && nvmtl_native_cmdsched_is_quarantined(rt->cmdsched));
}

int nvmtl_native_core_runtime_get_hang_diag(const nvmtl_native_core_runtime *rt,
                                            nvmtl_native_hang_diag *out_diag)
{
    if (!out_diag) return 0;
    memset(out_diag, 0, sizeof(*out_diag));
    if (!rt || !rt->cmdsched) return 0;
    return nvmtl_native_cmdsched_get_hang_diag(rt->cmdsched, out_diag);
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_quarantine(
    nvmtl_native_core_runtime *rt,
    nvmtl_native_queue_kind queue_kind,
    uint32_t reason_code)
{
    if (!rt || !valid_queue(queue_kind)) return NVMTL_CORE_RT_ERR_INVALID;
    nvmtl_native_status rc = nvmtl_native_cmdsched_quarantine(rt->cmdsched, queue_kind, reason_code);
    rt->quarantined = 1;
    return map_device_status(rc);
}

/* ---- Pipeline Resolution & ISA Disk Cache ---------------------------------------------------------------------- */

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_resolve_pipeline(
    nvmtl_native_core_runtime *rt,
    const nvmtl_isa_entry_meta_t *request_meta,
    nvmtl_native_core_compile_fn compile_fn,
    void *compile_ctx,
    uint64_t *out_pipeline_handle,
    nvmtl_native_core_pipeline_info *out_info)
{
    if (out_pipeline_handle) *out_pipeline_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!rt || !request_meta || !out_pipeline_handle) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    if (rt->isa_require_wave32 && request_meta->wave_size != 32u)
        return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_isa_cache_key_t key;
    if (nvmtl_isa_cache_compute_key(request_meta, &key) != NVMTL_ISA_OK)
        return NVMTL_CORE_RT_ERR_INVALID;

    rt->pipeline_resolutions++;

    /* 1. Resident in-memory table lookup (includes startup-prewarmed pipelines). */
    int existing = find_pipeline_by_key(rt, &key);
    if (existing >= 0) {
        core_pipeline_slot *slot = &rt->pipelines[(uint32_t)existing];
        if (slot->refcount < UINT32_MAX) slot->refcount++;
        rt->pipeline_resident_hits++;
        *out_pipeline_handle = make_handle(slot->generation, (uint32_t)existing);
        fill_pipeline_info(slot, (uint32_t)existing, out_info);
        return NVMTL_CORE_RT_OK;
    }

    /* 2. On-disk standalone ISA cache lookup (if enabled). */
    if (rt->isa_cache_enabled && rt->isa_cache) {
        nvmtl_isa_entry_meta_t loaded_meta;
        uint8_t *code = NULL;
        size_t code_size = 0u;
        uint8_t *res = NULL;
        size_t res_size = 0u;
        memset(&loaded_meta, 0, sizeof(loaded_meta));

        nvmtl_isa_status_t ist = nvmtl_isa_cache_load(
            rt->isa_cache, request_meta, &loaded_meta, &code, &code_size, &res, &res_size);
        if (ist == NVMTL_ISA_OK && code && code_size > 0u) {
            uint32_t slot_idx = 0u;
            nvmtl_native_core_runtime_status rst = install_pipeline_entry(
                rt, &key, &loaded_meta, code, code_size, 1, 0, &slot_idx);
            nvmtl_isa_cache_free_buffers(code, res);
            if (rst != NVMTL_CORE_RT_OK) return rst;

            rt->pipeline_disk_cache_hits++;
            *out_pipeline_handle = make_handle(rt->pipelines[slot_idx].generation, slot_idx);
            fill_pipeline_info(&rt->pipelines[slot_idx], slot_idx, out_info);
            return NVMTL_CORE_RT_OK;
        }
        nvmtl_isa_cache_free_buffers(code, res);
        rt->pipeline_disk_cache_misses++;
    } else {
        rt->pipeline_disk_cache_misses++;
    }

    /* 3. Cache miss -> invoke pluggable compiler callback. */
    if (!compile_fn) {
        rt->pipeline_compile_failures++;
        return NVMTL_CORE_RT_ERR_COMPILE;
    }

    nvmtl_isa_entry_meta_t compiled_meta = *request_meta;
    uint8_t *code = NULL;
    size_t code_size = 0u;
    uint8_t *resources = NULL;
    size_t resource_size = 0u;

    rt->pipeline_compile_calls++;
    int crc = compile_fn(compile_ctx, request_meta, &compiled_meta,
                         &code, &code_size, &resources, &resource_size);
    if (crc != 0 || !code || code_size == 0u || code_size > NVMTL_ISA_MAX_CODE_BYTES) {
        free(code);
        free(resources);
        rt->pipeline_compile_failures++;
        return NVMTL_CORE_RT_ERR_COMPILE;
    }

    /* Ensure key preimage consistency with request_meta. */
    nvmtl_isa_cache_key_t verify_key;
    if (nvmtl_isa_cache_compute_key(&compiled_meta, &verify_key) != NVMTL_ISA_OK ||
        memcmp(verify_key.bytes, key.bytes, NVMTL_ISA_SHA256_BYTES) != 0) {
        free(code);
        free(resources);
        rt->pipeline_compile_failures++;
        return NVMTL_CORE_RT_ERR_COMPILE;
    }

    /* Persist atomically into standalone ISA disk cache (best-effort/fail-closed check). */
    if (rt->isa_cache_enabled && rt->isa_cache) {
        nvmtl_isa_status_t sst = nvmtl_isa_cache_store(
            rt->isa_cache, &compiled_meta, code, code_size, resources, resource_size);
        if (sst != NVMTL_ISA_OK) {
            free(code);
            free(resources);
            return NVMTL_CORE_RT_ERR_CACHE;
        }
    }

    uint32_t slot_idx = 0u;
    nvmtl_native_core_runtime_status rst = install_pipeline_entry(
        rt, &key, &compiled_meta, code, code_size, 0, 0, &slot_idx);
    free(code);
    free(resources);
    if (rst != NVMTL_CORE_RT_OK) return rst;

    *out_pipeline_handle = make_handle(rt->pipelines[slot_idx].generation, slot_idx);
    fill_pipeline_info(&rt->pipelines[slot_idx], slot_idx, out_info);
    return NVMTL_CORE_RT_OK;
}

static core_pipeline_slot *lookup_pipeline(const nvmtl_native_core_runtime *rt,
                                           uint64_t handle, uint32_t *out_idx)
{
    uint32_t gen = 0u, idx = 0u;
    if (!rt || !decode_handle(handle, NVMTL_CORE_RT_MAX_PIPELINES, &gen, &idx)) return NULL;
    const core_pipeline_slot *s = &rt->pipelines[idx];
    if (!s->used || s->generation != gen) return NULL;
    if (out_idx) *out_idx = idx;
    return (core_pipeline_slot *)s;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_get_pipeline_info(
    const nvmtl_native_core_runtime *rt,
    uint64_t pipeline_handle,
    nvmtl_native_core_pipeline_info *out_info)
{
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!rt || !out_info) return NVMTL_CORE_RT_ERR_INVALID;
    uint32_t idx = 0u;
    core_pipeline_slot *slot = lookup_pipeline(rt, pipeline_handle, &idx);
    if (!slot) return NVMTL_CORE_RT_ERR_NOT_FOUND;
    fill_pipeline_info(slot, idx, out_info);
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_release_pipeline(
    nvmtl_native_core_runtime *rt,
    uint64_t pipeline_handle)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    uint32_t idx = 0u;
    core_pipeline_slot *slot = lookup_pipeline(rt, pipeline_handle, &idx);
    if (!slot) return NVMTL_CORE_RT_ERR_NOT_FOUND;

    if (slot->refcount > 1u) {
        slot->refcount--;
        return NVMTL_CORE_RT_OK;
    }

    /* Unref ISA BO: if still pinned by an in-flight cmdbuf, nvmtl_native_device defers physical free. */
    if (slot->isa_bo_handle != 0ull) {
        (void)nvmtl_native_device_bo_unref(rt->device, slot->isa_bo_handle);
    }
    uint32_t gen = slot->generation;
    memset(slot, 0, sizeof(*slot));
    slot->generation = gen;
    return NVMTL_CORE_RT_OK;
}

/* ---- MTLHeap Management ---------------------------------------------------------------------------------------- */

static core_heap_slot *lookup_heap(const nvmtl_native_core_runtime *rt,
                                   uint64_t handle, uint32_t *out_idx)
{
    uint32_t gen = 0u, idx = 0u;
    if (!rt || !decode_handle(handle, NVMTL_CORE_RT_MAX_HEAPS, &gen, &idx)) return NULL;
    const core_heap_slot *hs = &rt->heaps[idx];
    if (!hs->used || hs->generation != gen) return NULL;
    if (out_idx) *out_idx = idx;
    return (core_heap_slot *)hs;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_create_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t size_bytes,
    uint64_t align_bytes,
    uint32_t bo_flags,
    nvmtl_heap_type type,
    nvmtl_native_queue_kind owner_queue,
    uint64_t *out_heap_handle,
    nvmtl_native_core_heap_info *out_info)
{
    if (out_heap_handle) *out_heap_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!rt || !out_heap_handle || !valid_queue(owner_queue) || size_bytes == 0ull)
        return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    int free_idx = -1;
    for (uint32_t i = 0u; i < NVMTL_CORE_RT_MAX_HEAPS; i++) {
        if (!rt->heaps[i].used) { free_idx = (int)i; break; }
    }
    if (free_idx < 0) return NVMTL_CORE_RT_ERR_CAPACITY;

    uint64_t eff_align = align_bytes ? align_bytes : NVMTL_NATIVE_TILED_ALIGN;
    uint64_t bo_handle = 0ull;
    nvmtl_native_bo_info bo_info;
    memset(&bo_info, 0, sizeof(bo_info));
    nvmtl_native_status drc = nvmtl_native_device_bo_alloc(
        rt->device, size_bytes, eff_align, bo_flags, &bo_handle, &bo_info);
    if (drc != NVMTL_NATIVE_OK) {
        sync_quarantine_state(rt);
        return map_device_status(drc);
    }

    core_heap_slot *hs = &rt->heaps[(uint32_t)free_idx];
    uint32_t gen = next_gen(hs->generation);
    memset(hs, 0, sizeof(*hs));
    nvmtl_heap_status hst = nvmtl_heap_init(&hs->heap, bo_info.gpu_va, bo_info.size, type);
    if (hst != NVMTL_HEAP_OK) {
        (void)nvmtl_native_device_bo_unref(rt->device, bo_handle);
        hs->generation = gen;
        return map_heap_status(hst);
    }

    /* Synchronize heap's initial completed_fence with its owner queue's current completed sequence. */
    uint64_t cur_completed = nvmtl_native_cmdsched_completed_seq(rt->cmdsched, owner_queue);
    if (cur_completed > 0ull) {
        (void)nvmtl_heap_complete_fence(&hs->heap, cur_completed);
    }

    hs->used = 1;
    hs->generation = gen;
    hs->bo_handle = bo_handle;
    hs->owner_queue = owner_queue;

    uint64_t h = make_handle(gen, (uint32_t)free_idx);
    *out_heap_handle = h;
    if (out_info) {
        out_info->handle = h;
        out_info->bo_handle = bo_handle;
        out_info->base_va = bo_info.gpu_va;
        out_info->total_bytes = bo_info.size;
        out_info->type = type;
        out_info->owner_queue = owner_queue;
    }
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_destroy_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    uint32_t idx = 0u;
    core_heap_slot *hs = lookup_heap(rt, heap_handle, &idx);
    if (!hs) return NVMTL_CORE_RT_ERR_NOT_FOUND;

    /* Unref backing BO: if still pinned by an in-flight cmdbuf, nvmtl_native_device defers physical free until EOP. */
    if (hs->bo_handle != 0ull) {
        (void)nvmtl_native_device_bo_unref(rt->device, hs->bo_handle);
    }
    uint32_t gen = hs->generation;
    memset(hs, 0, sizeof(*hs));
    hs->generation = gen;
    return NVMTL_CORE_RT_OK;
}

static uint64_t next_owner_fence(const nvmtl_native_core_runtime *rt, nvmtl_native_queue_kind qk)
{
    uint64_t last = nvmtl_native_cmdsched_last_submitted_seq(rt->cmdsched, qk);
    return (last < UINT64_MAX) ? (last + 1ull) : UINT64_MAX;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_alloc_from_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint64_t size_bytes,
    uint32_t align_bytes,
    nvmtl_heap_hazard_mode hazard,
    nvmtl_native_core_heap_alloc *out_alloc)
{
    if (out_alloc) memset(out_alloc, 0, sizeof(*out_alloc));
    if (!rt || !out_alloc) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    core_heap_slot *hs = lookup_heap(rt, heap_handle, NULL);
    if (!hs) return NVMTL_CORE_RT_ERR_NOT_FOUND;

    uint64_t fence = next_owner_fence(rt, hs->owner_queue);
    nvmtl_heap_alloc_info info;
    nvmtl_heap_status hst = nvmtl_heap_alloc(&hs->heap, size_bytes, align_bytes, hazard, fence, &info);
    if (hst != NVMTL_HEAP_OK) return map_heap_status(hst);

    out_alloc->heap_handle = heap_handle;
    out_alloc->backing_bo_handle = hs->bo_handle;
    out_alloc->alloc_id = info.id;
    out_alloc->info = info;
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_alloc_placement_from_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint64_t offset_bytes,
    uint64_t size_bytes,
    uint32_t align_bytes,
    nvmtl_heap_hazard_mode hazard,
    nvmtl_native_core_heap_alloc *out_alloc)
{
    if (out_alloc) memset(out_alloc, 0, sizeof(*out_alloc));
    if (!rt || !out_alloc) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    core_heap_slot *hs = lookup_heap(rt, heap_handle, NULL);
    if (!hs) return NVMTL_CORE_RT_ERR_NOT_FOUND;

    uint64_t fence = next_owner_fence(rt, hs->owner_queue);
    nvmtl_heap_alloc_info info;
    nvmtl_heap_status hst = nvmtl_heap_alloc_placement(
        &hs->heap, offset_bytes, size_bytes, align_bytes, hazard, fence, &info);
    if (hst != NVMTL_HEAP_OK) return map_heap_status(hst);

    out_alloc->heap_handle = heap_handle;
    out_alloc->backing_bo_handle = hs->bo_handle;
    out_alloc->alloc_id = info.id;
    out_alloc->info = info;
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_heap_make_aliasable(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint32_t alloc_id)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    core_heap_slot *hs = lookup_heap(rt, heap_handle, NULL);
    if (!hs) return NVMTL_CORE_RT_ERR_NOT_FOUND;
    return map_heap_status(nvmtl_heap_make_aliasable(&hs->heap, alloc_id));
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_heap_mark_used(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint32_t alloc_id,
    uint64_t fence_seq)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    core_heap_slot *hs = lookup_heap(rt, heap_handle, NULL);
    if (!hs) return NVMTL_CORE_RT_ERR_NOT_FOUND;
    return map_heap_status(nvmtl_heap_use(&hs->heap, alloc_id, fence_seq));
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_free_to_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint32_t alloc_id)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    core_heap_slot *hs = lookup_heap(rt, heap_handle, NULL);
    if (!hs) return NVMTL_CORE_RT_ERR_NOT_FOUND;
    return map_heap_status(nvmtl_heap_free(&hs->heap, alloc_id));
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_get_heap_stats(
    const nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    nvmtl_heap_stats *out_stats)
{
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
    if (!rt || !out_stats) return NVMTL_CORE_RT_ERR_INVALID;
    core_heap_slot *hs = lookup_heap(rt, heap_handle, NULL);
    if (!hs) return NVMTL_CORE_RT_ERR_NOT_FOUND;
    nvmtl_heap_get_stats(&hs->heap, out_stats);
    return NVMTL_CORE_RT_OK;
}

/* ---- Events & Fences ------------------------------------------------------------------------------------------- */

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_create_event(
    nvmtl_native_core_runtime *rt,
    uint32_t *out_event_id,
    uint64_t *out_gpu_va)
{
    if (out_event_id) *out_event_id = 0u;
    if (out_gpu_va) *out_gpu_va = 0ull;
    if (!rt || !out_event_id) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    uint64_t offset = (uint64_t)rt->next_sync_slot * 64ull;
    if (offset + 64ull > NVMTL_CORE_RT_SYNC_BO_ALIGN) return NVMTL_CORE_RT_ERR_CAPACITY;
    uint64_t va = rt->sync_mem_gpu_va + offset;

    uint32_t eid = 0u;
    nvmtl_sync_status sst = nvmtl_sync_add_event(&rt->sync, va, &eid);
    if (sst != NVMTL_SYNC_OK) return map_sync_status(sst);

    rt->next_sync_slot++;
    *out_event_id = eid;
    if (out_gpu_va) *out_gpu_va = va;
    return NVMTL_CORE_RT_OK;
}

static void core_sync_mem_write_u64(nvmtl_native_core_runtime *rt, uint32_t event_id, uint64_t value)
{
    if (!rt || !rt->sync_mem_cpu || event_id >= NVMTL_SYNC_MAX_EVENTS) return;
    const nvmtl_sync_event *ev = &rt->sync.events[event_id];
    if (!ev->used || ev->gpu_va < rt->sync_mem_gpu_va) return;
    const uint64_t offset = ev->gpu_va - rt->sync_mem_gpu_va;
    if (offset > rt->sync_mem_size || rt->sync_mem_size - offset < sizeof(uint64_t) || (offset & 7ull) != 0ull)
        return;
    uint64_t *slot = (uint64_t *)((uint8_t *)rt->sync_mem_cpu + offset);
    __atomic_store_n(slot, value, __ATOMIC_RELEASE);
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_host_signal_event(
    nvmtl_native_core_runtime *rt,
    uint32_t event_id,
    uint64_t value)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;
    const nvmtl_sync_status sst = nvmtl_sync_host_signal(&rt->sync, event_id, value);
    if (sst == NVMTL_SYNC_OK) core_sync_mem_write_u64(rt, event_id, value);
    return map_sync_status(sst);
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_host_signal_event_safe(
    nvmtl_native_core_runtime *rt,
    uint32_t event_id,
    uint64_t value,
    int *out_advanced)
{
    if (out_advanced) *out_advanced = 0;
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;
    int advanced = 0;
    const nvmtl_sync_status sst = nvmtl_sync_host_complete_or_signal(&rt->sync, event_id, value, &advanced);
    if (sst == NVMTL_SYNC_OK && advanced) core_sync_mem_write_u64(rt, event_id, value);
    if (out_advanced) *out_advanced = advanced;
    return map_sync_status(sst);
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_get_event_state(
    const nvmtl_native_core_runtime *rt,
    uint32_t event_id,
    uint64_t *out_signaled,
    uint64_t *out_completed)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    return map_sync_status(nvmtl_sync_get_event_state(&rt->sync, event_id, out_signaled, out_completed));
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_create_fence(
    nvmtl_native_core_runtime *rt,
    uint32_t *out_fence_id,
    uint64_t *out_gpu_va)
{
    if (out_fence_id) *out_fence_id = 0u;
    if (out_gpu_va) *out_gpu_va = 0ull;
    if (!rt || !out_fence_id) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    uint64_t offset = (uint64_t)rt->next_sync_slot * 64ull;
    if (offset + 64ull > NVMTL_CORE_RT_SYNC_BO_ALIGN) return NVMTL_CORE_RT_ERR_CAPACITY;
    uint64_t va = rt->sync_mem_gpu_va + offset;

    uint32_t fid = 0u;
    nvmtl_sync_status sst = nvmtl_sync_add_fence(&rt->sync, va, &fid);
    if (sst != NVMTL_SYNC_OK) return map_sync_status(sst);

    rt->next_sync_slot++;
    *out_fence_id = fid;
    if (out_gpu_va) *out_gpu_va = va;
    return NVMTL_CORE_RT_OK;
}

/* ---- Direct Device BO Helpers ---------------------------------------------------------------------------------- */

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_bo_alloc(
    nvmtl_native_core_runtime *rt,
    uint64_t size,
    uint64_t align,
    uint32_t flags,
    uint64_t *out_handle,
    nvmtl_native_bo_info *out_info)
{
    if (out_handle) *out_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!rt || !out_handle) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    nvmtl_native_status drc = nvmtl_native_device_bo_alloc(
        rt->device, size, align, flags, out_handle, out_info);
    if (drc != NVMTL_NATIVE_OK) sync_quarantine_state(rt);
    return map_device_status(drc);
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_bo_unref(
    nvmtl_native_core_runtime *rt,
    uint64_t handle)
{
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;
    return map_device_status(nvmtl_native_device_bo_unref(rt->device, handle));
}

/* ---- Command Buffer Recording & Helpers ------------------------------------------------------------------------ */

static nvmtl_native_core_runtime_status cmdbuf_pin_bo_unique(nvmtl_native_core_cmdbuf *cb,
                                                             uint64_t bo_handle)
{
    if (!cb || bo_handle == 0ull) return NVMTL_CORE_RT_ERR_INVALID;
    for (uint32_t i = 0u; i < cb->n_pinned_bos; i++) {
        if (cb->pinned_bos[i] == bo_handle) return NVMTL_CORE_RT_OK;
    }
    if (cb->n_pinned_bos >= cb->rt->max_pinned_bos ||
        cb->n_pinned_bos >= NVMTL_CORE_RT_MAX_CMDBUF_PINNED_BOS) {
        return NVMTL_CORE_RT_ERR_CAPACITY;
    }
    /* Validate handle exists before accepting it. */
    nvmtl_native_bo_info info;
    nvmtl_native_status drc = nvmtl_native_device_bo_get(cb->rt->device, bo_handle, &info);
    if (drc != NVMTL_NATIVE_OK) return map_device_status(drc);

    cb->pinned_bos[cb->n_pinned_bos++] = bo_handle;
    return NVMTL_CORE_RT_OK;
}

static nvmtl_native_core_runtime_status cmdbuf_append_dwords(nvmtl_native_core_cmdbuf *cb,
                                                             const uint32_t *dw,
                                                             uint32_t count)
{
    if (!cb || !dw || count == 0u) return NVMTL_CORE_RT_ERR_INVALID;
    if (count > cb->ib_cap - cb->ib_len) return NVMTL_CORE_RT_ERR_CAPACITY;
    memcpy(cb->ib + cb->ib_len, dw, (size_t)count * sizeof(uint32_t));
    cb->ib_len += count;
    return NVMTL_CORE_RT_OK;
}

static nvmtl_native_core_runtime_status cmdbuf_check_open(nvmtl_native_core_cmdbuf *cb)
{
    if (!cb || !cb->rt) return NVMTL_CORE_RT_ERR_INVALID;
    if (cb->ended || cb->committed) return NVMTL_CORE_RT_ERR_INVALID;
    return check_not_quarantined(cb->rt);
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_begin(
    nvmtl_native_core_runtime *rt,
    nvmtl_native_queue_kind queue_kind,
    nvmtl_native_core_cmdbuf **out_cb)
{
    if (out_cb) *out_cb = NULL;
    if (!rt || !out_cb || !valid_queue(queue_kind)) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    nvmtl_native_core_cmdbuf *cb = (nvmtl_native_core_cmdbuf *)calloc(1u, sizeof(*cb));
    if (!cb) return NVMTL_CORE_RT_ERR_NOMEM;

    cb->ib_cap = rt->max_user_ib_dwords;
    cb->ib = (uint32_t *)calloc((size_t)cb->ib_cap, sizeof(uint32_t));
    if (!cb->ib) {
        free(cb);
        return NVMTL_CORE_RT_ERR_NOMEM;
    }

    cb->rt = rt;
    cb->queue_kind = queue_kind;
    cb->provisional_seq = next_owner_fence(rt, queue_kind);
    rt->cmdbufs_created++;
    *out_cb = cb;
    return NVMTL_CORE_RT_OK;
}

void nvmtl_native_core_cmdbuf_destroy(nvmtl_native_core_cmdbuf *cb)
{
    if (!cb) return;
    free(cb->ib);
    cb->ib = NULL;
    free(cb);
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_set_dependency(
    nvmtl_native_core_cmdbuf *cb,
    nvmtl_native_queue_kind dep_queue,
    uint64_t dep_seq)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;
    if ((unsigned)dep_queue >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT ||
        dep_queue == cb->queue_kind || dep_seq == 0ull)
        return NVMTL_CORE_RT_ERR_INVALID;
    cb->has_dep = 1;
    cb->dep_queue = dep_queue;
    cb->dep_seq = dep_seq;
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_wait_event(
    nvmtl_native_core_cmdbuf *cb,
    uint32_t event_id,
    uint64_t value,
    uint64_t mask64,
    uint32_t poll_interval)
{
    /* 2. Check if another queue holds a pending committed signal satisfying this wait,
     * and ensure no cycle exists before mutating sync state. */
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;

    uint32_t eff_poll = poll_interval ? poll_interval : NVMTL_SYNC_WAIT_POLL_DEFAULT;
    uint64_t eff_mask = mask64 ? mask64 : UINT64_MAX;
    uint32_t sq = cb->rt->sync_queue_idx[(uint32_t)cb->queue_kind];

    uint32_t tmp[NVMTL_SYNC_WAIT_REG_MEM64_DWORDS];
    size_t n = 0u;
    nvmtl_sync_status sst = nvmtl_sync_queue_wait(
        &cb->rt->sync, sq, event_id, value, eff_mask, eff_poll,
        tmp, NVMTL_SYNC_WAIT_REG_MEM64_DWORDS, &n);
    if (sst != NVMTL_SYNC_OK) return map_sync_status(sst);

    st = cmdbuf_pin_bo_unique(cb, cb->rt->sync_mem_bo_handle);
    if (st != NVMTL_CORE_RT_OK) return st;

    st = cmdbuf_append_dwords(cb, tmp, (uint32_t)n);
    if (st != NVMTL_CORE_RT_OK) return st;

    /* Note: The GPU-side WAIT_REG_MEM / WAIT_REG_MEM64 packet handles cross-queue
     * synchronization on the hardware ring, so both queues can have in-flight work
     * concurrently without blocking the host submission thread. */
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_signal_event(
    nvmtl_native_core_cmdbuf *cb,
    uint32_t event_id,
    uint64_t value,
    nvmtl_sync_signal_type signal_type)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;

    if (cb->n_encoded_signals >= NVMTL_CORE_RT_MAX_CMDBUF_SIGNALS)
        return NVMTL_CORE_RT_ERR_CAPACITY;

    uint32_t sq = cb->rt->sync_queue_idx[(uint32_t)cb->queue_kind];
    uint32_t tmp[NVMTL_SYNC_SIGNAL_DWORDS];
    size_t n = 0u;
    nvmtl_sync_status sst = nvmtl_sync_queue_signal(
        &cb->rt->sync, sq, event_id, value, signal_type,
        tmp, NVMTL_SYNC_SIGNAL_DWORDS, &n);
    if (sst != NVMTL_SYNC_OK) return map_sync_status(sst);

    st = cmdbuf_pin_bo_unique(cb, cb->rt->sync_mem_bo_handle);
    if (st != NVMTL_CORE_RT_OK) return st;

    st = cmdbuf_append_dwords(cb, tmp, (uint32_t)n);
    if (st != NVMTL_CORE_RT_OK) return st;

    cb->encoded_signals[cb->n_encoded_signals].event_id = event_id;
    cb->encoded_signals[cb->n_encoded_signals].value = value;
    cb->n_encoded_signals++;
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_update_fence(
    nvmtl_native_core_cmdbuf *cb,
    uint32_t fence_id)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;

    uint32_t sq = cb->rt->sync_queue_idx[(uint32_t)cb->queue_kind];
    uint32_t tmp[NVMTL_SYNC_FENCE_DWORDS_GFX];
    size_t n = 0u;
    nvmtl_sync_status sst = nvmtl_sync_queue_fence(
        &cb->rt->sync, sq, fence_id, 1, tmp, NVMTL_SYNC_FENCE_DWORDS_GFX, &n);
    if (sst != NVMTL_SYNC_OK) return map_sync_status(sst);

    return cmdbuf_append_dwords(cb, tmp, (uint32_t)n);
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_wait_fence(
    nvmtl_native_core_cmdbuf *cb,
    uint32_t fence_id)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;

    uint32_t sq = cb->rt->sync_queue_idx[(uint32_t)cb->queue_kind];
    uint32_t tmp[NVMTL_SYNC_FENCE_DWORDS_GFX];
    size_t n = 0u;
    nvmtl_sync_status sst = nvmtl_sync_queue_fence(
        &cb->rt->sync, sq, fence_id, 0, tmp, NVMTL_SYNC_FENCE_DWORDS_GFX, &n);
    if (sst != NVMTL_SYNC_OK) return map_sync_status(sst);

    return cmdbuf_append_dwords(cb, tmp, (uint32_t)n);
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_bind_pipeline(
    nvmtl_native_core_cmdbuf *cb,
    uint64_t pipeline_handle,
    uint32_t requested_waves)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;

    nvmtl_native_core_runtime *rt = cb->rt;
    core_pipeline_slot *pipe = lookup_pipeline(rt, pipeline_handle, NULL);
    if (!pipe) return NVMTL_CORE_RT_ERR_NOT_FOUND;

    /* 1. Pin pipeline ISA BO for EOP lifetime. */
    st = cmdbuf_pin_bo_unique(cb, pipe->isa_bo_handle);
    if (st != NVMTL_CORE_RT_OK) return st;

    /* 2. Inspect pipeline scratch requirement & grow queue scratch ring on demand. */
    core_queue_scratch *qs = &rt->scratch[(uint32_t)cb->queue_kind];
    nvmtl_scratch_binding binding;
    memset(&binding, 0, sizeof(binding));

    if (pipe->scratch_bytes_per_wave > 0u) {
        uint64_t req_bytes = 0ull;
        uint32_t req_stride = 0u;
        uint32_t req_waves = 0u;
        nvmtl_scratch_status sst = nvmtl_scratch_required_bytes(
            &qs->alloc.gpu, pipe->scratch_bytes_per_wave, requested_waves,
            &req_bytes, &req_stride, &req_waves);
        if (sst != NVMTL_SCRATCH_OK) return NVMTL_CORE_RT_ERR_SCRATCH;

        int need_grow = (!qs->alloc.has_active) ||
                        (req_stride > qs->alloc.active.stride_bytes) ||
                        (req_waves > qs->alloc.active.waves);

        if (!need_grow) {
            sst = nvmtl_scratch_acquire(&qs->alloc, pipe->scratch_bytes_per_wave, requested_waves,
                                        0ull, 0ull, cb->provisional_seq, &binding);
            if (sst != NVMTL_SCRATCH_OK) return NVMTL_CORE_RT_ERR_SCRATCH;
            if (cb->provisional_seq > qs->active_bound_fence)
                qs->active_bound_fence = cb->provisional_seq;
        } else {
            /* Ensure space in retired BO tracker if old active BO needs deferred retirement. */
            uint64_t completed = nvmtl_native_cmdsched_completed_seq(rt->cmdsched, cb->queue_kind);
            int defer_old = qs->has_active_bo && (qs->active_bound_fence > completed);
            if (defer_old && qs->retired_bo_count >= NVMTL_SCRATCH_MAX_RETIRED)
                return NVMTL_CORE_RT_ERR_CAPACITY;

            uint64_t alloc_bytes = align_up_u64(req_bytes, NVMTL_CORE_RT_SCRATCH_BO_ALIGN);
            if (alloc_bytes == 0ull) return NVMTL_CORE_RT_ERR_SCRATCH;
            if (alloc_bytes > qs->alloc.budget_bytes) {
                /* Fall back to 256B-aligned exact size if page rounding exceeded budget. */
                alloc_bytes = align_up_u64(req_bytes, NVMTL_SCRATCH_ALIGN_BYTES);
            }

            uint64_t new_bo_handle = 0ull;
            nvmtl_native_bo_info new_bo_info;
            memset(&new_bo_info, 0, sizeof(new_bo_info));
            nvmtl_native_status drc = nvmtl_native_device_bo_alloc(
                rt->device, alloc_bytes, NVMTL_CORE_RT_SCRATCH_BO_ALIGN,
                0u, &new_bo_handle, &new_bo_info);
            if (drc != NVMTL_NATIVE_OK) {
                sync_quarantine_state(rt);
                return map_device_status(drc);
            }

            sst = nvmtl_scratch_acquire(&qs->alloc, pipe->scratch_bytes_per_wave, requested_waves,
                                        new_bo_info.gpu_va, new_bo_info.size,
                                        cb->provisional_seq, &binding);
            if (sst != NVMTL_SCRATCH_OK) {
                (void)nvmtl_native_device_bo_unref(rt->device, new_bo_handle);
                return NVMTL_CORE_RT_ERR_SCRATCH;
            }

            /* Defer or free the replaced scratch BO. */
            if (qs->has_active_bo) {
                if (defer_old) {
                    core_scratch_bo_retire *slot = &qs->retired_bos[qs->retired_bo_count++];
                    slot->used = 1;
                    slot->bo_handle = qs->active_bo_handle;
                    slot->gpu_va = qs->active_bo_va;
                    slot->size_bytes = qs->active_bo_size;
                    slot->retire_fence = qs->active_bound_fence;
                } else {
                    (void)nvmtl_native_device_bo_unref(rt->device, qs->active_bo_handle);
                    rt->scratch_bos_retired++;
                }
            }

            qs->has_active_bo = 1;
            qs->active_bo_handle = new_bo_handle;
            qs->active_bo_va = new_bo_info.gpu_va;
            qs->active_bo_size = new_bo_info.size;
            qs->active_bound_fence = cb->provisional_seq;
            rt->scratch_growth_events++;
            rt->scratch_bos_allocated++;
        }

        /* Pin active scratch BO so it remains alive across this IB's EOP. */
        st = cmdbuf_pin_bo_unique(cb, qs->active_bo_handle);
        if (st != NVMTL_CORE_RT_OK) return st;
        cb->bound_scratch_bo = 1;
    } else {
        /* Scratch-free pipeline: emit disabled binding (zero TMPRING/base) without touching active BO. */
        (void)nvmtl_scratch_acquire(&qs->alloc, 0u, 0u, 0ull, 0ull, 0ull, &binding);
    }

    /* 3. Emit GFX11 SPI_TMPRING_SIZE / COMPUTE_TMPRING_SIZE + scratch base PM4 packets. */
    uint32_t pm4[NVMTL_SCRATCH_COMPUTE_CONFIG_DWORDS];
    size_t ndw = 0u;
    nvmtl_scratch_status est = (cb->queue_kind == NVMTL_NATIVE_QUEUE_GFX)
        ? nvmtl_scratch_emit_gfx_config(&binding, pm4, sizeof(pm4) / sizeof(pm4[0]), &ndw)
        : nvmtl_scratch_emit_compute_config(&binding, pm4, sizeof(pm4) / sizeof(pm4[0]), &ndw);
    if (est != NVMTL_SCRATCH_OK) return NVMTL_CORE_RT_ERR_SCRATCH;

    return cmdbuf_append_dwords(cb, pm4, (uint32_t)ndw);
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_pin_bo(
    nvmtl_native_core_cmdbuf *cb,
    uint64_t bo_handle)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;
    return cmdbuf_pin_bo_unique(cb, bo_handle);
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_use_heap_alloc(
    nvmtl_native_core_cmdbuf *cb,
    uint64_t heap_handle,
    uint32_t alloc_id)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;

    core_heap_slot *hs = lookup_heap(cb->rt, heap_handle, NULL);
    if (!hs) return NVMTL_CORE_RT_ERR_NOT_FOUND;

    nvmtl_heap_alloc_info info;
    nvmtl_heap_status hst = nvmtl_heap_lookup(&hs->heap, alloc_id, &info);
    if (hst != NVMTL_HEAP_OK) return map_heap_status(hst);

    st = cmdbuf_pin_bo_unique(cb, hs->bo_handle);
    if (st != NVMTL_CORE_RT_OK) return st;

    if (cb->n_heap_refs >= NVMTL_CORE_RT_MAX_CMDBUF_PINNED_BOS)
        return NVMTL_CORE_RT_ERR_CAPACITY;
    cb->heap_refs[cb->n_heap_refs].heap_handle = heap_handle;
    cb->heap_refs[cb->n_heap_refs].alloc_id = alloc_id;
    cb->n_heap_refs++;
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(
    nvmtl_native_core_cmdbuf *cb,
    const uint32_t *dwords,
    uint32_t count)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;
    if (!validate_pm4_stream(dwords, count)) return NVMTL_CORE_RT_ERR_MALFORMED_PM4;
    return cmdbuf_append_dwords(cb, dwords, count);
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_end(
    nvmtl_native_core_cmdbuf *cb)
{
    nvmtl_native_core_runtime_status st = cmdbuf_check_open(cb);
    if (st != NVMTL_CORE_RT_OK) return st;
    if (cb->ib_len == 0u || !validate_pm4_stream(cb->ib, cb->ib_len))
        return NVMTL_CORE_RT_ERR_MALFORMED_PM4;
    cb->ended = 1;
    return NVMTL_CORE_RT_OK;
}

static core_submit_cb_ctx *alloc_cb_ctx(nvmtl_native_core_runtime *rt,
                                        nvmtl_native_core_cmdbuf_cb user_cb,
                                        void *user_ctx)
{
    uint32_t cap = (uint32_t)(sizeof(rt->cb_slots) / sizeof(rt->cb_slots[0]));
    for (uint32_t i = 0u; i < cap; i++) {
        if (!rt->cb_slots[i].used) {
            rt->cb_slots[i].used = 1;
            rt->cb_slots[i].rt = rt;
            rt->cb_slots[i].user_cb = user_cb;
            rt->cb_slots[i].user_ctx = user_ctx;
            return &rt->cb_slots[i];
        }
    }
    return NULL;
}

static void core_sched_cb_trampoline(void *user_ctx,
                                     nvmtl_native_queue_kind queue_kind,
                                     uint64_t submit_seq,
                                     nvmtl_native_status status)
{
    core_submit_cb_ctx *ctx = (core_submit_cb_ctx *)user_ctx;
    if (!ctx) return;
    nvmtl_native_core_cmdbuf_cb cb = ctx->user_cb;
    void *u = ctx->user_ctx;
    memset(ctx, 0, sizeof(*ctx));
    if (cb) {
        cb(u, queue_kind, submit_seq, map_device_status(status));
    }
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_commit(
    nvmtl_native_core_cmdbuf *cb,
    nvmtl_native_core_cmdbuf_cb callback,
    void *user_ctx,
    uint64_t *out_submit_seq)
{
    if (out_submit_seq) *out_submit_seq = 0ull;
    if (!cb || !cb->rt) return NVMTL_CORE_RT_ERR_INVALID;
    if (!cb->ended || cb->committed) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime *rt = cb->rt;
    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) {
        rt->cmdbufs_rejected++;
        return qst;
    }

    uint32_t qi = (uint32_t)cb->queue_kind;
    if (cb->n_encoded_signals > 0u &&
        rt->pending_signal_count[qi] >= NVMTL_CORE_RT_MAX_CMDBUF_RETIRE_TRACK) {
        rt->cmdbufs_rejected++;
        return NVMTL_CORE_RT_ERR_CAPACITY;
    }

    core_submit_cb_ctx *cb_ctx = NULL;
    if (callback) {
        cb_ctx = alloc_cb_ctx(rt, callback, user_ctx);
        if (!cb_ctx) {
            rt->cmdbufs_rejected++;
            return NVMTL_CORE_RT_ERR_CAPACITY;
        }
    }

    nvmtl_native_submit_desc sdesc;
    memset(&sdesc, 0, sizeof(sdesc));
    sdesc.queue_kind = cb->queue_kind;
    sdesc.ib = cb->ib;
    sdesc.ib_dwords = cb->ib_len;
    sdesc.bo_handles = cb->n_pinned_bos ? cb->pinned_bos : NULL;
    sdesc.n_bo_handles = cb->n_pinned_bos;
    sdesc.has_dependency = cb->has_dep;
    sdesc.dep_queue = cb->dep_queue;
    sdesc.dep_seq = cb->dep_seq;
    sdesc.dep_timeout_ns = rt->default_timeout_ns;
    sdesc.callback = cb_ctx ? core_sched_cb_trampoline : NULL;
    sdesc.user_ctx = cb_ctx;

    uint64_t seq = 0ull;
    nvmtl_native_status src = nvmtl_native_cmdsched_submit(rt->cmdsched, &sdesc, &seq);
    if (src != NVMTL_NATIVE_OK) {
        if (cb_ctx) memset(cb_ctx, 0, sizeof(*cb_ctx));
        sync_quarantine_state(rt);
        rt->cmdbufs_rejected++;
        return map_device_status(src);
    }

    /* Update heap sub-allocation last_used_fence to the committed EOP sequence. */
    for (uint32_t i = 0u; i < cb->n_heap_refs; i++) {
        core_heap_slot *hs = lookup_heap(rt, cb->heap_refs[i].heap_handle, NULL);
        if (hs && hs->owner_queue == cb->queue_kind) {
            (void)nvmtl_heap_use(&hs->heap, cb->heap_refs[i].alloc_id, seq);
        }
    }

    /* Ensure active scratch bound_fence matches committed sequence if this command buffer bound scratch. */
    core_queue_scratch *qs = &rt->scratch[qi];
    if (qs->has_active_bo && cb->bound_scratch_bo) {
        if (seq > qs->active_bound_fence) qs->active_bound_fence = seq;
        if (qs->alloc.has_active && seq > qs->alloc.active.bound_fence) {
            qs->alloc.active.bound_fence = seq;
        }
    }

    /* Track encoded event signals for FIFO retirement when `seq` completes. */
    if (cb->n_encoded_signals > 0u) {
        core_signal_retire_rec *rec = &rt->pending_signals[qi][rt->pending_signal_count[qi]++];
        memset(rec, 0, sizeof(*rec));
        rec->used = 1;
        rec->queue_kind = cb->queue_kind;
        rec->submit_seq = seq;
        rec->n_signals = cb->n_encoded_signals;
        memcpy(rec->signals, cb->encoded_signals,
               (size_t)cb->n_encoded_signals * sizeof(core_pending_signal));
    }

    cb->committed = 1;
    cb->submit_seq = seq;
    rt->cmdbufs_committed++;
    if (out_submit_seq) *out_submit_seq = seq;
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_wait(
    nvmtl_native_core_cmdbuf *cb,
    uint64_t timeout_ns)
{
    if (!cb || !cb->rt || !cb->committed || cb->submit_seq == 0ull)
        return NVMTL_CORE_RT_ERR_INVALID;
    return nvmtl_native_core_runtime_wait(cb->rt, cb->queue_kind, cb->submit_seq, timeout_ns);
}

uint32_t nvmtl_native_core_cmdbuf_ib_dwords(const nvmtl_native_core_cmdbuf *cb)
{
    return cb ? cb->ib_len : 0u;
}

const uint32_t *nvmtl_native_core_cmdbuf_ib_data(const nvmtl_native_core_cmdbuf *cb)
{
    return cb ? cb->ib : NULL;
}

/* ---- Runtime Poll & Wait --------------------------------------------------------------------------------------- */

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_poll(
    nvmtl_native_core_runtime *rt,
    nvmtl_native_core_poll_result *out_result)
{
    if (out_result) memset(out_result, 0, sizeof(*out_result));
    if (!rt) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    rt->poll_calls++;
    nvmtl_native_poll_result sp;
    memset(&sp, 0, sizeof(sp));
    nvmtl_native_status rc = nvmtl_native_cmdsched_poll_completions(rt->cmdsched, &sp);
    if (out_result) out_result->sched_poll = sp;

    sync_all_queue_retirements(rt, out_result);
    if (rc != NVMTL_NATIVE_OK) {
        sync_quarantine_state(rt);
        return map_device_status(rc);
    }
    return NVMTL_CORE_RT_OK;
}

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_wait(
    nvmtl_native_core_runtime *rt,
    nvmtl_native_queue_kind queue_kind,
    uint64_t target_seq,
    uint64_t timeout_ns)
{
    if (!rt || !valid_queue(queue_kind)) return NVMTL_CORE_RT_ERR_INVALID;

    nvmtl_native_core_runtime_status qst = check_not_quarantined(rt);
    if (qst != NVMTL_CORE_RT_OK) return qst;

    rt->wait_calls++;
    nvmtl_native_status rc = nvmtl_native_cmdsched_wait_seq(
        rt->cmdsched, queue_kind, target_seq, timeout_ns);

    /* Always synchronize subsystem retirements for whatever progress was observed. */
    sync_all_queue_retirements(rt, NULL);

    if (rc != NVMTL_NATIVE_OK) {
        sync_quarantine_state(rt);
        return map_device_status(rc);
    }
    return NVMTL_CORE_RT_OK;
}

/* ---- Unified Telemetry & Health Snapshot ----------------------------------------------------------------------- */

void nvmtl_native_core_runtime_get_stats(const nvmtl_native_core_runtime *rt,
                                         nvmtl_native_core_runtime_stats *out_stats)
{
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!rt) return;

    nvmtl_native_device_get_stats(rt->device, &out_stats->device);
    nvmtl_native_cmdsched_get_stats(rt->cmdsched, &out_stats->cmdsched);
    if (rt->isa_cache_enabled && rt->isa_cache) {
        nvmtl_isa_cache_get_stats(rt->isa_cache, &out_stats->isa_cache);
    }
    for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
        nvmtl_scratch_get_stats(&rt->scratch[qi].alloc, &out_stats->scratch[qi]);
    }
    nvmtl_sync_get_stats(&rt->sync, &out_stats->sync);

    for (uint32_t i = 0u; i < NVMTL_CORE_RT_MAX_HEAPS; i++) {
        if (!rt->heaps[i].used) continue;
        nvmtl_heap_stats hs;
        nvmtl_heap_get_stats(&rt->heaps[i].heap, &hs);
        out_stats->active_heaps++;
        out_stats->heap_total_bytes += hs.total_bytes;
        out_stats->heap_used_bytes += hs.used_bytes;
        out_stats->heap_deferred_bytes += hs.deferred_bytes;
        out_stats->heap_free_bytes += hs.free_bytes;
    }
    out_stats->heap_reclaimed_count = rt->heap_reclaimed_total;

    for (uint32_t i = 0u; i < NVMTL_CORE_RT_MAX_PIPELINES; i++) {
        if (rt->pipelines[i].used) out_stats->resident_pipelines++;
    }

    out_stats->pipeline_resolutions = rt->pipeline_resolutions;
    out_stats->pipeline_resident_hits = rt->pipeline_resident_hits;
    out_stats->pipeline_disk_cache_hits = rt->pipeline_disk_cache_hits;
    out_stats->pipeline_disk_cache_misses = rt->pipeline_disk_cache_misses;
    out_stats->pipeline_compile_calls = rt->pipeline_compile_calls;
    out_stats->pipeline_compile_failures = rt->pipeline_compile_failures;
    out_stats->pipeline_isa_upload_bytes = rt->pipeline_isa_upload_bytes;
    out_stats->isa_prewarm_loaded = rt->isa_prewarm_loaded;
    out_stats->isa_prewarm_bytes = rt->isa_prewarm_bytes;

    out_stats->scratch_growth_events = rt->scratch_growth_events;
    out_stats->scratch_bos_allocated = rt->scratch_bos_allocated;
    out_stats->scratch_bos_retired = rt->scratch_bos_retired;

    out_stats->cmdbufs_created = rt->cmdbufs_created;
    out_stats->cmdbufs_committed = rt->cmdbufs_committed;
    out_stats->cmdbufs_rejected = rt->cmdbufs_rejected;
    out_stats->poll_calls = rt->poll_calls;
    out_stats->wait_calls = rt->wait_calls;
    out_stats->event_signals_retired = rt->event_signals_retired;
    out_stats->post_quarantine_rejects = rt->post_quarantine_rejects;
    out_stats->quarantined = nvmtl_native_core_runtime_is_quarantined(rt);
    out_stats->isa_cache_enabled = rt->isa_cache_enabled;
}
