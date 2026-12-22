/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_metal_bus.c - Item 191 (P9-1): Unified Opt-In Native Metal
 * Execution Bus.
 *
 * Pure C11 implementation of the unified zero-RADV native execution facade
 * declared in nvmtl_native_metal_bus.h. Strictly default-OFF and fail-closed:
 * every state transition is validated before touching the underlying core
 * runtime, every resource reference is resolved through the bus registry and
 * pinned for the command buffer's EOP lifetime, and any hang/device-lost
 * quarantine latches hard so mutating calls return ERR_QUARANTINED while
 * cleanup calls remain leak-free.
 *
 * Offline foundation only: zero Vulkan, zero RADV, zero Mesa runtime, zero
 * Objective-C, zero IOKit calls, zero live GPU submissions.
 */
#include "nvmtl_native_metal_bus.h"
#include "nvmtl_native_metal_bus_objc.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal Types --------------------------------------------------------------------------------------------- */

typedef struct {
    int                           used;
    uint32_t                      generation;
    nvmtl_native_bus_resource_kind kind;
    uint64_t                      core_bo_handle;
    uint64_t                      gpu_va;
    uint64_t                      size;
    uint64_t                      heap_handle;
    uint32_t                      alloc_id;
    int                           owned;
} bus_resource_slot;

typedef struct {
    int                     used;
    uint64_t                heap_handle;
    uint64_t                backing_res_handle;
    uint64_t                backing_bo_handle;
    uint64_t                base_va;
    uint64_t                total_bytes;
    nvmtl_heap_type         type;
    nvmtl_native_queue_kind owner_queue;
} bus_heap_slot;

typedef struct {
    int                   used;
    uint32_t              bus_refcount;
    uint64_t              pipeline_handle;
    uint64_t              isa_res_handle;
    nvmtl_isa_cache_key_t key;
    int                   specialized;
} bus_pipeline_slot;

typedef struct {
    int                      used;
    int                      armed;
    nvmtl_native_bus_cmdbuf *cb;
    nvmtl_native_queue_kind  queue_kind;
    uint64_t                 submit_seq;
    uint64_t                 fence_seq;
    nvmtl_present_tracker    tracker;
} bus_pending_present;

typedef struct {
    int                          used;
    nvmtl_native_bus_complete_fn fn;
    void                        *user_ctx;
} bus_cb_slot;

struct nvmtl_native_bus_cmdbuf {
    nvmtl_native_bus         *bus;
    nvmtl_native_queue_kind   queue_kind;
    nvmtl_native_core_cmdbuf *core;
    uint64_t                  submit_seq;
    int                       ended;
    int                       committed;
    int                       active_slot;

    uint64_t                pinned_bos[NVMTL_NATIVE_BUS_MAX_CMDBUF_PINNED_BOS];
    uint32_t                n_pinned_bos;

    struct {
        uint64_t heap_handle;
        uint32_t alloc_id;
    } heap_refs[NVMTL_NATIVE_BUS_MAX_CMDBUF_HEAP_REFS];
    uint32_t                n_heap_refs;

    uint64_t                temp_res[NVMTL_NATIVE_BUS_MAX_CMDBUF_TEMP_BOS];
    uint32_t                n_temp_res;
};

struct nvmtl_native_bus {
    int                              enabled;
    int                              strict_fail_closed;
    int                              shadow_diff;
    int                              quarantined;
    uint32_t                         effective_ib_cap;
    char                             cache_dir[NVMTL_NATIVE_BUS_CACHE_DIR_MAX];
    int                              cache_dir_enabled;

    nvmtl_native_core_runtime       *core;
    nvmtl_native_bus_counters        counters;

    bus_resource_slot                resources[NVMTL_NATIVE_BUS_MAX_RESOURCES];
    bus_heap_slot                    heaps[NVMTL_NATIVE_BUS_MAX_HEAPS];
    bus_pipeline_slot                pipelines[NVMTL_NATIVE_BUS_MAX_PIPELINES];
    bus_pending_present              presents[NVMTL_NATIVE_BUS_MAX_PENDING_PRESENTS];
    nvmtl_native_bus_cmdbuf         *active_cmdbufs[NVMTL_NATIVE_BUS_MAX_ACTIVE_CMDBUFS];
    bus_cb_slot                      cb_slots[64u];

    uint64_t                        completed_seq[NVMTL_NATIVE_QUEUE_COUNT];
    uint64_t                        fence_seq_counter;
    uint64_t                        mp_seq_counter;

    uint64_t                        fence_va;
    uint64_t                        fence_res_handle;
    uint64_t                        fence_bo_handle;
};

/* ---- Small Helpers ---------------------------------------------------------------------------------------------- */

static int bus_ascii_ieq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static int bus_env_flag_on(const char *v)
{
    if (!v || !v[0]) return 0;
    return (strcmp(v, "1") == 0) || bus_ascii_ieq(v, "true") ||
           bus_ascii_ieq(v, "yes") || bus_ascii_ieq(v, "on");
}

static void bus_str_copy(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0u) return;
    size_t n = 0u;
    if (src) {
        while (n + 1u < cap && src[n] != '\0') {
            dst[n] = src[n];
            n++;
        }
    }
    dst[n] = '\0';
}

static int bus_va_canonical(uint64_t va)
{
    uint64_t hi = va >> 47;
    return hi == 0ull || hi == 0x1FFFFull;
}

static int bus_va_nonzero_canonical(uint64_t va)
{
    return va != 0ull && bus_va_canonical(va);
}

static int bus_valid_queue(nvmtl_native_queue_kind q)
{
    return q == NVMTL_NATIVE_QUEUE_GFX || q == NVMTL_NATIVE_QUEUE_COMPUTE;
}

static uint64_t bus_decode_res_handle(uint64_t h, uint32_t *out_idx, uint32_t *out_gen)
{
    uint32_t low = (uint32_t)(h & 0xFFFFFFFFu);
    uint32_t gen = (uint32_t)(h >> 32);
    if (low == 0u || gen == 0u) return 0ull;
    uint32_t idx = low - 1u;
    if (idx >= NVMTL_NATIVE_BUS_MAX_RESOURCES) return 0ull;
    if (out_idx) *out_idx = idx;
    if (out_gen) *out_gen = gen;
    return h;
}

/* ---- Status / Name Mapping -------------------------------------------------------------------------------------- */

const char *nvmtl_native_bus_status_name(nvmtl_native_bus_status st)
{
    switch (st) {
    case NVMTL_NATIVE_BUS_OK:              return "OK";
    case NVMTL_NATIVE_BUS_ERR_DISABLED:    return "ERR_DISABLED";
    case NVMTL_NATIVE_BUS_ERR_INVALID:     return "ERR_INVALID";
    case NVMTL_NATIVE_BUS_ERR_NOMEM:       return "ERR_NOMEM";
    case NVMTL_NATIVE_BUS_ERR_CORE:        return "ERR_CORE";
    case NVMTL_NATIVE_BUS_ERR_RESIDENCY:   return "ERR_RESIDENCY";
    case NVMTL_NATIVE_BUS_ERR_UNSUPPORTED: return "ERR_UNSUPPORTED";
    case NVMTL_NATIVE_BUS_ERR_CAPACITY:    return "ERR_CAPACITY";
    case NVMTL_NATIVE_BUS_ERR_PENDING:     return "ERR_PENDING";
    case NVMTL_NATIVE_BUS_ERR_QUARANTINED: return "ERR_QUARANTINED";
    case NVMTL_NATIVE_BUS_ERR_TIMEOUT:     return "ERR_TIMEOUT";
    case NVMTL_NATIVE_BUS_ERR_STATE:       return "ERR_STATE";
    default:                               return "ERR_UNKNOWN";
    }
}

const char *nvmtl_native_bus_verdict_name(nvmtl_native_route_verdict verdict)
{
    switch (verdict) {
    case NVMTL_NATIVE_ROUTE_NATIVE_OK:            return "NATIVE_OK";
    case NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED: return "FALLBACK_UNSUPPORTED";
    case NVMTL_NATIVE_ROUTE_REJECT_INVALID:       return "REJECT_INVALID";
    case NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED:   return "REJECT_QUARANTINED";
    default:                                      return "UNKNOWN";
    }
}

const char *nvmtl_native_bus_reason_name(nvmtl_native_route_reason reason)
{
    switch (reason) {
    case NVMTL_NATIVE_REASON_NONE:                return "NONE";
    case NVMTL_NATIVE_REASON_DISABLED:            return "DISABLED";
    case NVMTL_NATIVE_REASON_UNSUPPORTED_OP:      return "UNSUPPORTED_OP";
    case NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT:  return "UNSUPPORTED_FORMAT";
    case NVMTL_NATIVE_REASON_UNSUPPORTED_TILING:  return "UNSUPPORTED_TILING";
    case NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED:  return "STRICT_FAIL_CLOSED";
    case NVMTL_NATIVE_REASON_INVALID_ARG:         return "INVALID_ARG";
    case NVMTL_NATIVE_REASON_OUT_OF_RANGE:        return "OUT_OF_RANGE";
    case NVMTL_NATIVE_REASON_MISALIGNED:          return "MISALIGNED";
    case NVMTL_NATIVE_REASON_OVERLAP:             return "OVERLAP";
    case NVMTL_NATIVE_REASON_RESIDENCY_MISSING:   return "RESIDENCY_MISSING";
    case NVMTL_NATIVE_REASON_UNINITIALIZED:       return "UNINITIALIZED";
    case NVMTL_NATIVE_REASON_IB_CAPACITY:         return "IB_CAPACITY";
    case NVMTL_NATIVE_REASON_PM4_MALFORMED:       return "PM4_MALFORMED";
    case NVMTL_NATIVE_REASON_QUARANTINED:         return "QUARANTINED";
    case NVMTL_NATIVE_REASON_CORE_ERROR:          return "CORE_ERROR";
    case NVMTL_NATIVE_REASON_MP_REJECTED:         return "MP_REJECTED";
    case NVMTL_NATIVE_REASON_PRESENT_STATE:       return "PRESENT_STATE";
    case NVMTL_NATIVE_REASON_QUERY_ERROR:         return "QUERY_ERROR";
    case NVMTL_NATIVE_REASON_ICB_ERROR:           return "ICB_ERROR";
    case NVMTL_NATIVE_REASON_ARGBUF_ERROR:        return "ARGBUF_ERROR";
    case NVMTL_NATIVE_REASON_FUNCCONST_ERROR:     return "FUNCCONST_ERROR";
    case NVMTL_NATIVE_REASON_CAPACITY:            return "CAPACITY";
    case NVMTL_NATIVE_REASON_STATE:               return "STATE";
    case NVMTL_NATIVE_REASON_TIMEOUT:             return "TIMEOUT";
    default:                                      return "UNKNOWN";
    }
}

const char *nvmtl_native_bus_resource_kind_name(nvmtl_native_bus_resource_kind kind)
{
    switch (kind) {
    case NVMTL_NATIVE_BUS_RES_FREE:          return "FREE";
    case NVMTL_NATIVE_BUS_RES_DIRECT_BO:     return "DIRECT_BO";
    case NVMTL_NATIVE_BUS_RES_INTERNAL_BO:   return "INTERNAL_BO";
    case NVMTL_NATIVE_BUS_RES_HEAP_BACKING:  return "HEAP_BACKING";
    case NVMTL_NATIVE_BUS_RES_HEAP_ALLOC:    return "HEAP_ALLOC";
    case NVMTL_NATIVE_BUS_RES_EXTERNAL_BO:   return "EXTERNAL_BO";
    default:                                 return "UNKNOWN";
    }
}

static nvmtl_native_bus_status map_core_status(nvmtl_native_core_runtime_status st)
{
    switch (st) {
    case NVMTL_CORE_RT_OK:              return NVMTL_NATIVE_BUS_OK;
    case NVMTL_CORE_RT_ERR_INVALID:     return NVMTL_NATIVE_BUS_ERR_INVALID;
    case NVMTL_CORE_RT_ERR_NOMEM:       return NVMTL_NATIVE_BUS_ERR_NOMEM;
    case NVMTL_CORE_RT_ERR_BUSY:        return NVMTL_NATIVE_BUS_ERR_PENDING;
    case NVMTL_CORE_RT_ERR_TIMEOUT:     return NVMTL_NATIVE_BUS_ERR_TIMEOUT;
    case NVMTL_CORE_RT_ERR_DEVICE_LOST: return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    case NVMTL_CORE_RT_ERR_DEADLOCK:    return NVMTL_NATIVE_BUS_ERR_STATE;
    case NVMTL_CORE_RT_ERR_MONOTONIC:   return NVMTL_NATIVE_BUS_ERR_STATE;
    case NVMTL_CORE_RT_ERR_FENCE_SCOPE: return NVMTL_NATIVE_BUS_ERR_STATE;
    case NVMTL_CORE_RT_ERR_ORDER:       return NVMTL_NATIVE_BUS_ERR_STATE;
    case NVMTL_CORE_RT_ERR_HAZARD:      return NVMTL_NATIVE_BUS_ERR_STATE;
    case NVMTL_CORE_RT_ERR_DEFERRED:    return NVMTL_NATIVE_BUS_ERR_PENDING;
    case NVMTL_CORE_RT_ERR_OVERLAP:     return NVMTL_NATIVE_BUS_ERR_INVALID;
    case NVMTL_CORE_RT_ERR_CAPACITY:    return NVMTL_NATIVE_BUS_ERR_CAPACITY;
    case NVMTL_CORE_RT_ERR_NOT_FOUND:   return NVMTL_NATIVE_BUS_ERR_INVALID;
    case NVMTL_CORE_RT_ERR_MALFORMED_PM4: return NVMTL_NATIVE_BUS_ERR_INVALID;
    case NVMTL_CORE_RT_ERR_COMPILE:
    case NVMTL_CORE_RT_ERR_CACHE:
    case NVMTL_CORE_RT_ERR_SCRATCH:
    case NVMTL_CORE_RT_ERR_TRANSPORT:   return NVMTL_NATIVE_BUS_ERR_CORE;
    default:                            return NVMTL_NATIVE_BUS_ERR_CORE;
    }
}

static nvmtl_native_route_reason reason_from_core(nvmtl_native_core_runtime_status st)
{
    switch (st) {
    case NVMTL_CORE_RT_ERR_INVALID:      return NVMTL_NATIVE_REASON_INVALID_ARG;
    case NVMTL_CORE_RT_ERR_NOMEM:        return NVMTL_NATIVE_REASON_CORE_ERROR;
    case NVMTL_CORE_RT_ERR_BUSY:         return NVMTL_NATIVE_REASON_STATE;
    case NVMTL_CORE_RT_ERR_TIMEOUT:      return NVMTL_NATIVE_REASON_TIMEOUT;
    case NVMTL_CORE_RT_ERR_DEVICE_LOST:  return NVMTL_NATIVE_REASON_QUARANTINED;
    case NVMTL_CORE_RT_ERR_DEADLOCK:     return NVMTL_NATIVE_REASON_STATE;
    case NVMTL_CORE_RT_ERR_MONOTONIC:    return NVMTL_NATIVE_REASON_STATE;
    case NVMTL_CORE_RT_ERR_FENCE_SCOPE:  return NVMTL_NATIVE_REASON_STATE;
    case NVMTL_CORE_RT_ERR_ORDER:        return NVMTL_NATIVE_REASON_STATE;
    case NVMTL_CORE_RT_ERR_HAZARD:       return NVMTL_NATIVE_REASON_STATE;
    case NVMTL_CORE_RT_ERR_DEFERRED:     return NVMTL_NATIVE_REASON_STATE;
    case NVMTL_CORE_RT_ERR_OVERLAP:      return NVMTL_NATIVE_REASON_OVERLAP;
    case NVMTL_CORE_RT_ERR_CAPACITY:     return NVMTL_NATIVE_REASON_CAPACITY;
    case NVMTL_CORE_RT_ERR_NOT_FOUND:    return NVMTL_NATIVE_REASON_INVALID_ARG;
    case NVMTL_CORE_RT_ERR_MALFORMED_PM4: return NVMTL_NATIVE_REASON_PM4_MALFORMED;
    case NVMTL_CORE_RT_ERR_COMPILE:
    case NVMTL_CORE_RT_ERR_CACHE:
    case NVMTL_CORE_RT_ERR_SCRATCH:
    case NVMTL_CORE_RT_ERR_TRANSPORT:    return NVMTL_NATIVE_REASON_CORE_ERROR;
    default:                             return NVMTL_NATIVE_REASON_CORE_ERROR;
    }
}

static void bus_set_decision(nvmtl_native_bus_decision *out,
                             nvmtl_native_route_verdict verdict,
                             nvmtl_native_route_reason reason,
                             int32_t detail,
                             const char *operation)
{
    if (!out) return;
    out->verdict = verdict;
    out->reason = reason;
    out->detail = detail;
    out->operation = operation;
}

static int bus_is_quarantined_mut(nvmtl_native_bus *bus)
{
    if (!bus) return 0;
    if (bus->quarantined) return 1;
    if (bus->core && nvmtl_native_core_runtime_is_quarantined(bus->core)) {
        bus->quarantined = 1;
        return 1;
    }
    return 0;
}

static int bus_reject_quarantined(nvmtl_native_bus *bus, const char *op,
                                  nvmtl_native_bus_decision *out)
{
    if (!bus) return 0;
    if (!bus_is_quarantined_mut(bus)) return 0;
    bus->counters.bus_quarantine_rejects++;
    bus_set_decision(out, NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED,
                     NVMTL_NATIVE_REASON_QUARANTINED, 0, op);
    return 1;
}

static nvmtl_native_bus_status bus_decide_reject(nvmtl_native_bus *bus, const char *op,
                                                 nvmtl_native_bus_status status,
                                                 nvmtl_native_route_reason reason,
                                                 int32_t detail,
                                                 nvmtl_native_bus_decision *out)
{
    if (bus) bus->counters.bus_invalid_rejects++;
    bus_set_decision(out, NVMTL_NATIVE_ROUTE_REJECT_INVALID, reason, detail, op);
    return status;
}

static nvmtl_native_bus_status bus_decide_unsupported(nvmtl_native_bus *bus, const char *op,
                                                      nvmtl_native_route_reason reason,
                                                      int32_t detail,
                                                      nvmtl_native_bus_decision *out)
{
    if (bus && bus->strict_fail_closed) {
        bus->counters.bus_invalid_rejects++;
        bus_set_decision(out, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED,
                         detail ? detail : (int32_t)reason, op);
    } else {
        if (bus) bus->counters.bus_fallbacks++;
        bus_set_decision(out, NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED, reason, detail, op);
    }
    return NVMTL_NATIVE_BUS_ERR_UNSUPPORTED;
}

static nvmtl_native_bus_status bus_decide_core_error(nvmtl_native_bus *bus, const char *op,
                                                     nvmtl_native_core_runtime_status st,
                                                     nvmtl_native_bus_decision *out)
{
    if (st == NVMTL_CORE_RT_ERR_DEVICE_LOST) {
        if (bus) bus->quarantined = 1;
        if (bus) bus->counters.bus_quarantine_rejects++;
        bus_set_decision(out, NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED,
                         NVMTL_NATIVE_REASON_QUARANTINED, (int32_t)st, op);
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    }
    return bus_decide_reject(bus, op, map_core_status(st), reason_from_core(st),
                             (int32_t)st, out);
}

static void bus_decide_ok(nvmtl_native_bus *bus, const char *op,
                          nvmtl_native_bus_decision *out)
{
    (void)bus;
    bus_set_decision(out, NVMTL_NATIVE_ROUTE_NATIVE_OK, NVMTL_NATIVE_REASON_NONE, 0, op);
}

/* ---- Opt-In Environment & Configuration ------------------------------------------------------------------------ */

void nvmtl_native_bus_env_parse_value(const char *backend,
                                      const char *cache_dir,
                                      const char *shadow_diff,
                                      const char *strict_fail_closed,
                                      nvmtl_native_bus_env *out_env)
{
    if (!out_env) return;
    memset(out_env, 0, sizeof(*out_env));
    if (backend && (bus_ascii_ieq(backend, "native") || strcmp(backend, "1") == 0))
        out_env->enabled = 1;
    if (cache_dir && cache_dir[0] != '\0')
        bus_str_copy(out_env->cache_dir, sizeof(out_env->cache_dir), cache_dir);
    out_env->shadow_diff = bus_env_flag_on(shadow_diff) ? 1 : 0;
    out_env->strict_fail_closed = bus_env_flag_on(strict_fail_closed) ? 1 : 0;
}

void nvmtl_native_bus_parse_env(nvmtl_native_bus_env *out_env)
{
    if (!out_env) return;
    const char *backend = getenv("NVMTL_BACKEND");
    const char *cache_dir = getenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    const char *shadow_diff = getenv("NVMTL_NATIVE_BUS_SHADOW_DIFF");
    const char *strict_fc = getenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");
    nvmtl_native_bus_env_parse_value(backend, cache_dir, shadow_diff, strict_fc, out_env);
}

int nvmtl_native_bus_is_enabled(void)
{
    nvmtl_native_bus_env env;
    nvmtl_native_bus_parse_env(&env);
    return env.enabled ? 1 : 0;
}

void nvmtl_native_bus_config_init(nvmtl_native_bus_config *cfg,
                                  nvmtl_native_transport_ops transport)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->transport = transport;
    cfg->isa_cache_auto_prewarm = -1;

    nvmtl_native_bus_env env;
    nvmtl_native_bus_parse_env(&env);
    cfg->enabled = env.enabled;
    cfg->strict_fail_closed = env.strict_fail_closed;
    cfg->shadow_diff = env.shadow_diff;
    if (env.cache_dir[0] != '\0')
        bus_str_copy(cfg->cache_dir, sizeof(cfg->cache_dir), env.cache_dir);
}

/* ---- Resource Registry Internals -------------------------------------------------------------------------------- */

static int bus_resource_slot_alloc(nvmtl_native_bus *bus,
                                   nvmtl_native_bus_resource_kind kind,
                                   uint64_t core_bo_handle,
                                   uint64_t gpu_va,
                                   uint64_t size,
                                   uint64_t heap_handle,
                                   uint32_t alloc_id,
                                   int owned,
                                   uint64_t *out_handle)
{
    if (out_handle) *out_handle = 0ull;
    if (!bus) return 0;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_RESOURCES; i++) {
        bus_resource_slot *r = &bus->resources[i];
        if (r->used) continue;
        uint32_t gen = r->generation + 1u;
        if (gen == 0u) gen = 1u;
        memset(r, 0, sizeof(*r));
        r->used = 1;
        r->generation = gen;
        r->kind = kind;
        r->core_bo_handle = core_bo_handle;
        r->gpu_va = gpu_va;
        r->size = size;
        r->heap_handle = heap_handle;
        r->alloc_id = alloc_id;
        r->owned = owned ? 1 : 0;
        if (out_handle)
            *out_handle = ((uint64_t)gen << 32) | (uint64_t)(i + 1u);
        return 1;
    }
    return 0;
}

static bus_resource_slot *bus_resource_lookup(nvmtl_native_bus *bus, uint64_t handle)
{
    if (!bus) return NULL;
    uint32_t idx = 0u, gen = 0u;
    if (bus_decode_res_handle(handle, &idx, &gen) == 0ull) return NULL;
    bus_resource_slot *r = &bus->resources[idx];
    if (!r->used || r->generation != gen) return NULL;
    return r;
}

static void bus_resource_fill_info(const bus_resource_slot *r, uint64_t handle,
                                   nvmtl_native_bus_resource_info *out)
{
    if (!out || !r) return;
    out->res_handle = handle;
    out->kind = r->kind;
    out->core_bo_handle = r->core_bo_handle;
    out->gpu_va = r->gpu_va;
    out->size = r->size;
    out->heap_handle = r->heap_handle;
    out->alloc_id = r->alloc_id;
    out->owned = r->owned;
}

static int bus_resource_find_by_va_internal(const nvmtl_native_bus *bus,
                                            uint64_t gpu_va, uint64_t size,
                                            uint64_t *out_handle,
                                            nvmtl_native_bus_resource_info *out_info)
{
    if (!bus) return 0;
    if (size == 0ull) size = 1ull;
    if (size > UINT64_MAX - gpu_va) return 0;
    const bus_resource_slot *best = NULL;
    uint32_t best_idx = 0u;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_RESOURCES; i++) {
        const bus_resource_slot *r = &bus->resources[i];
        if (!r->used) continue;
        if (r->size == 0ull || r->size < size) continue;
        if (gpu_va < r->gpu_va) continue;
        uint64_t delta = gpu_va - r->gpu_va;
        if (delta > r->size - size) continue;
        if (!best || r->size < best->size ||
            (r->size == best->size && r->gpu_va > best->gpu_va)) {
            best = r;
            best_idx = i;
        }
    }
    if (!best) return 0;
    uint64_t handle = ((uint64_t)best->generation << 32) | (uint64_t)(best_idx + 1u);
    if (out_handle) *out_handle = handle;
    if (out_info) bus_resource_fill_info(best, handle, out_info);
    return 1;
}

static void bus_resource_remove_metadata(nvmtl_native_bus *bus, uint32_t idx)
{
    bus_resource_slot *r = &bus->resources[idx];
    uint32_t gen = r->generation;
    memset(r, 0, sizeof(*r));
    r->generation = gen;
    if (bus) bus->counters.bus_resources_unregistered++;
}

static void bus_internal_release_resource(nvmtl_native_bus *bus, uint64_t handle,
                                          int count_unregister)
{
    if (!bus) return;
    uint32_t idx = 0u, gen = 0u;
    if (bus_decode_res_handle(handle, &idx, &gen) == 0ull) return;
    bus_resource_slot *r = &bus->resources[idx];
    if (!r->used || r->generation != gen) return;
    if (r->owned && r->core_bo_handle != 0ull && bus->core) {
        (void)nvmtl_native_core_runtime_bo_unref(bus->core, r->core_bo_handle);
    }
    uint32_t saved_gen = r->generation;
    memset(r, 0, sizeof(*r));
    r->generation = saved_gen;
    if (count_unregister) bus->counters.bus_resources_unregistered++;
}

/* ---- Pins & Command Buffer Open Checks -------------------------------------------------------------------------- */

static bus_heap_slot *bus_heap_lookup(nvmtl_native_bus *bus, uint64_t heap_handle)
{
    if (!bus) return NULL;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_HEAPS; i++) {
        if (bus->heaps[i].used && bus->heaps[i].heap_handle == heap_handle)
            return &bus->heaps[i];
    }
    return NULL;
}

static bus_pipeline_slot *bus_pipeline_lookup(nvmtl_native_bus *bus, uint64_t pipeline_handle)
{
    if (!bus) return NULL;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_PIPELINES; i++) {
        if (bus->pipelines[i].used && bus->pipelines[i].pipeline_handle == pipeline_handle)
            return &bus->pipelines[i];
    }
    return NULL;
}

static int bus_cb_pinned_contains(const nvmtl_native_bus_cmdbuf *cb, uint64_t bo_handle)
{
    for (uint32_t i = 0u; i < cb->n_pinned_bos; i++) {
        if (cb->pinned_bos[i] == bo_handle) return 1;
    }
    return 0;
}

static int bus_cb_heap_ref_contains(const nvmtl_native_bus_cmdbuf *cb,
                                    uint64_t heap_handle, uint32_t alloc_id)
{
    for (uint32_t i = 0u; i < cb->n_heap_refs; i++) {
        if (cb->heap_refs[i].heap_handle == heap_handle &&
            cb->heap_refs[i].alloc_id == alloc_id)
            return 1;
    }
    return 0;
}

static nvmtl_native_bus_status bus_cb_pin_resource(nvmtl_native_bus *bus,
                                                   nvmtl_native_bus_cmdbuf *cb,
                                                   uint64_t res_handle,
                                                   nvmtl_native_route_reason *reason_out,
                                                   int32_t *detail_out)
{
    if (bus_is_quarantined_mut(bus)) {
        if (reason_out) *reason_out = NVMTL_NATIVE_REASON_QUARANTINED;
        if (detail_out) *detail_out = 0;
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    }
    bus_resource_slot *r = bus_resource_lookup(bus, res_handle);
    if (!r) {
        if (reason_out) *reason_out = NVMTL_NATIVE_REASON_INVALID_ARG;
        if (detail_out) *detail_out = 0;
        return NVMTL_NATIVE_BUS_ERR_INVALID;
    }

    if (r->kind == NVMTL_NATIVE_BUS_RES_HEAP_ALLOC) {
        if (bus_cb_heap_ref_contains(cb, r->heap_handle, r->alloc_id)) return NVMTL_NATIVE_BUS_OK;
        if (cb->n_heap_refs >= NVMTL_NATIVE_BUS_MAX_CMDBUF_HEAP_REFS) {
            if (reason_out) *reason_out = NVMTL_NATIVE_REASON_CAPACITY;
            return NVMTL_NATIVE_BUS_ERR_CAPACITY;
        }
        uint64_t bo = r->core_bo_handle;
        int bo_already = (bo != 0ull) && bus_cb_pinned_contains(cb, bo);
        if (bo != 0ull && !bo_already &&
            cb->n_pinned_bos >= NVMTL_NATIVE_BUS_MAX_CMDBUF_PINNED_BOS) {
            if (reason_out) *reason_out = NVMTL_NATIVE_REASON_CAPACITY;
            return NVMTL_NATIVE_BUS_ERR_CAPACITY;
        }
        nvmtl_native_core_runtime_status st = nvmtl_native_core_cmdbuf_encode_use_heap_alloc(
            cb->core, r->heap_handle, r->alloc_id);
        if (st != NVMTL_CORE_RT_OK) {
            if (st == NVMTL_CORE_RT_ERR_DEVICE_LOST) {
                bus->quarantined = 1;
                if (reason_out) *reason_out = NVMTL_NATIVE_REASON_QUARANTINED;
                return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
            }
            if (st == NVMTL_CORE_RT_ERR_CAPACITY) {
                if (reason_out) *reason_out = NVMTL_NATIVE_REASON_CAPACITY;
                return NVMTL_NATIVE_BUS_ERR_CAPACITY;
            }
            if (reason_out) *reason_out = NVMTL_NATIVE_REASON_INVALID_ARG;
            if (detail_out) *detail_out = (int32_t)st;
            return map_core_status(st);
        }
        if (bo != 0ull && !bo_already) cb->pinned_bos[cb->n_pinned_bos++] = bo;
        cb->heap_refs[cb->n_heap_refs].heap_handle = r->heap_handle;
        cb->heap_refs[cb->n_heap_refs].alloc_id = r->alloc_id;
        cb->n_heap_refs++;
        return NVMTL_NATIVE_BUS_OK;
    }

    if (r->core_bo_handle == 0ull) return NVMTL_NATIVE_BUS_OK; /* metadata-only external span */

    uint64_t bo = r->core_bo_handle;
    if (bus_cb_pinned_contains(cb, bo)) return NVMTL_NATIVE_BUS_OK;
    if (cb->n_pinned_bos >= NVMTL_NATIVE_BUS_MAX_CMDBUF_PINNED_BOS) {
        if (reason_out) *reason_out = NVMTL_NATIVE_REASON_CAPACITY;
        return NVMTL_NATIVE_BUS_ERR_CAPACITY;
    }
    nvmtl_native_core_runtime_status st = nvmtl_native_core_cmdbuf_encode_pin_bo(cb->core, bo);
    if (st != NVMTL_CORE_RT_OK) {
        if (st == NVMTL_CORE_RT_ERR_DEVICE_LOST) {
            bus->quarantined = 1;
            if (reason_out) *reason_out = NVMTL_NATIVE_REASON_QUARANTINED;
            return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
        }
        if (st == NVMTL_CORE_RT_ERR_CAPACITY) {
            if (reason_out) *reason_out = NVMTL_NATIVE_REASON_CAPACITY;
            return NVMTL_NATIVE_BUS_ERR_CAPACITY;
        }
        if (reason_out) *reason_out = NVMTL_NATIVE_REASON_INVALID_ARG;
        if (detail_out) *detail_out = (int32_t)st;
        return map_core_status(st);
    }
    cb->pinned_bos[cb->n_pinned_bos++] = bo;
    return NVMTL_NATIVE_BUS_OK;
}

static nvmtl_native_bus_status bus_cb_pin_span(nvmtl_native_bus *bus,
                                               nvmtl_native_bus_cmdbuf *cb,
                                               uint64_t gpu_va, uint64_t size,
                                               nvmtl_native_route_reason *reason_out,
                                               int32_t *detail_out)
{
    if (size == 0ull) size = 1ull;
    if (gpu_va == 0ull) {
        if (reason_out) *reason_out = NVMTL_NATIVE_REASON_RESIDENCY_MISSING;
        return NVMTL_NATIVE_BUS_ERR_RESIDENCY;
    }
    uint64_t res_handle = 0ull;
    nvmtl_native_bus_resource_info info;
    if (!bus_resource_find_by_va_internal(bus, gpu_va, size, &res_handle, &info)) {
        if (reason_out) *reason_out = NVMTL_NATIVE_REASON_RESIDENCY_MISSING;
        return NVMTL_NATIVE_BUS_ERR_RESIDENCY;
    }
    return bus_cb_pin_resource(bus, cb, res_handle, reason_out, detail_out);
}

static nvmtl_native_bus_status bus_cb_pin_resource_decision(nvmtl_native_bus *bus,
                                                            nvmtl_native_bus_cmdbuf *cb,
                                                            uint64_t res_handle,
                                                            const char *op,
                                                            nvmtl_native_bus_decision *out)
{
    nvmtl_native_route_reason reason = NVMTL_NATIVE_REASON_INVALID_ARG;
    int32_t detail = 0;
    nvmtl_native_bus_status st = bus_cb_pin_resource(bus, cb, res_handle, &reason, &detail);
    if (st == NVMTL_NATIVE_BUS_OK) return st;
    if (st == NVMTL_NATIVE_BUS_ERR_QUARANTINED) {
        bus->counters.bus_quarantine_rejects++;
        bus_set_decision(out, NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED,
                         NVMTL_NATIVE_REASON_QUARANTINED, detail, op);
        return st;
    }
    return bus_decide_reject(bus, op, st, reason, detail, out);
}

static nvmtl_native_bus_status bus_cb_pin_span_decision(nvmtl_native_bus *bus,
                                                        nvmtl_native_bus_cmdbuf *cb,
                                                        uint64_t gpu_va, uint64_t size,
                                                        const char *op,
                                                        nvmtl_native_bus_decision *out)
{
    nvmtl_native_route_reason reason = NVMTL_NATIVE_REASON_INVALID_ARG;
    int32_t detail = 0;
    nvmtl_native_bus_status st = bus_cb_pin_span(bus, cb, gpu_va, size, &reason, &detail);
    if (st == NVMTL_NATIVE_BUS_OK) return st;
    if (st == NVMTL_NATIVE_BUS_ERR_QUARANTINED) {
        bus->counters.bus_quarantine_rejects++;
        bus_set_decision(out, NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED,
                         NVMTL_NATIVE_REASON_QUARANTINED, detail, op);
        return st;
    }
    return bus_decide_reject(bus, op, st, reason, detail, out);
}

static int bus_cb_open_check(nvmtl_native_bus *bus, nvmtl_native_bus_cmdbuf *cb,
                             const char *op, nvmtl_native_bus_decision *out,
                             nvmtl_native_bus_status *status_out)
{
    if (!bus || !cb || cb->bus != bus) {
        *status_out = bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                        NVMTL_NATIVE_REASON_INVALID_ARG, 0, out);
        return 0;
    }
    if (bus_reject_quarantined(bus, op, out)) {
        *status_out = NVMTL_NATIVE_BUS_ERR_QUARANTINED;
        return 0;
    }
    if (cb->ended || cb->committed) {
        *status_out = bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                        NVMTL_NATIVE_REASON_STATE, 0, out);
        return 0;
    }
    return 1;
}

static int bus_cb_queue_check(nvmtl_native_bus *bus, const nvmtl_native_bus_cmdbuf *cb,
                              nvmtl_native_queue_kind need, const char *op,
                              nvmtl_native_bus_decision *out,
                              nvmtl_native_bus_status *status_out)
{
    if (cb->queue_kind == need) return 1;
    *status_out = bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                    NVMTL_NATIVE_REASON_STATE, 0, out);
    return 0;
}

/* ---- Present Retirement & Fence BO ------------------------------------------------------------------------------ */

static void bus_retire_presents(nvmtl_native_bus *bus, uint32_t *out_retired)
{
    uint32_t retired = 0u;
    if (!bus) { if (out_retired) *out_retired = 0u; return; }
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_PENDING_PRESENTS; i++) {
        bus_pending_present *p = &bus->presents[i];
        if (!p->used || !p->armed) continue;
        if (p->submit_seq == 0ull) continue;
        if (p->queue_kind < NVMTL_NATIVE_QUEUE_COUNT &&
            p->submit_seq <= bus->completed_seq[(uint32_t)p->queue_kind]) {
            (void)nvmtl_present_retire(&p->tracker);
            bus->counters.bus_present_retired++;
            retired++;
            memset(p, 0, sizeof(*p));
        }
    }
    if (out_retired) *out_retired = retired;
}

static nvmtl_native_bus_status bus_ensure_fence_bo(nvmtl_native_bus *bus,
                                                   nvmtl_native_bus_decision *out,
                                                   const char *op)
{
    if (bus->fence_res_handle != 0ull && bus->fence_va != 0ull) return NVMTL_NATIVE_BUS_OK;

    uint64_t bo_handle = 0ull;
    nvmtl_native_bo_info info;
    memset(&info, 0, sizeof(info));
    nvmtl_native_core_runtime_status st = nvmtl_native_core_runtime_bo_alloc(
        bus->core, NVMTL_NATIVE_BUS_FENCE_BO_BYTES, NVMTL_NATIVE_BUS_FENCE_BO_BYTES,
        NVMTL_NATIVE_BO_CPU_MAPPED, &bo_handle, &info);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out);
    if (info.cpu_ptr) memset(info.cpu_ptr, 0, (size_t)info.size);

    uint64_t res_handle = 0ull;
    if (!bus_resource_slot_alloc(bus, NVMTL_NATIVE_BUS_RES_INTERNAL_BO, bo_handle,
                                 info.gpu_va, info.size, 0ull, 0u, 1, &res_handle)) {
        (void)nvmtl_native_core_runtime_bo_unref(bus->core, bo_handle);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out);
    }
    bus->counters.bus_resources_registered++;
    bus->fence_res_handle = res_handle;
    bus->fence_bo_handle = bo_handle;
    bus->fence_va = info.gpu_va;
    return NVMTL_NATIVE_BUS_OK;
}

/* ---- Public: Device / Bus Lifecycle ----------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_create(const nvmtl_native_bus_config *cfg,
                                                nvmtl_native_bus **out_bus)
{
    if (out_bus) *out_bus = NULL;
    if (!cfg || !out_bus) return NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!cfg->enabled) return NVMTL_NATIVE_BUS_ERR_DISABLED;

    nvmtl_native_bus *bus = (nvmtl_native_bus *)calloc(1u, sizeof(*bus));
    if (!bus) return NVMTL_NATIVE_BUS_ERR_NOMEM;

    nvmtl_native_core_runtime_config ccfg;
    nvmtl_native_core_runtime_config_init(&ccfg, cfg->transport);
    ccfg.ring_slot_count = cfg->ring_slot_count;
    ccfg.max_ib_dwords = cfg->max_ib_dwords;
    ccfg.max_pinned_bos = cfg->max_pinned_bos;
    ccfg.hang_timeout_threshold = cfg->hang_timeout_threshold;
    ccfg.default_timeout_ns = cfg->default_timeout_ns;
    ccfg.isa_cache_require_wave32 = 1u;
    ccfg.isa_cache_fsync_writes = 1u;
    ccfg.isa_cache_auto_prewarm = (cfg->isa_cache_auto_prewarm < 0) ? 1 : (cfg->isa_cache_auto_prewarm ? 1 : 0);

    char dir[NVMTL_NATIVE_BUS_CACHE_DIR_MAX];
    bus_str_copy(dir, sizeof(dir), cfg->cache_dir);
    if (dir[0] != '\0') {
        bus_str_copy(ccfg.isa_cache_dir, sizeof(ccfg.isa_cache_dir), dir);
        bus_str_copy(bus->cache_dir, sizeof(bus->cache_dir), dir);
        bus->cache_dir_enabled = 1;
    }

    nvmtl_native_core_runtime *rt = NULL;
    nvmtl_native_core_runtime_status cst = nvmtl_native_core_runtime_create(&ccfg, &rt);
    if (cst != NVMTL_CORE_RT_OK) {
        free(bus);
        return map_core_status(cst);
    }

    uint32_t max_ib = cfg->max_ib_dwords ? cfg->max_ib_dwords : NVMTL_CORE_RT_DEFAULT_IB_CAP_DWORDS;
    uint32_t eff = (max_ib > NVMTL_NATIVE_EOP_FENCE_DWORDS)
                       ? (max_ib - NVMTL_NATIVE_EOP_FENCE_DWORDS)
                       : (NVMTL_CORE_RT_DEFAULT_IB_CAP_DWORDS - NVMTL_NATIVE_EOP_FENCE_DWORDS);

    bus->core = rt;
    bus->effective_ib_cap = eff;
    bus->enabled = 1;
    bus->strict_fail_closed = cfg->strict_fail_closed ? 1 : 0;
    bus->shadow_diff = cfg->shadow_diff ? 1 : 0;
    bus->quarantined = 0;

    *out_bus = bus;
    return NVMTL_NATIVE_BUS_OK;
}

void nvmtl_native_bus_destroy(nvmtl_native_bus *bus)
{
    if (!bus) return;

    /* 1. Destroy any live command buffer wrappers (and release their internal temp BOs). */
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_ACTIVE_CMDBUFS; i++) {
        nvmtl_native_bus_cmdbuf *cb = bus->active_cmdbufs[i];
        if (!cb) continue;
        for (uint32_t t = 0u; t < cb->n_temp_res; t++) {
            bus_internal_release_resource(bus, cb->temp_res[t], 1);
        }
        cb->n_temp_res = 0u;
        if (cb->core) nvmtl_native_core_cmdbuf_destroy(cb->core);
        cb->core = NULL;
        cb->bus = NULL;
        free(cb);
        bus->active_cmdbufs[i] = NULL;
    }

    /* 2. Clear pending presents and callback slots. */
    memset(bus->presents, 0, sizeof(bus->presents));
    memset(bus->cb_slots, 0, sizeof(bus->cb_slots));

    /* 3. Release bus-owned resource references before tearing down the core runtime. */
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_RESOURCES; i++) {
        bus_resource_slot *r = &bus->resources[i];
        if (!r->used) continue;
        if (r->owned && r->core_bo_handle != 0ull && bus->core) {
            (void)nvmtl_native_core_runtime_bo_unref(bus->core, r->core_bo_handle);
        }
        r->used = 0;
    }

    /* 4. Core runtime releases cmdsched pins, ISA cache, pipeline ISA BOs, heap backing BOs,
     *    scratch BOs, sync BO, device and all remaining transport BOs. */
    if (bus->core) {
        nvmtl_native_core_runtime_destroy(bus->core);
        bus->core = NULL;
    }
    bus->enabled = 0;
    free(bus);
}

int nvmtl_native_bus_is_quarantined(const nvmtl_native_bus *bus)
{
    if (!bus) return 0;
    if (bus->quarantined) return 1;
    if (bus->core && nvmtl_native_core_runtime_is_quarantined(bus->core))
        return 1;
    return 0;
}

int nvmtl_native_bus_device_is_enabled(const nvmtl_native_bus *bus)
{
    return (bus && bus->enabled && bus->core != NULL) ? 1 : 0;
}

nvmtl_native_bus_status nvmtl_native_bus_quarantine(nvmtl_native_bus *bus,
                                                    nvmtl_native_queue_kind queue_kind,
                                                    uint32_t reason_code)
{
    if (!bus || !bus->core) return NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_valid_queue(queue_kind)) return NVMTL_NATIVE_BUS_ERR_INVALID;
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_quarantine(bus->core, queue_kind, reason_code);
    bus->quarantined = 1;
    if (st != NVMTL_CORE_RT_OK) return map_core_status(st);
    return NVMTL_NATIVE_BUS_OK;
}

void nvmtl_native_bus_get_counters(const nvmtl_native_bus *bus,
                                   nvmtl_native_bus_counters *out_counters)
{
    if (!out_counters) return;
    memset(out_counters, 0, sizeof(*out_counters));
    if (!bus) return;
    *out_counters = bus->counters;
}

void nvmtl_native_bus_get_stats(const nvmtl_native_bus *bus,
                                nvmtl_native_bus_stats *out_stats)
{
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!bus) return;
    out_stats->counters = bus->counters;
    if (bus->core) nvmtl_native_core_runtime_get_stats(bus->core, &out_stats->core);
    out_stats->enabled = bus->enabled;
    out_stats->quarantined = nvmtl_native_bus_is_quarantined(bus);
    out_stats->strict_fail_closed = bus->strict_fail_closed;
    out_stats->shadow_diff = bus->shadow_diff;
}

nvmtl_native_bus_status nvmtl_native_bus_query_caps(const nvmtl_native_bus *bus,
                                                    nvmtl_native_device_caps *out_caps)
{
    if (!out_caps) return NVMTL_NATIVE_BUS_ERR_INVALID;
    memset(out_caps, 0, sizeof(*out_caps));
    if (!bus || !bus->core) return NVMTL_NATIVE_BUS_ERR_INVALID;
    return map_core_status(nvmtl_native_core_runtime_query_caps(bus->core, out_caps));
}

nvmtl_native_bus_status nvmtl_native_bus_poll(nvmtl_native_bus *bus,
                                              nvmtl_native_bus_poll_result *out_result)
{
    if (out_result) memset(out_result, 0, sizeof(*out_result));
    if (!bus || !bus->core) return NVMTL_NATIVE_BUS_ERR_INVALID;

    nvmtl_native_core_poll_result pr;
    memset(&pr, 0, sizeof(pr));
    nvmtl_native_core_runtime_status st = nvmtl_native_core_runtime_poll(bus->core, &pr);
    if (st == NVMTL_CORE_RT_ERR_DEVICE_LOST) {
        bus->quarantined = 1;
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    }
    if (st != NVMTL_CORE_RT_OK) return map_core_status(st);

    uint64_t gfx = pr.sched_poll.gfx_completed_seq;
    uint64_t comp = pr.sched_poll.compute_completed_seq;
    if (gfx > bus->completed_seq[NVMTL_NATIVE_QUEUE_GFX])
        bus->completed_seq[NVMTL_NATIVE_QUEUE_GFX] = gfx;
    if (comp > bus->completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE])
        bus->completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE] = comp;

    uint32_t retired = 0u;
    bus_retire_presents(bus, &retired);

    if (out_result) {
        out_result->core = pr;
        out_result->completed_seq[NVMTL_NATIVE_QUEUE_GFX] = bus->completed_seq[NVMTL_NATIVE_QUEUE_GFX];
        out_result->completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE] = bus->completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE];
        out_result->presents_retired = retired;
    }
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_wait(nvmtl_native_bus *bus,
                                              nvmtl_native_queue_kind queue_kind,
                                              uint64_t target_seq,
                                              uint64_t timeout_ns,
                                              nvmtl_native_bus_poll_result *out_result)
{
    if (out_result) memset(out_result, 0, sizeof(*out_result));
    if (!bus || !bus->core || !bus_valid_queue(queue_kind)) return NVMTL_NATIVE_BUS_ERR_INVALID;
    if (bus_is_quarantined_mut(bus)) return NVMTL_NATIVE_BUS_ERR_QUARANTINED;

    nvmtl_native_core_runtime_status wst =
        nvmtl_native_core_runtime_wait(bus->core, queue_kind, target_seq, timeout_ns);
    if (wst == NVMTL_CORE_RT_OK) {
        if (target_seq > bus->completed_seq[(uint32_t)queue_kind])
            bus->completed_seq[(uint32_t)queue_kind] = target_seq;
    }

    nvmtl_native_core_poll_result pr;
    memset(&pr, 0, sizeof(pr));
    nvmtl_native_core_runtime_status pst = NVMTL_CORE_RT_OK;
    if (!bus_is_quarantined_mut(bus))
        pst = nvmtl_native_core_runtime_poll(bus->core, &pr);
    if (pst == NVMTL_CORE_RT_OK) {
        uint64_t gfx = pr.sched_poll.gfx_completed_seq;
        uint64_t comp = pr.sched_poll.compute_completed_seq;
        if (gfx > bus->completed_seq[NVMTL_NATIVE_QUEUE_GFX])
            bus->completed_seq[NVMTL_NATIVE_QUEUE_GFX] = gfx;
        if (comp > bus->completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE])
            bus->completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE] = comp;
    } else if (pst == NVMTL_CORE_RT_ERR_DEVICE_LOST) {
        bus->quarantined = 1;
    }

    uint32_t retired = 0u;
    bus_retire_presents(bus, &retired);
    if (out_result) {
        out_result->core = pr;
        out_result->completed_seq[NVMTL_NATIVE_QUEUE_GFX] = bus->completed_seq[NVMTL_NATIVE_QUEUE_GFX];
        out_result->completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE] = bus->completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE];
        out_result->presents_retired = retired;
    }

    if (wst == NVMTL_CORE_RT_OK) return NVMTL_NATIVE_BUS_OK;
    if (wst == NVMTL_CORE_RT_ERR_TIMEOUT) return NVMTL_NATIVE_BUS_ERR_TIMEOUT;
    if (wst == NVMTL_CORE_RT_ERR_DEVICE_LOST) {
        bus->quarantined = 1;
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    }
    return map_core_status(wst);
}

nvmtl_native_route_verdict nvmtl_native_bus_route_decision(nvmtl_native_bus *bus,
                                                           const char *operation,
                                                           int supported,
                                                           int valid,
                                                           nvmtl_native_route_reason reason_hint,
                                                           int32_t detail,
                                                           nvmtl_native_bus_decision *out_decision)
{
    if (!bus || !bus->enabled) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_DISABLED, detail, operation);
        return NVMTL_NATIVE_ROUTE_REJECT_INVALID;
    }
    if (bus_is_quarantined_mut(bus)) {
        bus->counters.bus_quarantine_rejects++;
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED,
                         NVMTL_NATIVE_REASON_QUARANTINED, detail, operation);
        return NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED;
    }
    if (!supported) {
        if (bus->strict_fail_closed) {
            bus->counters.bus_invalid_rejects++;
            bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                             NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED,
                             detail ? detail : (int32_t)reason_hint, operation);
            return NVMTL_NATIVE_ROUTE_REJECT_INVALID;
        }
        bus->counters.bus_fallbacks++;
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED,
                         (reason_hint != NVMTL_NATIVE_REASON_NONE)
                             ? reason_hint : NVMTL_NATIVE_REASON_UNSUPPORTED_OP,
                         detail, operation);
        return NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED;
    }
    if (!valid) {
        bus->counters.bus_invalid_rejects++;
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         (reason_hint != NVMTL_NATIVE_REASON_NONE)
                             ? reason_hint : NVMTL_NATIVE_REASON_INVALID_ARG,
                         detail, operation);
        return NVMTL_NATIVE_ROUTE_REJECT_INVALID;
    }
    bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_NATIVE_OK,
                     NVMTL_NATIVE_REASON_NONE, detail, operation);
    return NVMTL_NATIVE_ROUTE_NATIVE_OK;
}

/* ---- Public: Resource Registry ---------------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_bo_alloc(nvmtl_native_bus *bus,
                                                  uint64_t size,
                                                  uint64_t align,
                                                  uint32_t flags,
                                                  uint64_t *out_res_handle,
                                                  nvmtl_native_bo_info *out_bo_info,
                                                  nvmtl_native_bus_decision *out_decision)
{
    const char *op = "bus.bo_alloc";
    if (out_res_handle) *out_res_handle = 0ull;
    if (out_bo_info) memset(out_bo_info, 0, sizeof(*out_bo_info));
    if (!bus || !out_res_handle) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (size == 0ull) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }

    uint64_t bo_handle = 0ull;
    nvmtl_native_bo_info info;
    memset(&info, 0, sizeof(info));
    nvmtl_native_core_runtime_status st = nvmtl_native_core_runtime_bo_alloc(
        bus->core, size, align, flags, &bo_handle, &info);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);

    uint64_t res_handle = 0ull;
    if (!bus_resource_slot_alloc(bus, NVMTL_NATIVE_BUS_RES_DIRECT_BO, bo_handle,
                                 info.gpu_va, info.size, 0ull, 0u, 1, &res_handle)) {
        (void)nvmtl_native_core_runtime_bo_unref(bus->core, bo_handle);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }
    bus->counters.bus_resources_registered++;
    *out_res_handle = res_handle;
    if (out_bo_info) *out_bo_info = info;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_bo_unref(nvmtl_native_bus *bus,
                                                  uint64_t res_handle)
{
    if (!bus) return NVMTL_NATIVE_BUS_ERR_INVALID;
    uint32_t idx = 0u, gen = 0u;
    if (bus_decode_res_handle(res_handle, &idx, &gen) == 0ull) return NVMTL_NATIVE_BUS_ERR_INVALID;
    bus_resource_slot *r = &bus->resources[idx];
    if (!r->used || r->generation != gen) return NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!r->owned) return NVMTL_NATIVE_BUS_ERR_INVALID;
    if (r->core_bo_handle != 0ull && bus->core) {
        (void)nvmtl_native_core_runtime_bo_unref(bus->core, r->core_bo_handle);
    }
    bus_resource_remove_metadata(bus, idx);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_register_external_bo(nvmtl_native_bus *bus,
                                                             uint64_t core_bo_handle,
                                                             uint64_t gpu_va,
                                                             uint64_t size,
                                                             uint64_t *out_res_handle,
                                                             nvmtl_native_bus_decision *out_decision)
{
    const char *op = "bus.register_external_bo";
    if (out_res_handle) *out_res_handle = 0ull;
    if (!bus || !out_res_handle) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!bus_va_nonzero_canonical(gpu_va) || size == 0ull ||
        size > UINT64_MAX - gpu_va) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, 0, out_decision);
    }

    uint64_t res_handle = 0ull;
    if (!bus_resource_slot_alloc(bus, NVMTL_NATIVE_BUS_RES_EXTERNAL_BO, core_bo_handle,
                                 gpu_va, size, 0ull, 0u, 0, &res_handle)) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }
    bus->counters.bus_resources_registered++;
    *out_res_handle = res_handle;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_unregister_resource(nvmtl_native_bus *bus,
                                                             uint64_t res_handle)
{
    if (!bus) return NVMTL_NATIVE_BUS_ERR_INVALID;
    uint32_t idx = 0u, gen = 0u;
    if (bus_decode_res_handle(res_handle, &idx, &gen) == 0ull) return NVMTL_NATIVE_BUS_ERR_INVALID;
    bus_resource_slot *r = &bus->resources[idx];
    if (!r->used || r->generation != gen) return NVMTL_NATIVE_BUS_ERR_INVALID;
    if (r->owned) return NVMTL_NATIVE_BUS_ERR_INVALID;
    bus_resource_remove_metadata(bus, idx);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_get_resource_info(const nvmtl_native_bus *bus,
                                                           uint64_t res_handle,
                                                           nvmtl_native_bus_resource_info *out_info,
                                                           nvmtl_native_bus_decision *out_decision)
{
    const char *op = "bus.get_resource_info";
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!bus || !out_info) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_INVALID_ARG, 0, op);
        return NVMTL_NATIVE_BUS_ERR_INVALID;
    }
    uint32_t idx = 0u, gen = 0u;
    if (bus_decode_res_handle(res_handle, &idx, &gen) == 0ull) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_INVALID_ARG, 0, op);
        return NVMTL_NATIVE_BUS_ERR_INVALID;
    }
    const bus_resource_slot *r = &bus->resources[idx];
    if (!r->used || r->generation != gen) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_INVALID_ARG, 0, op);
        return NVMTL_NATIVE_BUS_ERR_INVALID;
    }
    bus_resource_fill_info(r, res_handle, out_info);
    bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_NATIVE_OK,
                     NVMTL_NATIVE_REASON_NONE, 0, op);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_find_resource_by_va(const nvmtl_native_bus *bus,
                                                             uint64_t gpu_va,
                                                             uint64_t size,
                                                             uint64_t *out_res_handle,
                                                             nvmtl_native_bus_resource_info *out_info,
                                                             nvmtl_native_bus_decision *out_decision)
{
    const char *op = "bus.find_resource_by_va";
    if (out_res_handle) *out_res_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!bus) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_INVALID_ARG, 0, op);
        return NVMTL_NATIVE_BUS_ERR_INVALID;
    }
    uint64_t res_handle = 0ull;
    nvmtl_native_bus_resource_info info;
    if (!bus_resource_find_by_va_internal(bus, gpu_va, size, &res_handle, &info)) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_RESIDENCY_MISSING, 0, op);
        return NVMTL_NATIVE_BUS_ERR_RESIDENCY;
    }
    if (out_res_handle) *out_res_handle = res_handle;
    if (out_info) *out_info = info;
    bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_NATIVE_OK,
                     NVMTL_NATIVE_REASON_NONE, 0, op);
    return NVMTL_NATIVE_BUS_OK;
}

/* ---- Public: MTLHeap Bridge ------------------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_heap_create(nvmtl_native_bus *bus,
                                                     uint64_t size_bytes,
                                                     uint64_t align_bytes,
                                                     uint32_t bo_flags,
                                                     nvmtl_heap_type type,
                                                     nvmtl_native_queue_kind owner_queue,
                                                     uint64_t *out_heap_handle,
                                                     nvmtl_native_bus_heap_info *out_info,
                                                     nvmtl_native_bus_decision *out_decision)
{
    const char *op = "heap.create";
    if (out_heap_handle) *out_heap_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!bus || !out_heap_handle) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (size_bytes == 0ull || !bus_valid_queue(owner_queue)) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    int free_slot = -1;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_HEAPS; i++) {
        if (!bus->heaps[i].used) { free_slot = (int)i; break; }
    }
    if (free_slot < 0) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }

    uint64_t h = 0ull;
    nvmtl_native_core_heap_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    nvmtl_native_core_runtime_status st = nvmtl_native_core_runtime_create_heap(
        bus->core, size_bytes, align_bytes, bo_flags, type, owner_queue, &h, &cinfo);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);

    uint64_t backing_res = 0ull;
    if (!bus_resource_slot_alloc(bus, NVMTL_NATIVE_BUS_RES_HEAP_BACKING, cinfo.bo_handle,
                                 cinfo.base_va, cinfo.total_bytes, h, 0u, 0, &backing_res)) {
        (void)nvmtl_native_core_runtime_destroy_heap(bus->core, h);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }
    bus->counters.bus_resources_registered++;

    bus_heap_slot *hs = &bus->heaps[(uint32_t)free_slot];
    memset(hs, 0, sizeof(*hs));
    hs->used = 1;
    hs->heap_handle = h;
    hs->backing_res_handle = backing_res;
    hs->backing_bo_handle = cinfo.bo_handle;
    hs->base_va = cinfo.base_va;
    hs->total_bytes = cinfo.total_bytes;
    hs->type = cinfo.type;
    hs->owner_queue = cinfo.owner_queue;

    *out_heap_handle = h;
    if (out_info) {
        out_info->heap_handle = h;
        out_info->backing_res_handle = backing_res;
        out_info->backing_bo_handle = cinfo.bo_handle;
        out_info->base_va = cinfo.base_va;
        out_info->total_bytes = cinfo.total_bytes;
        out_info->type = cinfo.type;
        out_info->owner_queue = cinfo.owner_queue;
    }
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

static nvmtl_native_bus_status bus_heap_register_alloc(nvmtl_native_bus *bus,
                                                       const nvmtl_native_core_heap_alloc *alloc,
                                                       nvmtl_native_bus_heap_alloc_info *out_alloc,
                                                       nvmtl_native_bus_decision *out_decision,
                                                       const char *op)
{
    uint64_t res = 0ull;
    if (!bus_resource_slot_alloc(bus, NVMTL_NATIVE_BUS_RES_HEAP_ALLOC,
                                 alloc->backing_bo_handle, alloc->info.va, alloc->info.size,
                                 alloc->heap_handle, alloc->alloc_id, 0, &res)) {
        (void)nvmtl_native_core_runtime_free_to_heap(bus->core, alloc->heap_handle, alloc->alloc_id);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }
    bus->counters.bus_resources_registered++;
    if (out_alloc) {
        out_alloc->core = *alloc;
        out_alloc->res_handle = res;
    }
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_heap_alloc(nvmtl_native_bus *bus,
                                                    uint64_t heap_handle,
                                                    uint64_t size_bytes,
                                                    uint32_t align_bytes,
                                                    nvmtl_heap_hazard_mode hazard,
                                                    nvmtl_native_bus_heap_alloc_info *out_alloc,
                                                    nvmtl_native_bus_decision *out_decision)
{
    const char *op = "heap.alloc";
    if (out_alloc) memset(out_alloc, 0, sizeof(*out_alloc));
    if (!bus || !out_alloc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!bus_heap_lookup(bus, heap_handle) || size_bytes == 0ull) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }

    nvmtl_native_core_heap_alloc alloc;
    memset(&alloc, 0, sizeof(alloc));
    nvmtl_native_core_runtime_status st = nvmtl_native_core_runtime_alloc_from_heap(
        bus->core, heap_handle, size_bytes, align_bytes, hazard, &alloc);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    return bus_heap_register_alloc(bus, &alloc, out_alloc, out_decision, op);
}

nvmtl_native_bus_status nvmtl_native_bus_heap_alloc_placement(nvmtl_native_bus *bus,
                                                             uint64_t heap_handle,
                                                             uint64_t offset_bytes,
                                                             uint64_t size_bytes,
                                                             uint32_t align_bytes,
                                                             nvmtl_heap_hazard_mode hazard,
                                                             nvmtl_native_bus_heap_alloc_info *out_alloc,
                                                             nvmtl_native_bus_decision *out_decision)
{
    const char *op = "heap.alloc_placement";
    if (out_alloc) memset(out_alloc, 0, sizeof(*out_alloc));
    if (!bus || !out_alloc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!bus_heap_lookup(bus, heap_handle) || size_bytes == 0ull) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }

    nvmtl_native_core_heap_alloc alloc;
    memset(&alloc, 0, sizeof(alloc));
    nvmtl_native_core_runtime_status st = nvmtl_native_core_runtime_alloc_placement_from_heap(
        bus->core, heap_handle, offset_bytes, size_bytes, align_bytes, hazard, &alloc);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    return bus_heap_register_alloc(bus, &alloc, out_alloc, out_decision, op);
}

nvmtl_native_bus_status nvmtl_native_bus_heap_free(nvmtl_native_bus *bus,
                                                   uint64_t heap_handle,
                                                   uint32_t alloc_id,
                                                   nvmtl_native_bus_decision *out_decision)
{
    const char *op = "heap.free";
    if (!bus) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!bus_heap_lookup(bus, heap_handle)) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_free_to_heap(bus->core, heap_handle, alloc_id);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);

    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_RESOURCES; i++) {
        bus_resource_slot *r = &bus->resources[i];
        if (r->used && r->kind == NVMTL_NATIVE_BUS_RES_HEAP_ALLOC &&
            r->heap_handle == heap_handle && r->alloc_id == alloc_id) {
            bus_resource_remove_metadata(bus, i);
            break;
        }
    }
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_heap_destroy(nvmtl_native_bus *bus,
                                                      uint64_t heap_handle)
{
    if (!bus) return NVMTL_NATIVE_BUS_ERR_INVALID;
    bus_heap_slot *hs = bus_heap_lookup(bus, heap_handle);
    if (!hs) return NVMTL_NATIVE_BUS_ERR_INVALID;

    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_RESOURCES; i++) {
        bus_resource_slot *r = &bus->resources[i];
        if (r->used &&
            (r->kind == NVMTL_NATIVE_BUS_RES_HEAP_ALLOC || r->kind == NVMTL_NATIVE_BUS_RES_HEAP_BACKING) &&
            r->heap_handle == heap_handle) {
            bus_resource_remove_metadata(bus, i);
        }
    }
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_destroy_heap(bus->core, heap_handle);
    if (st == NVMTL_CORE_RT_ERR_NOT_FOUND) return NVMTL_NATIVE_BUS_ERR_INVALID;
    if (st != NVMTL_CORE_RT_OK) return map_core_status(st);
    memset(hs, 0, sizeof(*hs));
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_heap_make_aliasable(nvmtl_native_bus *bus,
                                                             uint64_t heap_handle,
                                                             uint32_t alloc_id,
                                                             nvmtl_native_bus_decision *out_decision)
{
    const char *op = "heap.make_aliasable";
    if (!bus) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!bus_heap_lookup(bus, heap_handle)) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_heap_make_aliasable(bus->core, heap_handle, alloc_id);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_heap_mark_used(nvmtl_native_bus *bus,
                                                        uint64_t heap_handle,
                                                        uint32_t alloc_id,
                                                        uint64_t fence_seq,
                                                        nvmtl_native_bus_decision *out_decision)
{
    const char *op = "heap.mark_used";
    if (!bus) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!bus_heap_lookup(bus, heap_handle)) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_heap_mark_used(bus->core, heap_handle, alloc_id, fence_seq);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_heap_get_stats(const nvmtl_native_bus *bus,
                                                        uint64_t heap_handle,
                                                        nvmtl_heap_stats *out_stats,
                                                        nvmtl_native_bus_decision *out_decision)
{
    const char *op = "heap.get_stats";
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
    if (!bus || !out_stats) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_INVALID_ARG, 0, op);
        return NVMTL_NATIVE_BUS_ERR_INVALID;
    }
    int found = 0;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_HEAPS; i++) {
        if (bus->heaps[i].used && bus->heaps[i].heap_handle == heap_handle) { found = 1; break; }
    }
    if (!found) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_INVALID_ARG, 0, op);
        return NVMTL_NATIVE_BUS_ERR_INVALID;
    }
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_get_heap_stats(bus->core, heap_handle, out_stats);
    if (st != NVMTL_CORE_RT_OK) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         reason_from_core(st), (int32_t)st, op);
        return map_core_status(st);
    }
    bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_NATIVE_OK,
                     NVMTL_NATIVE_REASON_NONE, 0, op);
    return NVMTL_NATIVE_BUS_OK;
}

/* ---- Public: Command Buffer Lifecycle --------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_begin(nvmtl_native_bus *bus,
                                                      nvmtl_native_queue_kind queue_kind,
                                                      nvmtl_native_bus_cmdbuf **out_cb,
                                                      nvmtl_native_bus_decision *out_decision)
{
    const char *op = "cmdbuf.begin";
    if (out_cb) *out_cb = NULL;
    if (!bus || !out_cb) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!bus_valid_queue(queue_kind)) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }

    int active_slot = -1;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_ACTIVE_CMDBUFS; i++) {
        if (!bus->active_cmdbufs[i]) { active_slot = (int)i; break; }
    }
    if (active_slot < 0) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }

    nvmtl_native_core_cmdbuf *core_cb = NULL;
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_cmdbuf_begin(bus->core, queue_kind, &core_cb);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);

    nvmtl_native_bus_cmdbuf *cb = (nvmtl_native_bus_cmdbuf *)calloc(1u, sizeof(*cb));
    if (!cb) {
        nvmtl_native_core_cmdbuf_destroy(core_cb);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_NOMEM,
                                 NVMTL_NATIVE_REASON_CORE_ERROR, 0, out_decision);
    }
    cb->bus = bus;
    cb->queue_kind = queue_kind;
    cb->core = core_cb;
    cb->active_slot = active_slot;
    bus->active_cmdbufs[(uint32_t)active_slot] = cb;
    bus->counters.bus_cmdbufs_created++;
    *out_cb = cb;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_set_dependency(
    nvmtl_native_bus_cmdbuf *cb,
    nvmtl_native_queue_kind dep_queue,
    uint64_t dep_seq,
    nvmtl_native_bus_decision *out_decision)
{
    const char *op = "cmdbuf.set_dependency";
    nvmtl_native_bus *bus = cb ? cb->bus : NULL;
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if ((unsigned)dep_queue >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT ||
        dep_queue == cb->queue_kind || dep_seq == 0ull) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_cmdbuf_set_dependency(cb->core, dep_queue, dep_seq);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_end(nvmtl_native_bus_cmdbuf *cb,
                                                    nvmtl_native_bus_decision *out_decision)
{
    const char *op = "cmdbuf.end";
    nvmtl_native_bus *bus = cb ? cb->bus : NULL;
    if (!bus || !cb) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (cb->ended || cb->committed) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_STATE, 0, out_decision);
    }
    nvmtl_native_core_runtime_status st = nvmtl_native_core_cmdbuf_end(cb->core);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    cb->ended = 1;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

static void bus_core_cb_trampoline(void *user_ctx,
                                   nvmtl_native_queue_kind queue_kind,
                                   uint64_t submit_seq,
                                   nvmtl_native_core_runtime_status st)
{
    bus_cb_slot *slot = (bus_cb_slot *)user_ctx;
    if (!slot) return;
    nvmtl_native_bus_complete_fn fn = slot->fn;
    void *u = slot->user_ctx;
    slot->used = 0;
    slot->fn = NULL;
    slot->user_ctx = NULL;
    if (fn) fn(u, queue_kind, submit_seq, map_core_status(st));
}

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_commit(nvmtl_native_bus_cmdbuf *cb,
                                                       nvmtl_native_bus_complete_fn callback,
                                                       void *user_ctx,
                                                       uint64_t *out_submit_seq,
                                                       nvmtl_native_bus_decision *out_decision)
{
    const char *op = "cmdbuf.commit";
    if (out_submit_seq) *out_submit_seq = 0ull;
    nvmtl_native_bus *bus = cb ? cb->bus : NULL;
    if (!bus || !cb) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!cb->ended || cb->committed) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_STATE, 0, out_decision);
    }

    bus_cb_slot *slot = NULL;
    if (callback) {
        for (uint32_t i = 0u; i < (uint32_t)(sizeof(bus->cb_slots) / sizeof(bus->cb_slots[0])); i++) {
            if (!bus->cb_slots[i].used) { slot = &bus->cb_slots[i]; break; }
        }
        if (!slot) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                     NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
        }
        slot->used = 1;
        slot->fn = callback;
        slot->user_ctx = user_ctx;
    }

    uint64_t seq = 0ull;
    nvmtl_native_core_runtime_status st = nvmtl_native_core_cmdbuf_commit(
        cb->core, callback ? bus_core_cb_trampoline : NULL, slot, &seq);
    if (st != NVMTL_CORE_RT_OK) {
        if (slot) { slot->used = 0; slot->fn = NULL; slot->user_ctx = NULL; }
        return bus_decide_core_error(bus, op, st, out_decision);
    }

    cb->committed = 1;
    cb->submit_seq = seq;
    bus->counters.bus_cmdbufs_committed++;

    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_PENDING_PRESENTS; i++) {
        bus_pending_present *p = &bus->presents[i];
        if (p->used && !p->armed && p->cb == cb) {
            p->armed = 1;
            p->cb = NULL;
            p->queue_kind = cb->queue_kind;
            p->submit_seq = seq;
        }
    }

    if (out_submit_seq) *out_submit_seq = seq;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_wait(nvmtl_native_bus_cmdbuf *cb,
                                                     uint64_t timeout_ns,
                                                     nvmtl_native_bus_decision *out_decision)
{
    const char *op = "cmdbuf.wait";
    nvmtl_native_bus *bus = cb ? cb->bus : NULL;
    if (!bus || !cb) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    if (!cb->committed) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_STATE, 0, out_decision);
    }

    nvmtl_native_core_runtime_status st = nvmtl_native_core_cmdbuf_wait(cb->core, timeout_ns);
    if (st == NVMTL_CORE_RT_OK) {
        if (cb->submit_seq > bus->completed_seq[(uint32_t)cb->queue_kind])
            bus->completed_seq[(uint32_t)cb->queue_kind] = cb->submit_seq;
        bus_retire_presents(bus, NULL);
        bus_decide_ok(bus, op, out_decision);
        return NVMTL_NATIVE_BUS_OK;
    }
    if (st == NVMTL_CORE_RT_ERR_TIMEOUT) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_TIMEOUT,
                                 NVMTL_NATIVE_REASON_TIMEOUT, (int32_t)st, out_decision);
    }
    return bus_decide_core_error(bus, op, st, out_decision);
}

void nvmtl_native_bus_cmdbuf_destroy(nvmtl_native_bus_cmdbuf *cb)
{
    if (!cb) return;
    nvmtl_native_bus *bus = cb->bus;
    if (bus) {
        /* Drop unarmed pending presents referencing this command buffer; armed presents
         * are already detached (p->cb == NULL) and retire by submit sequence. */
        for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_PENDING_PRESENTS; i++) {
            bus_pending_present *p = &bus->presents[i];
            if (p->used && !p->armed && p->cb == cb) memset(p, 0, sizeof(*p));
        }
        for (uint32_t t = 0u; t < cb->n_temp_res; t++) {
            bus_internal_release_resource(bus, cb->temp_res[t], 1);
        }
        cb->n_temp_res = 0u;
        if (cb->active_slot >= 0 && (uint32_t)cb->active_slot < NVMTL_NATIVE_BUS_MAX_ACTIVE_CMDBUFS &&
            bus->active_cmdbufs[(uint32_t)cb->active_slot] == cb) {
            bus->active_cmdbufs[(uint32_t)cb->active_slot] = NULL;
        }
    }
    if (cb->core) nvmtl_native_core_cmdbuf_destroy(cb->core);
    cb->core = NULL;
    cb->bus = NULL;
    free(cb);
}

void nvmtl_native_bus_cmdbuf_get_info(const nvmtl_native_bus_cmdbuf *cb,
                                      nvmtl_native_bus_cmdbuf_info *out_info)
{
    if (!out_info) return;
    memset(out_info, 0, sizeof(*out_info));
    if (!cb) return;
    out_info->queue_kind = cb->queue_kind;
    out_info->submit_seq = cb->submit_seq;
    out_info->ib_dwords = cb->core ? nvmtl_native_core_cmdbuf_ib_dwords(cb->core) : 0u;
    out_info->pinned_bos = cb->n_pinned_bos;
    out_info->heap_refs = cb->n_heap_refs;
    out_info->ended = cb->ended;
    out_info->committed = cb->committed;
}

uint32_t nvmtl_native_bus_cmdbuf_ib_dwords(const nvmtl_native_bus_cmdbuf *cb)
{
    return (cb && cb->core) ? nvmtl_native_core_cmdbuf_ib_dwords(cb->core) : 0u;
}

const uint32_t *nvmtl_native_bus_cmdbuf_ib_data(const nvmtl_native_bus_cmdbuf *cb)
{
    return (cb && cb->core) ? nvmtl_native_core_cmdbuf_ib_data(cb->core) : NULL;
}

/* ---- Public: Sync Bridge ---------------------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_create_event(nvmtl_native_bus *bus,
                                                      uint32_t *out_event_id,
                                                      uint64_t *out_gpu_va,
                                                      nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.create_event";
    if (out_event_id) *out_event_id = 0u;
    if (out_gpu_va) *out_gpu_va = 0ull;
    if (!bus || !out_event_id) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_create_event(bus->core, out_event_id, out_gpu_va);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_signal_event(nvmtl_native_bus *bus,
                                                             nvmtl_native_bus_cmdbuf *cb,
                                                             uint32_t event_id,
                                                             uint64_t value,
                                                             nvmtl_sync_signal_type signal_type,
                                                             nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.signal_event";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    nvmtl_native_core_runtime_status st = nvmtl_native_core_cmdbuf_encode_signal_event(
        cb->core, event_id, value, signal_type);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus->counters.bus_events_signaled++;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_wait_event(nvmtl_native_bus *bus,
                                                           nvmtl_native_bus_cmdbuf *cb,
                                                           uint32_t event_id,
                                                           uint64_t value,
                                                           nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.wait_event";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    nvmtl_native_core_runtime_status st = nvmtl_native_core_cmdbuf_encode_wait_event(
        cb->core, event_id, value, 0ull, 0u);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus->counters.bus_events_waited++;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_host_signal_event(nvmtl_native_bus *bus,
                                                           uint32_t event_id,
                                                           uint64_t value,
                                                           nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.host_signal_event";
    if (!bus) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_host_signal_event(bus->core, event_id, value);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus->counters.bus_events_signaled++;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_host_signal_event_safe(nvmtl_native_bus *bus,
                                                                uint32_t event_id,
                                                                uint64_t value,
                                                                nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.host_signal_event_safe";
    if (!bus) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    int advanced = 0;
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_host_signal_event_safe(bus->core, event_id, value, &advanced);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    if (advanced) bus->counters.bus_events_signaled++;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_get_event_state(const nvmtl_native_bus *bus,
                                                         uint32_t event_id,
                                                         uint64_t *out_signaled,
                                                         uint64_t *out_completed,
                                                         nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.get_event_state";
    if (!bus) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         NVMTL_NATIVE_REASON_INVALID_ARG, 0, op);
        return NVMTL_NATIVE_BUS_ERR_INVALID;
    }
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_get_event_state(bus->core, event_id, out_signaled, out_completed);
    if (st != NVMTL_CORE_RT_OK) {
        bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                         reason_from_core(st), (int32_t)st, op);
        return map_core_status(st);
    }
    bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_NATIVE_OK,
                     NVMTL_NATIVE_REASON_NONE, 0, op);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_create_fence(nvmtl_native_bus *bus,
                                                      uint32_t *out_fence_id,
                                                      uint64_t *out_gpu_va,
                                                      nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.create_fence";
    if (out_fence_id) *out_fence_id = 0u;
    if (out_gpu_va) *out_gpu_va = 0ull;
    if (!bus || !out_fence_id) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_create_fence(bus->core, out_fence_id, out_gpu_va);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_update_fence(nvmtl_native_bus *bus,
                                                             nvmtl_native_bus_cmdbuf *cb,
                                                             uint32_t fence_id,
                                                             nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.update_fence";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_cmdbuf_encode_update_fence(cb->core, fence_id);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus->counters.bus_fences_updated++;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_wait_fence(nvmtl_native_bus *bus,
                                                           nvmtl_native_bus_cmdbuf *cb,
                                                           uint32_t fence_id,
                                                           nvmtl_native_bus_decision *out_decision)
{
    const char *op = "sync.wait_fence";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_cmdbuf_encode_wait_fence(cb->core, fence_id);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);
    bus->counters.bus_fences_waited++;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

/* ---- Public: Argument Buffer & Function Constants Bridge -------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_argbuf_validate_residency(nvmtl_native_bus *bus,
                                                                   const nvmtl_argbuf_encoder_t *enc,
                                                                   const nvmtl_argbuf_residency_set_t *residency,
                                                                   nvmtl_argbuf_residency_report_t *out_report,
                                                                   nvmtl_native_bus_decision *out_decision)
{
    const char *op = "argbuf.validate_residency";
    if (!bus || !enc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;

    bus->counters.bus_argbuf_residency_checks++;
    nvmtl_argbuf_status_t st = nvmtl_argbuf_validate_residency(enc, residency, out_report);
    if (st == NVMTL_ARGBUF_OK) {
        bus_decide_ok(bus, op, out_decision);
        return NVMTL_NATIVE_BUS_OK;
    }
    if (st == NVMTL_ARGBUF_ERR_RESIDENCY) {
        bus->counters.bus_argbuf_residency_rejects++;
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_RESIDENCY,
                                 NVMTL_NATIVE_REASON_RESIDENCY_MISSING, (int32_t)st, out_decision);
    }
    if (st == NVMTL_ARGBUF_ERR_UNINITIALIZED) {
        bus->counters.bus_argbuf_residency_rejects++;
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_UNINITIALIZED, (int32_t)st, out_decision);
    }
    return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                             NVMTL_NATIVE_REASON_ARGBUF_ERROR, (int32_t)st, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_argbuf_bind_buffer(nvmtl_native_bus *bus,
                                                            nvmtl_argbuf_encoder_t *enc,
                                                            uint32_t arg_index,
                                                            uint64_t res_handle,
                                                            uint64_t offset,
                                                            uint64_t size_bytes,
                                                            uint32_t stride_bytes,
                                                            nvmtl_native_bus_decision *out_decision)
{
    const char *op = "argbuf.bind_buffer";
    if (!bus || !enc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    bus_resource_slot *r = bus_resource_lookup(bus, res_handle);
    if (!r) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (r->gpu_va == 0ull || r->size == 0ull) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, 0, out_decision);
    }
    if (offset >= r->size) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, 0, out_decision);
    }
    uint64_t avail = r->size - offset;
    uint64_t len = size_bytes ? size_bytes : avail;
    if (len == 0ull || len > avail || offset > UINT64_MAX - len) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, 0, out_decision);
    }

    nvmtl_argbuf_buffer_binding_t binding;
    memset(&binding, 0, sizeof(binding));
    binding.bo_handle = r->core_bo_handle ? r->core_bo_handle : res_handle;
    binding.heap_id = r->heap_handle;
    binding.gpu_va = r->gpu_va;
    binding.offset = offset;
    binding.size_bytes = offset + len;
    binding.stride_bytes = stride_bytes;

    nvmtl_argbuf_status_t st = nvmtl_argbuf_set_buffer(enc, arg_index, &binding);
    if (st == NVMTL_ARGBUF_OK) {
        bus_decide_ok(bus, op, out_decision);
        return NVMTL_NATIVE_BUS_OK;
    }
    nvmtl_native_route_reason reason = NVMTL_NATIVE_REASON_ARGBUF_ERROR;
    nvmtl_native_bus_status bs = NVMTL_NATIVE_BUS_ERR_INVALID;
    switch (st) {
    case NVMTL_ARGBUF_ERR_ALIGNMENT: reason = NVMTL_NATIVE_REASON_MISALIGNED; break;
    case NVMTL_ARGBUF_ERR_BOUNDS:
    case NVMTL_ARGBUF_ERR_OOB_INDEX:  reason = NVMTL_NATIVE_REASON_OUT_OF_RANGE; break;
    case NVMTL_ARGBUF_ERR_VA_INVALID: reason = NVMTL_NATIVE_REASON_OUT_OF_RANGE; break;
    case NVMTL_ARGBUF_ERR_OOM:        reason = NVMTL_NATIVE_REASON_CORE_ERROR; bs = NVMTL_NATIVE_BUS_ERR_NOMEM; break;
    case NVMTL_ARGBUF_ERR_TYPE_MISMATCH: reason = NVMTL_NATIVE_REASON_INVALID_ARG; break;
    case NVMTL_ARGBUF_ERR_ARG:        reason = NVMTL_NATIVE_REASON_INVALID_ARG; break;
    default:                          reason = NVMTL_NATIVE_REASON_ARGBUF_ERROR; break;
    }
    return bus_decide_reject(bus, op, bs, reason, (int32_t)st, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_pipeline_resolve(nvmtl_native_bus *bus,
                                                          const nvmtl_isa_entry_meta_t *base_meta,
                                                          const nvmtl_funcconst_table_t *fc_or_null,
                                                          nvmtl_native_core_compile_fn compile_fn,
                                                          void *compile_ctx,
                                                          nvmtl_native_bus_pipeline_info *out_pipeline,
                                                          nvmtl_native_bus_decision *out_decision)
{
    const char *op = "pipeline.resolve";
    if (out_pipeline) memset(out_pipeline, 0, sizeof(*out_pipeline));
    if (!bus || !base_meta || !out_pipeline) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;

    nvmtl_isa_entry_meta_t req_meta = *base_meta;
    nvmtl_isa_cache_key_t key;
    memset(&key, 0, sizeof(key));
    int specialized = 0;

    if (fc_or_null) {
        nvmtl_isa_entry_meta_t spec_meta;
        memset(&spec_meta, 0, sizeof(spec_meta));
        nvmtl_funcconst_status_t fcst =
            nvmtl_funcconst_compute_isa_key(fc_or_null, base_meta, &spec_meta, &key);
        if (fcst != NVMTL_FUNCCONST_OK) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_FUNCCONST_ERROR, (int32_t)fcst, out_decision);
        }
        bus->counters.bus_funcconst_specializations++;
        req_meta = spec_meta;
        specialized = 1;
    } else {
        nvmtl_isa_status_t ist = nvmtl_isa_cache_compute_key(base_meta, &key);
        if (ist != NVMTL_ISA_OK) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)ist, out_decision);
        }
    }

    /* Ensure fixed-table capacity before touching the core runtime. */
    bus_pipeline_slot *free_pslot = NULL;
    int have_res_slot = 0;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_PIPELINES; i++) {
        if (!bus->pipelines[i].used) { free_pslot = &bus->pipelines[i]; break; }
    }
    if (!free_pslot) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_RESOURCES; i++) {
        if (!bus->resources[i].used) { have_res_slot = 1; break; }
    }
    if (!have_res_slot) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }

    uint64_t handle = 0ull;
    nvmtl_native_core_pipeline_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    nvmtl_native_core_runtime_status st = nvmtl_native_core_runtime_resolve_pipeline(
        bus->core, &req_meta, compile_fn, compile_ctx, &handle, &cinfo);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);

    bus_pipeline_slot *existing = bus_pipeline_lookup(bus, handle);
    if (existing) {
        existing->bus_refcount++;
        out_pipeline->pipeline_handle = handle;
        out_pipeline->isa_res_handle = existing->isa_res_handle;
        out_pipeline->core = cinfo;
        out_pipeline->key = cinfo.key;
        out_pipeline->specialized = existing->specialized;
        bus_decide_ok(bus, op, out_decision);
        return NVMTL_NATIVE_BUS_OK;
    }

    uint64_t isa_res = 0ull;
    if (!bus_resource_slot_alloc(bus, NVMTL_NATIVE_BUS_RES_EXTERNAL_BO,
                                 cinfo.isa_bo_handle, cinfo.isa_gpu_va, cinfo.isa_bo_size,
                                 0ull, 0u, 0, &isa_res)) {
        (void)nvmtl_native_core_runtime_release_pipeline(bus->core, handle);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }
    bus->counters.bus_resources_registered++;

    free_pslot->used = 1;
    free_pslot->bus_refcount = 1u;
    free_pslot->pipeline_handle = handle;
    free_pslot->isa_res_handle = isa_res;
    free_pslot->key = cinfo.key;
    free_pslot->specialized = specialized;

    out_pipeline->pipeline_handle = handle;
    out_pipeline->isa_res_handle = isa_res;
    out_pipeline->core = cinfo;
    out_pipeline->key = cinfo.key;
    out_pipeline->specialized = specialized;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_funcconst_specialize(nvmtl_native_bus *bus,
                                                              const nvmtl_isa_entry_meta_t *base_meta,
                                                              const nvmtl_funcconst_table_t *fc,
                                                              nvmtl_isa_entry_meta_t *out_specialized_meta,
                                                              nvmtl_isa_cache_key_t *out_key,
                                                              nvmtl_native_bus_decision *out_decision)
{
    const char *op = "funcconst.specialize";
    if (out_specialized_meta) memset(out_specialized_meta, 0, sizeof(*out_specialized_meta));
    if (out_key) memset(out_key, 0, sizeof(*out_key));
    if (!bus || !base_meta || !fc || !out_specialized_meta || !out_key) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;

    nvmtl_funcconst_status_t fcst =
        nvmtl_funcconst_compute_isa_key(fc, base_meta, out_specialized_meta, out_key);
    if (fcst != NVMTL_FUNCCONST_OK) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_FUNCCONST_ERROR, (int32_t)fcst, out_decision);
    }
    bus->counters.bus_funcconst_specializations++;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_pipeline_release(nvmtl_native_bus *bus,
                                                          uint64_t pipeline_handle,
                                                          nvmtl_native_bus_decision *out_decision)
{
    const char *op = "pipeline.release";
    if (!bus) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    bus_pipeline_slot *pslot = bus_pipeline_lookup(bus, pipeline_handle);
    if (!pslot) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    nvmtl_native_core_runtime_status st =
        nvmtl_native_core_runtime_release_pipeline(bus->core, pipeline_handle);
    if (st != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, st, out_decision);

    bus->counters.bus_pipelines_released++;
    if (pslot->bus_refcount > 1u) {
        pslot->bus_refcount--;
    } else {
        uint64_t isa_res = pslot->isa_res_handle;
        memset(pslot, 0, sizeof(*pslot));
        if (isa_res != 0ull) bus_internal_release_resource(bus, isa_res, 1);
    }
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

/* ---- Public: Compute Bridge ------------------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_compute_dispatch(nvmtl_native_bus *bus,
                                                          nvmtl_native_bus_cmdbuf *cb,
                                                          const nvmtl_native_bus_compute_dispatch_desc *desc,
                                                          nvmtl_native_bus_decision *out_decision)
{
    const char *op = "compute.dispatch";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!desc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_COMPUTE, op, out_decision, &rj)) return rj;
    if (desc->pipeline_handle == 0ull || desc->grid_x == 0u || desc->grid_y == 0u ||
        desc->grid_z == 0u || desc->tg_x == 0u || desc->tg_y == 0u || desc->tg_z == 0u) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, 0, out_decision);
    }
    uint64_t tg_inv = (uint64_t)desc->tg_x * (uint64_t)desc->tg_y * (uint64_t)desc->tg_z;
    if (tg_inv > 1024ull) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, 0, out_decision);
    }

    nvmtl_native_core_pipeline_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    nvmtl_native_core_runtime_status pst =
        nvmtl_native_core_runtime_get_pipeline_info(bus->core, desc->pipeline_handle, &pinfo);
    if (pst != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, pst, out_decision);
    if (pinfo.isa_gpu_va == 0ull || !bus_va_canonical(pinfo.isa_gpu_va)) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, 0, out_decision);
    }

    /* Wave 12 / W12-NM1: fail closed. The unified bus has no hardware-verified complete compute
     * dispatch sequence (COMPUTE_PGM_LO/HI, PGM_RSRC1/2/3, RESOURCE_LIMITS, TMPRING/scratch and
     * ACQUIRE/RELEASE_MEM from a validated ISA + USER_DATA binding). The previous emitter wrote
     * only PGM_LO/HI + NUM_THREAD + DISPATCH_DIRECT, which wedges the MEC; until a proven emitter
     * is wired, route compute to the untouched RADV path (PASSTHROUGH / FALLBACK_UNSUPPORTED). */
    return bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_OP, 0, out_decision);
}
/* ---- Public: Blit Encoder Bridge -------------------------------------------------------------------------------- */

typedef nvmtl_native_blit_status (*bus_blit_emit_fn)(nvmtl_native_blit_ctx *ctx, const void *arg);

typedef struct {
    int                                is_tex;
    const nvmtl_native_blit_buffer    *buf;
    const nvmtl_native_blit_texture   *tex;
} bus_blit_pin;

static nvmtl_native_bus_status bus_blit_map_status(nvmtl_native_bus *bus, const char *op,
                                                   nvmtl_native_blit_status st,
                                                   nvmtl_native_bus_decision *out)
{
    switch (st) {
    case NVMTL_NBLIT_ERR_FORMAT:
    case NVMTL_NBLIT_ERR_FORMAT_MISMATCH:
        return bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT,
                                      (int32_t)st, out);
    case NVMTL_NBLIT_ERR_SAMPLE_COUNT:
    case NVMTL_NBLIT_ERR_TYPE:
    case NVMTL_NBLIT_ERR_UNSUPPORTED_OP:
        return bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_OP,
                                      (int32_t)st, out);
    case NVMTL_NBLIT_ERR_OVERLAP:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OVERLAP, (int32_t)st, out);
    case NVMTL_NBLIT_ERR_ALIGN:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_MISALIGNED, (int32_t)st, out);
    case NVMTL_NBLIT_ERR_PITCH:
    case NVMTL_NBLIT_ERR_OOB:
    case NVMTL_NBLIT_ERR_OVERFLOW:
    case NVMTL_NBLIT_ERR_ZERO_LENGTH:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, (int32_t)st, out);
    case NVMTL_NBLIT_ERR_IB_OVERFLOW:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_IB_CAPACITY, (int32_t)st, out);
    case NVMTL_NBLIT_ERR_INVALID_IB:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_PM4_MALFORMED, (int32_t)st, out);
    case NVMTL_NBLIT_ERR_MIPMAP:
    case NVMTL_NBLIT_ERR_ARG:
    default:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)st, out);
    }
}

static nvmtl_native_bus_status bus_blit_run(nvmtl_native_bus *bus,
                                            nvmtl_native_bus_cmdbuf *cb,
                                            const char *op,
                                            bus_blit_emit_fn emit,
                                            const void *arg,
                                            const bus_blit_pin *pins,
                                            uint32_t n_pins,
                                            nvmtl_native_bus_decision *out_decision)
{
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_COMPUTE, op, out_decision, &rj)) return rj;

    size_t cap = (bus->effective_ib_cap < 1024u) ? (size_t)bus->effective_ib_cap : 1024u;
    if (cap == 0u) cap = 1u;
    uint32_t *ib = NULL;
    nvmtl_native_blit_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    nvmtl_native_blit_status bst = NVMTL_NBLIT_OK;
    const int prior_packets = (nvmtl_native_core_cmdbuf_ib_dwords(cb->core) > 0u) ? 1 : 0;

    for (int attempt = 0; attempt < 32; attempt++) {
        ib = (uint32_t *)calloc(cap, sizeof(uint32_t));
        if (!ib) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_NOMEM,
                                     NVMTL_NATIVE_REASON_CORE_ERROR, 0, out_decision);
        }
        if (nvmtl_nblit_init(&ctx, ib, cap) != NVMTL_NBLIT_OK) {
            free(ib);
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
        }
        /* Hardware-safe production contract: CP-DMA + verified barrier packets only. */
        ctx.allow_unverified_compute_plan = 0;
        ctx.force_raw_wait_first_dma = prior_packets;
        bst = emit(&ctx, arg);
        if (bst == NVMTL_NBLIT_ERR_IB_OVERFLOW && cap < (size_t)bus->effective_ib_cap) {
            free(ib);
            ib = NULL;
            size_t next = cap * 2u;
            if (next > (size_t)bus->effective_ib_cap) next = (size_t)bus->effective_ib_cap;
            cap = next;
            continue;
        }
        break;
    }
    if (bst != NVMTL_NBLIT_OK) {
        free(ib);
        return bus_blit_map_status(bus, op, bst, out_decision);
    }
    size_t dwords = ctx.ib_dwords;
    if (dwords == 0u || dwords > (size_t)bus->effective_ib_cap) {
        free(ib);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_IB_CAPACITY, 0, out_decision);
    }
    uint32_t cur = nvmtl_native_core_cmdbuf_ib_dwords(cb->core);
    if ((uint64_t)cur + (uint64_t)dwords > (uint64_t)bus->effective_ib_cap) {
        free(ib);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_IB_CAPACITY, 0, out_decision);
    }

    /* Strict hardware-safety gate: no compute-dispatch plan packet may ever reach the bus IB
     * (it has no verified blit shader ISA / COMPUTE_PGM setup and hangs the MEC on 780M). */
    nvmtl_native_blit_ib_verify_info vinfo;
    memset(&vinfo, 0, sizeof(vinfo));
    size_t bad_at = 0u;
    if (nvmtl_nblit_verify_ib_safe(ib, dwords, &vinfo, &bad_at) != NVMTL_NBLIT_OK) {
        free(ib);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_PM4_MALFORMED, (int32_t)bad_at, out_decision);
    }

    for (uint32_t i = 0u; i < n_pins; i++) {
        uint64_t va = 0ull, size = 0ull;
        if (pins[i].is_tex && pins[i].tex) {
            nvmtl_native_blit_tex_layout lay;
            memset(&lay, 0, sizeof(lay));
            nvmtl_native_blit_status lst = nvmtl_nblit_texture_layout_get(pins[i].tex, 0u, 0u, &lay);
            if (lst != NVMTL_NBLIT_OK) {
                free(ib);
                return bus_blit_map_status(bus, op, lst, out_decision);
            }
            va = pins[i].tex->gpu_va;
            size = lay.total_size;
        } else if (pins[i].buf) {
            va = pins[i].buf->gpu_va;
            size = pins[i].buf->size_bytes;
        } else {
            continue;
        }
        nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, va, size, op, out_decision);
        if (pst != NVMTL_NATIVE_BUS_OK) {
            free(ib);
            return pst;
        }
    }

    nvmtl_native_core_runtime_status est =
        nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb->core, ib, (uint32_t)dwords);
    free(ib);
    if (est != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, est, out_decision);

    bus->counters.bus_blit_ops++;
    bus->counters.bus_blit_pm4_dwords += (uint64_t)dwords;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

typedef struct {
    const nvmtl_native_blit_buffer *dst;
    uint64_t offset;
    uint64_t length;
    uint8_t value;
} bus_blit_fill_args;

static nvmtl_native_blit_status bus_blit_emit_fill(nvmtl_native_blit_ctx *ctx, const void *a)
{
    const bus_blit_fill_args *x = (const bus_blit_fill_args *)a;
    return nvmtl_nblit_fill_buffer(ctx, x->dst, x->offset, x->length, x->value);
}

nvmtl_native_bus_status nvmtl_native_bus_blit_fill_buffer(nvmtl_native_bus *bus,
                                                          nvmtl_native_bus_cmdbuf *cb,
                                                          const nvmtl_native_blit_buffer *dst,
                                                          uint64_t offset,
                                                          uint64_t length,
                                                          uint8_t value,
                                                          nvmtl_native_bus_decision *out_decision)
{
    bus_blit_fill_args args = { dst, offset, length, value };
    bus_blit_pin pins[1];
    memset(pins, 0, sizeof(pins));
    pins[0].buf = dst;
    return bus_blit_run(bus, cb, "blit.fill_buffer", bus_blit_emit_fill, &args,
                        pins, 1u, out_decision);
}

typedef struct {
    const nvmtl_native_blit_buffer *src;
    uint64_t src_offset;
    const nvmtl_native_blit_buffer *dst;
    uint64_t dst_offset;
    uint64_t size;
} bus_blit_copy_buf_args;

static nvmtl_native_blit_status bus_blit_emit_copy_buf(nvmtl_native_blit_ctx *ctx, const void *a)
{
    const bus_blit_copy_buf_args *x = (const bus_blit_copy_buf_args *)a;
    return nvmtl_nblit_copy_buffer(ctx, x->src, x->src_offset, x->dst, x->dst_offset, x->size);
}

nvmtl_native_bus_status nvmtl_native_bus_blit_copy_buffer(nvmtl_native_bus *bus,
                                                          nvmtl_native_bus_cmdbuf *cb,
                                                          const nvmtl_native_blit_buffer *src,
                                                          uint64_t src_offset,
                                                          const nvmtl_native_blit_buffer *dst,
                                                          uint64_t dst_offset,
                                                          uint64_t size,
                                                          nvmtl_native_bus_decision *out_decision)
{
    bus_blit_copy_buf_args args = { src, src_offset, dst, dst_offset, size };
    bus_blit_pin pins[2];
    memset(pins, 0, sizeof(pins));
    pins[0].buf = src;
    pins[1].buf = dst;
    return bus_blit_run(bus, cb, "blit.copy_buffer", bus_blit_emit_copy_buf, &args,
                        pins, 2u, out_decision);
}

static nvmtl_native_blit_status bus_blit_emit_buf_to_tex(nvmtl_native_blit_ctx *ctx, const void *a)
{
    const nvmtl_native_bus_blit_buffer_to_texture_desc *d =
        (const nvmtl_native_bus_blit_buffer_to_texture_desc *)a;
    return nvmtl_nblit_copy_buffer_to_texture(
        ctx, d->src, d->src_offset, d->src_bytes_per_row, d->src_bytes_per_image,
        d->dst_tex, d->dst_slice, d->dst_level, d->dst_x, d->dst_y, d->dst_z,
        d->width, d->height, d->depth);
}

nvmtl_native_bus_status nvmtl_native_bus_blit_copy_buffer_to_texture(
    nvmtl_native_bus *bus,
    nvmtl_native_bus_cmdbuf *cb,
    const nvmtl_native_bus_blit_buffer_to_texture_desc *desc,
    nvmtl_native_bus_decision *out_decision)
{
    const char *op = "blit.copy_buffer_to_texture";
    if (!desc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    bus_blit_pin pins[2];
    memset(pins, 0, sizeof(pins));
    pins[0].buf = desc->src;
    pins[1].is_tex = 1;
    pins[1].tex = desc->dst_tex;
    return bus_blit_run(bus, cb, op, bus_blit_emit_buf_to_tex, desc, pins, 2u, out_decision);
}

static nvmtl_native_blit_status bus_blit_emit_tex_to_buf(nvmtl_native_blit_ctx *ctx, const void *a)
{
    const nvmtl_native_bus_blit_texture_to_buffer_desc *d =
        (const nvmtl_native_bus_blit_texture_to_buffer_desc *)a;
    return nvmtl_nblit_copy_texture_to_buffer(
        ctx, d->src_tex, d->src_slice, d->src_level, d->src_x, d->src_y, d->src_z,
        d->width, d->height, d->depth,
        d->dst, d->dst_offset, d->dst_bytes_per_row, d->dst_bytes_per_image);
}

nvmtl_native_bus_status nvmtl_native_bus_blit_copy_texture_to_buffer(
    nvmtl_native_bus *bus,
    nvmtl_native_bus_cmdbuf *cb,
    const nvmtl_native_bus_blit_texture_to_buffer_desc *desc,
    nvmtl_native_bus_decision *out_decision)
{
    const char *op = "blit.copy_texture_to_buffer";
    if (!desc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    bus_blit_pin pins[2];
    memset(pins, 0, sizeof(pins));
    pins[0].is_tex = 1;
    pins[0].tex = desc->src_tex;
    pins[1].buf = desc->dst;
    return bus_blit_run(bus, cb, op, bus_blit_emit_tex_to_buf, desc, pins, 2u, out_decision);
}

static nvmtl_native_blit_status bus_blit_emit_tex_to_tex(nvmtl_native_blit_ctx *ctx, const void *a)
{
    const nvmtl_native_bus_blit_texture_to_texture_desc *d =
        (const nvmtl_native_bus_blit_texture_to_texture_desc *)a;
    return nvmtl_nblit_copy_texture_to_texture(
        ctx, d->src_tex, d->src_slice, d->src_level, d->src_x, d->src_y, d->src_z,
        d->dst_tex, d->dst_slice, d->dst_level, d->dst_x, d->dst_y, d->dst_z,
        d->width, d->height, d->depth);
}

nvmtl_native_bus_status nvmtl_native_bus_blit_copy_texture_to_texture(
    nvmtl_native_bus *bus,
    nvmtl_native_bus_cmdbuf *cb,
    const nvmtl_native_bus_blit_texture_to_texture_desc *desc,
    nvmtl_native_bus_decision *out_decision)
{
    const char *op = "blit.copy_texture_to_texture";
    if (!desc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    bus_blit_pin pins[2];
    memset(pins, 0, sizeof(pins));
    pins[0].is_tex = 1;
    pins[0].tex = desc->src_tex;
    pins[1].is_tex = 1;
    pins[1].tex = desc->dst_tex;
    return bus_blit_run(bus, cb, op, bus_blit_emit_tex_to_tex, desc, pins, 2u, out_decision);
}

typedef struct {
    const nvmtl_native_blit_texture *tex;
    uint32_t flags;
} bus_blit_mip_args;

static nvmtl_native_blit_status bus_blit_emit_mips(nvmtl_native_blit_ctx *ctx, const void *a)
{
    const bus_blit_mip_args *x = (const bus_blit_mip_args *)a;
    return nvmtl_nblit_generate_mipmaps(ctx, x->tex, x->flags);
}

nvmtl_native_bus_status nvmtl_native_bus_blit_generate_mipmaps(nvmtl_native_bus *bus,
                                                               nvmtl_native_bus_cmdbuf *cb,
                                                               const nvmtl_native_blit_texture *tex,
                                                               uint32_t flags,
                                                               nvmtl_native_bus_decision *out_decision)
{
    bus_blit_mip_args args = { tex, flags };
    bus_blit_pin pins[1];
    memset(pins, 0, sizeof(pins));
    pins[0].is_tex = 1;
    pins[0].tex = tex;
    return bus_blit_run(bus, cb, "blit.generate_mipmaps", bus_blit_emit_mips, &args,
                        pins, 1u, out_decision);
}

typedef struct {
    const nvmtl_native_blit_buffer *buf;
} bus_blit_sync_args;

static nvmtl_native_blit_status bus_blit_emit_sync(nvmtl_native_blit_ctx *ctx, const void *a)
{
    const bus_blit_sync_args *x = (const bus_blit_sync_args *)a;
    return nvmtl_nblit_synchronize_resource(ctx, x->buf);
}

nvmtl_native_bus_status nvmtl_native_bus_blit_synchronize_resource(nvmtl_native_bus *bus,
                                                                   nvmtl_native_bus_cmdbuf *cb,
                                                                   const nvmtl_native_blit_buffer *buf,
                                                                   nvmtl_native_bus_decision *out_decision)
{
    bus_blit_sync_args args = { buf };
    bus_blit_pin pins[1];
    memset(pins, 0, sizeof(pins));
    pins[0].buf = buf;
    return bus_blit_run(bus, cb, "blit.synchronize_resource", bus_blit_emit_sync, &args,
                        pins, 1u, out_decision);
}

/* ---- Public: Extended Render Bridge ----------------------------------------------------------------------------- */

static nvmtl_native_bus_status bus_render_ext_emit_error(nvmtl_native_bus *bus, const char *op,
                                                         nvmtl_gfx11_ext_status st,
                                                         nvmtl_native_bus_decision *out)
{
    switch (st) {
    case NVMTL_GFX11_EXT_ERR_FORMAT:
        return bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT,
                                      (int32_t)st, out);
    case NVMTL_GFX11_EXT_ERR_BLEND:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)st, out);
    case NVMTL_GFX11_EXT_ERR_RT_VA:
    case NVMTL_GFX11_EXT_ERR_RT_DIM:
    case NVMTL_GFX11_EXT_ERR_RT_PITCH:
    case NVMTL_GFX11_EXT_ERR_INDIRECT:
    case NVMTL_GFX11_EXT_ERR_DRAW:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, (int32_t)st, out);
    case NVMTL_GFX11_EXT_ERR_MSAA:
    case NVMTL_GFX11_EXT_ERR_DEPTH:
    case NVMTL_GFX11_EXT_ERR_RESOLVE:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)st, out);
    case NVMTL_GFX11_EXT_ERR_OVERFLOW:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_IB_CAPACITY, (int32_t)st, out);
    case NVMTL_GFX11_EXT_ERR_VALIDATE:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_PM4_MALFORMED, (int32_t)st, out);
    case NVMTL_GFX11_EXT_ERR_ARG:
    default:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)st, out);
    }
}

static nvmtl_native_bus_status bus_render_ext_finish(nvmtl_native_bus *bus,
                                                     nvmtl_native_bus_cmdbuf *cb,
                                                     const char *op,
                                                     const uint32_t *ib, uint32_t ndw,
                                                     const uint64_t *vas,
                                                     const uint64_t *sizes,
                                                     uint32_t n_pins,
                                                     nvmtl_native_bus_decision *out_decision)
{
    if (ndw > 0u) {
        uint32_t cur = nvmtl_native_core_cmdbuf_ib_dwords(cb->core);
        if (cur > bus->effective_ib_cap || ndw > bus->effective_ib_cap - cur) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                     NVMTL_NATIVE_REASON_IB_CAPACITY, 0, out_decision);
        }
        for (uint32_t i = 0u; i < n_pins; i++) {
            nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, vas[i], sizes[i], op, out_decision);
            if (pst != NVMTL_NATIVE_BUS_OK) return pst;
        }
        nvmtl_native_core_runtime_status est =
            nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb->core, ib, ndw);
        if (est != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, est, out_decision);
        bus->counters.bus_render_pm4_dwords += (uint64_t)ndw;
    }
    bus->counters.bus_render_ops++;
    bus->counters.bus_render_ext_ops++;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_render_ext_cb0(nvmtl_native_bus *bus,
                                                        nvmtl_native_bus_cmdbuf *cb,
                                                        const nvmtl_gfx11_ext_rt_desc *rt,
                                                        nvmtl_gfx11_blend_mode blend,
                                                        uint32_t spi_shader_col_format,
                                                        nvmtl_native_bus_decision *out_decision)
{
    const char *op = "render_ext.cb0";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!rt) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[512];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tmp, sizeof(tmp) / sizeof(tmp[0]));
    nvmtl_gfx11_ext_status est = nvmtl_gfx11_ext_emit_cb0(&ib, rt, blend, spi_shader_col_format, NULL);
    if (est != NVMTL_GFX11_EXT_OK) return bus_render_ext_emit_error(bus, op, est, out_decision);

    uint64_t vas[1] = { rt->gpu_va };
    uint64_t sizes[1] = { nvmtl_gfx11_ext_rt_min_span_bytes(rt) };
    uint32_t npins = (sizes[0] > 0ull) ? 1u : 0u;
    return bus_render_ext_finish(bus, cb, op, ib.buf, (uint32_t)ib.ndw, vas, sizes, npins, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_render_ext_msaa_state(nvmtl_native_bus *bus,
                                                               nvmtl_native_bus_cmdbuf *cb,
                                                               const nvmtl_gfx11_ext_rt_desc *rt,
                                                               const nvmtl_gfx11_ext_depth_desc *depth_or_null,
                                                               nvmtl_native_bus_decision *out_decision)
{
    const char *op = "render_ext.msaa_state";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!rt) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    nvmtl_gfx11_ext_msaa_state st;
    memset(&st, 0, sizeof(st));
    nvmtl_gfx11_ext_status est = nvmtl_gfx11_ext_encode_msaa_state_for_rt(rt, depth_or_null, &st);
    if (est != NVMTL_GFX11_EXT_OK) return bus_render_ext_emit_error(bus, op, est, out_decision);

    uint32_t tmp[512];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tmp, sizeof(tmp) / sizeof(tmp[0]));
    est = nvmtl_gfx11_ext_emit_msaa_state(&ib, &st);
    if (est != NVMTL_GFX11_EXT_OK) return bus_render_ext_emit_error(bus, op, est, out_decision);

    uint64_t vas[2];
    uint64_t sizes[2];
    uint32_t npins = 0u;
    vas[npins] = rt->gpu_va;
    sizes[npins] = nvmtl_gfx11_ext_rt_min_span_bytes(rt);
    if (sizes[npins] > 0ull) npins++;
    if (st.depth_active) {
        uint64_t zspan = (uint64_t)rt->width * (uint64_t)rt->height * 4ull *
                         (uint64_t)(st.depth_sample_count ? st.depth_sample_count : 1u);
        vas[npins] = st.depth_z_va;
        sizes[npins] = zspan;
        if (zspan > 0ull) npins++;
    }
    return bus_render_ext_finish(bus, cb, op, ib.buf, (uint32_t)ib.ndw, vas, sizes, npins, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_render_ext_msaa_restore_1x(nvmtl_native_bus *bus,
                                                                    nvmtl_native_bus_cmdbuf *cb,
                                                                    nvmtl_native_bus_decision *out_decision)
{
    const char *op = "render_ext.msaa_restore_1x";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[256];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tmp, sizeof(tmp) / sizeof(tmp[0]));
    nvmtl_gfx11_ext_status est = nvmtl_gfx11_ext_emit_msaa_restore_1x(&ib);
    if (est != NVMTL_GFX11_EXT_OK) return bus_render_ext_emit_error(bus, op, est, out_decision);
    return bus_render_ext_finish(bus, cb, op, ib.buf, (uint32_t)ib.ndw, NULL, NULL, 0u, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_render_ext_resolve(nvmtl_native_bus *bus,
                                                            nvmtl_native_bus_cmdbuf *cb,
                                                            const nvmtl_gfx11_ext_resolve_desc *desc,
                                                            nvmtl_native_bus_decision *out_decision)
{
    const char *op = "render_ext.resolve";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!desc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[512];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tmp, sizeof(tmp) / sizeof(tmp[0]));
    uint32_t ndw = 0u;
    nvmtl_gfx11_ext_status est = nvmtl_gfx11_ext_emit_resolve(&ib, desc, &ndw);
    if (est != NVMTL_GFX11_EXT_OK) return bus_render_ext_emit_error(bus, op, est, out_decision);

    uint64_t vas[2] = { desc->src.gpu_va, desc->dst.gpu_va };
    uint64_t sizes[2] = { desc->src_span_bytes, desc->dst_span_bytes };
    return bus_render_ext_finish(bus, cb, op, ib.buf, ndw ? ndw : (uint32_t)ib.ndw,
                                 vas, sizes, 2u, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_render_ext_num_instances(nvmtl_native_bus *bus,
                                                                  nvmtl_native_bus_cmdbuf *cb,
                                                                  uint32_t instance_count,
                                                                  nvmtl_native_bus_decision *out_decision)
{
    const char *op = "render_ext.num_instances";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[32];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tmp, sizeof(tmp) / sizeof(tmp[0]));
    uint32_t ndw = 0u;
    nvmtl_gfx11_ext_status est = nvmtl_gfx11_ext_emit_num_instances(&ib, instance_count, &ndw);
    if (est != NVMTL_GFX11_EXT_OK) return bus_render_ext_emit_error(bus, op, est, out_decision);
    return bus_render_ext_finish(bus, cb, op, ib.buf, ndw ? ndw : (uint32_t)ib.ndw,
                                 NULL, NULL, 0u, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_render_ext_draw_offsets(nvmtl_native_bus *bus,
                                                                 nvmtl_native_bus_cmdbuf *cb,
                                                                 uint32_t base_vertex,
                                                                 uint32_t base_instance,
                                                                 uint32_t vs_user_data_slot,
                                                                 nvmtl_native_bus_decision *out_decision)
{
    const char *op = "render_ext.draw_offsets";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[64];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tmp, sizeof(tmp) / sizeof(tmp[0]));
    uint32_t ndw = 0u;
    nvmtl_gfx11_ext_status est =
        nvmtl_gfx11_ext_emit_draw_offsets(&ib, base_vertex, base_instance, vs_user_data_slot, &ndw);
    if (est != NVMTL_GFX11_EXT_OK) return bus_render_ext_emit_error(bus, op, est, out_decision);
    return bus_render_ext_finish(bus, cb, op, ib.buf, ndw ? ndw : (uint32_t)ib.ndw,
                                 NULL, NULL, 0u, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_render_ext_indirect_draw(nvmtl_native_bus *bus,
                                                                  nvmtl_native_bus_cmdbuf *cb,
                                                                  const nvmtl_gfx11_ext_indirect_desc *desc,
                                                                  nvmtl_native_bus_decision *out_decision)
{
    const char *op = "render_ext.indirect_draw";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!desc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[512];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tmp, sizeof(tmp) / sizeof(tmp[0]));
    uint32_t ndw = 0u;
    nvmtl_gfx11_ext_status est = nvmtl_gfx11_ext_emit_indirect_draw(&ib, desc, &ndw);
    if (est != NVMTL_GFX11_EXT_OK) return bus_render_ext_emit_error(bus, op, est, out_decision);

    uint64_t vas[2];
    uint64_t sizes[2];
    uint32_t npins = 0u;
    if (ndw > 0u) {
        vas[npins] = desc->buffer_va;
        sizes[npins] = desc->buffer_size;
        npins++;
        if (desc->index_type != NVMTL_GFX11_INDEX_NONE) {
            vas[npins] = desc->index_buffer_va;
            sizes[npins] = desc->index_buffer_size;
            npins++;
        }
    }
    return bus_render_ext_finish(bus, cb, op, ib.buf, ndw ? ndw : (uint32_t)ib.ndw,
                                 vas, sizes, npins, out_decision);
}

/* ---- Public: Multi-Pass Render Coordinator Bridge -------------------------------------------------------------- */

typedef struct {
    nvmtl_native_bus             *bus;
    nvmtl_native_bus_cmdbuf      *cb;
    const nvmtl_mp_cb_capture    *capture;
    uint64_t                      temp_res[NVMTL_NATIVE_BUS_MAX_CMDBUF_TEMP_BOS];
    uint32_t                      n_temp;
    nvmtl_native_route_reason     last_reason;
} bus_mp_ctx;

static int bus_mp_alloc_internal(bus_mp_ctx *c, uint64_t size, uint32_t flags,
                                 uint64_t *out_res_handle, uint64_t *out_va, uint64_t *out_size,
                                 void **out_cpu)
{
    if (!c || !out_res_handle || !out_va || !out_size) return -1;
    if (c->n_temp >= NVMTL_NATIVE_BUS_MAX_CMDBUF_TEMP_BOS ||
        c->cb->n_temp_res + c->n_temp >= NVMTL_NATIVE_BUS_MAX_CMDBUF_TEMP_BOS) {
        c->last_reason = NVMTL_NATIVE_REASON_CAPACITY;
        return -1;
    }
    uint64_t bo = 0ull;
    nvmtl_native_bo_info info;
    memset(&info, 0, sizeof(info));
    nvmtl_native_core_runtime_status st = nvmtl_native_core_runtime_bo_alloc(
        c->bus->core, size, 4096ull, flags, &bo, &info);
    if (st != NVMTL_CORE_RT_OK) {
        if (st == NVMTL_CORE_RT_ERR_DEVICE_LOST) c->bus->quarantined = 1;
        c->last_reason = (st == NVMTL_CORE_RT_ERR_CAPACITY)
                             ? NVMTL_NATIVE_REASON_CAPACITY
                             : (st == NVMTL_CORE_RT_ERR_NOMEM ? NVMTL_NATIVE_REASON_CAPACITY
                                                              : NVMTL_NATIVE_REASON_CORE_ERROR);
        return -1;
    }
    uint64_t res = 0ull;
    if (!bus_resource_slot_alloc(c->bus, NVMTL_NATIVE_BUS_RES_INTERNAL_BO, bo,
                                 info.gpu_va, info.size, 0ull, 0u, 1, &res)) {
        (void)nvmtl_native_core_runtime_bo_unref(c->bus->core, bo);
        c->last_reason = NVMTL_NATIVE_REASON_CAPACITY;
        return -1;
    }
    c->bus->counters.bus_resources_registered++;
    c->temp_res[c->n_temp++] = res;
    *out_res_handle = res;
    *out_va = info.gpu_va;
    *out_size = info.size;
    if (out_cpu) *out_cpu = info.cpu_ptr;
    return 0;
}

static int bus_mp_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    bus_mp_ctx *c = (bus_mp_ctx *)ctx;
    if (!c || !isa || dwords == 0u || !out_va) {
        if (c) c->last_reason = NVMTL_NATIVE_REASON_INVALID_ARG;
        return -1;
    }
    uint64_t nbytes = (uint64_t)dwords * 4ull;
    if (nbytes > 0x7FFFFFFFull) {
        c->last_reason = NVMTL_NATIVE_REASON_CAPACITY;
        return -1;
    }
    uint64_t res = 0ull, va = 0ull, sz = 0ull;
    void *cpu = NULL;
    if (bus_mp_alloc_internal(c, nbytes, NVMTL_NATIVE_BO_CPU_MAPPED, &res, &va, &sz, &cpu) != 0)
        return -1;
    if (cpu) memcpy(cpu, isa, (size_t)nbytes);
    *out_va = va;
    return 0;
}

static int bus_mp_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves,
                                uint64_t *out_va, uint32_t *out_bytes)
{
    bus_mp_ctx *c = (bus_mp_ctx *)ctx;
    if (!c || !out_va || !out_bytes || bpw == 0u || waves == 0u) {
        if (c) c->last_reason = NVMTL_NATIVE_REASON_INVALID_ARG;
        return -1;
    }
    uint64_t need = (uint64_t)bpw * (uint64_t)waves;
    if (need == 0ull || need > 0x7FFFFFFFull) {
        c->last_reason = NVMTL_NATIVE_REASON_CAPACITY;
        return -1;
    }
    uint64_t res = 0ull, va = 0ull, sz = 0ull;
    if (bus_mp_alloc_internal(c, need, 0u, &res, &va, &sz, NULL) != 0) return -1;
    *out_va = va;
    *out_bytes = (uint32_t)need;
    return 0;
}

static int bus_mp_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                            const uint64_t *poison_va, const uint64_t *poison_size,
                            uint32_t n_poison, uint64_t *out_seqno)
{
    bus_mp_ctx *c = (bus_mp_ctx *)ctx;
    (void)poison_va;
    (void)poison_size;
    (void)n_poison;
    if (!c || !c->bus || !c->cb || !ib || !out_seqno || dwords < 3u) {
        if (c) c->last_reason = NVMTL_NATIVE_REASON_INVALID_ARG;
        return -1;
    }
    if (ib[dwords - 2u] != NVMTL_PM4_VERIFIED_CLEAR_NOP ||
        ib[dwords - 1u] != NVMTL_PM4_VERIFIED_CLEAR_NOP) {
        c->last_reason = NVMTL_NATIVE_REASON_PM4_MALFORMED;
        return -1;
    }
    uint32_t payload_dw = dwords - 2u;
    nvmtl_native_bus *bus = c->bus;
    nvmtl_native_bus_cmdbuf *cb = c->cb;

    if (bus_is_quarantined_mut(bus)) {
        c->last_reason = NVMTL_NATIVE_REASON_QUARANTINED;
        return -1;
    }

    /* Pin all deduplicated native VMID B buffers captured across all passes. */
    if (c->capture) {
        uint32_t n_nb = nvmtl_mp_cb_capture_native_buf_count(c->capture);
        for (uint32_t i = 0u; i < n_nb; i++) {
            void *nb = NULL;
            uint64_t va = 0ull, sz = 0ull;
            if (nvmtl_mp_cb_capture_native_buf_at(c->capture, i, &nb, &va, &sz) != 0) continue;
            nvmtl_native_route_reason pr = NVMTL_NATIVE_REASON_NONE;
            int32_t pd = 0;
            nvmtl_native_bus_status pst = bus_cb_pin_span(bus, cb, va, sz ? sz : 1ull, &pr, &pd);
            if (pst != NVMTL_NATIVE_BUS_OK) {
                if (pst == NVMTL_NATIVE_BUS_ERR_QUARANTINED)
                    c->last_reason = NVMTL_NATIVE_REASON_QUARANTINED;
                else
                    c->last_reason = pr;
                return -1;
            }
        }
    }

    /* Pin the shared multi-pass 64-bit EOP fence BO and internal temp BOs. */
    if (bus->fence_res_handle != 0ull) {
        nvmtl_native_route_reason pr = NVMTL_NATIVE_REASON_NONE;
        if (bus_cb_pin_resource(bus, cb, bus->fence_res_handle, &pr, NULL) != NVMTL_NATIVE_BUS_OK) {
            c->last_reason = pr;
            return -1;
        }
    }
    for (uint32_t i = 0u; i < c->n_temp; i++) {
        nvmtl_native_route_reason pr = NVMTL_NATIVE_REASON_NONE;
        int32_t pd = 0;
        if (bus_cb_pin_resource(bus, cb, c->temp_res[i], &pr, &pd) != NVMTL_NATIVE_BUS_OK) {
            c->last_reason = pr;
            return -1;
        }
    }

    uint32_t cur = nvmtl_native_core_cmdbuf_ib_dwords(cb->core);
    if (cur > bus->effective_ib_cap || payload_dw > bus->effective_ib_cap - cur) {
        c->last_reason = NVMTL_NATIVE_REASON_IB_CAPACITY;
        return -1;
    }
    nvmtl_native_core_runtime_status est =
        nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb->core, ib, payload_dw);
    if (est != NVMTL_CORE_RT_OK) {
        if (est == NVMTL_CORE_RT_ERR_MALFORMED_PM4)
            c->last_reason = NVMTL_NATIVE_REASON_PM4_MALFORMED;
        else if (est == NVMTL_CORE_RT_ERR_CAPACITY)
            c->last_reason = NVMTL_NATIVE_REASON_IB_CAPACITY;
        else if (est == NVMTL_CORE_RT_ERR_DEVICE_LOST) {
            bus->quarantined = 1;
            c->last_reason = NVMTL_NATIVE_REASON_QUARANTINED;
        } else
            c->last_reason = NVMTL_NATIVE_REASON_CORE_ERROR;
        return -1;
    }
    uint64_t seq = ++bus->mp_seq_counter;
    if (seq == 0ull) seq = ++bus->mp_seq_counter;
    *out_seqno = seq;
    return 0;
}

nvmtl_native_bus_status nvmtl_native_bus_render_multipass(nvmtl_native_bus *bus,
                                                          nvmtl_native_bus_cmdbuf *cb,
                                                          const nvmtl_mp_cb_capture *capture,
                                                          nvmtl_mp_submit_result *out_result,
                                                          nvmtl_native_bus_decision *out_decision)
{
    const char *op = "render.multipass";
    if (out_result) memset(out_result, 0, sizeof(*out_result));
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!capture) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    nvmtl_native_bus_status fst = bus_ensure_fence_bo(bus, out_decision, op);
    if (fst != NVMTL_NATIVE_BUS_OK) return fst;

    void *set0 = calloc(1u, (size_t)NVMTL_NATIVE_BUS_MP_SET0_CAP);
    if (!set0) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_NOMEM,
                                 NVMTL_NATIVE_REASON_CORE_ERROR, 0, out_decision);
    }

    bus_mp_ctx mctx;
    memset(&mctx, 0, sizeof(mctx));
    mctx.bus = bus;
    mctx.cb = cb;
    mctx.capture = capture;

    uint64_t fseq = ++bus->fence_seq_counter;
    if (fseq == 0ull) fseq = ++bus->fence_seq_counter;

    nvmtl_mp_submit_io io;
    memset(&io, 0, sizeof(io));
    io.register_isa = bus_mp_register_isa;
    io.alloc_scratch = bus_mp_alloc_scratch;
    io.submit_ib = bus_mp_submit_ib;
    io.ctx = &mctx;
    io.attr_ring_va = NVMTL_NATIVE_BUS_MP_ATTR_RING_VA;
    io.attr_ring_bytes = NVMTL_NATIVE_BUS_MP_ATTR_RING_BYTES;
    io.set0_va = NVMTL_NATIVE_BUS_MP_SET0_VA;
    io.set0_cpu_buf = set0;
    io.set0_cap = (size_t)NVMTL_NATIVE_BUS_MP_SET0_CAP;
    io.fence_va = bus->fence_va;
    io.fence_seq = fseq;

    nvmtl_mp_submit_result res;
    memset(&res, 0, sizeof(res));
    int rc = nvmtl_mp_encode_and_submit(capture, &io, &res);
    free(set0);
    if (out_result) *out_result = res;

    if (rc == 0 && res.fallback_mask == NVMTL_MP_FB_NONE) {
        for (uint32_t i = 0u; i < mctx.n_temp; i++) {
            cb->temp_res[cb->n_temp_res++] = mctx.temp_res[i];
        }
        bus->counters.bus_render_ops += (uint64_t)res.pass_count;
        bus->counters.bus_mp_submits++;
        if (res.ib_dwords >= 2u)
            bus->counters.bus_render_multipass_pm4_dwords += (uint64_t)(res.ib_dwords - 2u);
        bus_decide_ok(bus, op, out_decision);
        return NVMTL_NATIVE_BUS_OK;
    }

    for (uint32_t i = 0u; i < mctx.n_temp; i++) {
        bus_internal_release_resource(bus, mctx.temp_res[i], 1);
    }
    mctx.n_temp = 0u;

    uint64_t mask = res.fallback_mask ? res.fallback_mask : (NVMTL_MP_FB_IO_OR_SUBMIT);
    if (mask & (NVMTL_MP_FB_GATE_OFF | NVMTL_MP_FB_COMMIT_BRIDGE_OFF)) {
        return bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_OP,
                                      (int32_t)(mask & 0xFFFFu), out_decision);
    }
    if (mask & NVMTL_MP_FB_FEEDBACK_LOOP) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OVERLAP, (int32_t)(mask & 0xFFFFu), out_decision);
    }
    if (mask & NVMTL_MP_FB_NULL_OR_MALFORMED) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)(mask & 0xFFFFu), out_decision);
    }
    if (mask & NVMTL_MP_FB_IO_OR_SUBMIT) {
        switch (mctx.last_reason) {
        case NVMTL_NATIVE_REASON_RESIDENCY_MISSING:
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_RESIDENCY,
                                     NVMTL_NATIVE_REASON_RESIDENCY_MISSING, (int32_t)mask, out_decision);
        case NVMTL_NATIVE_REASON_IB_CAPACITY:
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                     NVMTL_NATIVE_REASON_IB_CAPACITY, (int32_t)mask, out_decision);
        case NVMTL_NATIVE_REASON_PM4_MALFORMED:
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_PM4_MALFORMED, (int32_t)mask, out_decision);
        case NVMTL_NATIVE_REASON_CAPACITY:
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                     NVMTL_NATIVE_REASON_CAPACITY, (int32_t)mask, out_decision);
        case NVMTL_NATIVE_REASON_QUARANTINED:
            bus->quarantined = 1;
            bus->counters.bus_quarantine_rejects++;
            bus_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED,
                             NVMTL_NATIVE_REASON_QUARANTINED, (int32_t)mask, op);
            return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
        case NVMTL_NATIVE_REASON_INVALID_ARG:
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)mask, out_decision);
        default:
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CORE,
                                     NVMTL_NATIVE_REASON_CORE_ERROR, (int32_t)mask, out_decision);
        }
    }
    if (mask & NVMTL_MP_FB_EMPTY_OR_OVERFLOW) {
        if (mctx.last_reason == NVMTL_NATIVE_REASON_IB_CAPACITY) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                     NVMTL_NATIVE_REASON_IB_CAPACITY, (int32_t)mask, out_decision);
        }
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_MP_REJECTED, (int32_t)mask, out_decision);
    }
    if (mask & (NVMTL_MP_FB_PASS_INELIGIBLE | NVMTL_MP_FB_INVARIANT_REJECT |
                NVMTL_MP_FB_MIXED_UNSUPPORTED)) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_MP_REJECTED, (int32_t)mask, out_decision);
    }
    return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                             NVMTL_NATIVE_REASON_MP_REJECTED, (int32_t)mask, out_decision);
}

/* ---- Public: IOSurface Present Bridge --------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_present_record(nvmtl_native_bus *bus,
                                                        nvmtl_native_bus_cmdbuf *cb,
                                                        const nvmtl_present_desc *desc,
                                                        int depth_active,
                                                        uint64_t *out_fence_seq,
                                                        nvmtl_native_bus_decision *out_decision)
{
    const char *op = "present.record";
    if (out_fence_seq) *out_fence_seq = 0ull;
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!desc) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;
    if (depth_active != 0 && depth_active != 1) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }

    int pslot = -1;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_BUS_MAX_PENDING_PRESENTS; i++) {
        if (!bus->presents[i].used) { pslot = (int)i; break; }
    }
    if (pslot < 0) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_CAPACITY, 0, out_decision);
    }

    uint32_t rej = nvmtl_present_validate_desc(desc, NULL);
    if (rej != NVMTL_PRESENT_REJECT_NONE) {
        if (rej & (NVMTL_PRESENT_REJECT_UNSUPPORTED_FORMAT | NVMTL_PRESENT_REJECT_BAD_FOURCC |
                   NVMTL_PRESENT_REJECT_BAD_SHARE_FORMAT)) {
            if (rej & NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING)
                return bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_TILING,
                                              (int32_t)rej, out_decision);
            return bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT,
                                          (int32_t)rej, out_decision);
        }
        if (rej & NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING) {
            return bus_decide_unsupported(bus, op, NVMTL_NATIVE_REASON_UNSUPPORTED_TILING,
                                          (int32_t)rej, out_decision);
        }
        nvmtl_native_route_reason reason = NVMTL_NATIVE_REASON_INVALID_ARG;
        nvmtl_native_bus_status bs = NVMTL_NATIVE_BUS_ERR_INVALID;
        if (rej & (NVMTL_PRESENT_REJECT_MISALIGNED_VA | NVMTL_PRESENT_REJECT_MISALIGNED_PITCH)) {
            reason = NVMTL_NATIVE_REASON_MISALIGNED;
        } else if (rej & (NVMTL_PRESENT_REJECT_BAD_DIMENSIONS | NVMTL_PRESENT_REJECT_BAD_LENGTH |
                          NVMTL_PRESENT_REJECT_ZERO_VA | NVMTL_PRESENT_REJECT_INVALID_VA)) {
            reason = NVMTL_NATIVE_REASON_OUT_OF_RANGE;
        } else if (rej & (NVMTL_PRESENT_REJECT_DOUBLE_PRESENT | NVMTL_PRESENT_REJECT_OUT_OF_ORDER)) {
            reason = NVMTL_NATIVE_REASON_PRESENT_STATE;
            bs = NVMTL_NATIVE_BUS_ERR_STATE;
        }
        return bus_decide_reject(bus, op, bs, reason, (int32_t)rej, out_decision);
    }

    nvmtl_native_bus_status fst = bus_ensure_fence_bo(bus, out_decision, op);
    if (fst != NVMTL_NATIVE_BUS_OK) return fst;

    nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, desc->gpu_va, desc->length,
                                                           op, out_decision);
    if (pst != NVMTL_NATIVE_BUS_OK) return pst;
    pst = bus_cb_pin_resource_decision(bus, cb, bus->fence_res_handle, op, out_decision);
    if (pst != NVMTL_NATIVE_BUS_OK) return pst;

    uint64_t fseq = ++bus->fence_seq_counter;
    if (fseq == 0ull) fseq = ++bus->fence_seq_counter;

    nvmtl_present_tracker tr;
    nvmtl_present_tracker_init(&tr);
    nvmtl_present_status ps = nvmtl_present_acquire(&tr, desc);
    if (ps != NVMTL_PRESENT_OK) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_STATE,
                                 NVMTL_NATIVE_REASON_PRESENT_STATE, (int32_t)ps, out_decision);
    }
    ps = nvmtl_present_begin_render(&tr);
    if (ps != NVMTL_PRESENT_OK) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_STATE,
                                 NVMTL_NATIVE_REASON_PRESENT_STATE, (int32_t)ps, out_decision);
    }

    uint32_t tmp[64];
    nvmtl_gfx11_ib eib;
    nvmtl_gfx11_ib_init(&eib, tmp, sizeof(tmp) / sizeof(tmp[0]));
    nvmtl_present_epilogue_info epi;
    memset(&epi, 0, sizeof(epi));
    ps = nvmtl_present_emit_epilogue(&tr, &eib, bus->fence_va, fseq, depth_active ? 1 : 0, &epi);
    if (ps != NVMTL_PRESENT_OK) {
        if (ps == NVMTL_PRESENT_ERR_OVERFLOW)
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                     NVMTL_NATIVE_REASON_IB_CAPACITY, (int32_t)ps, out_decision);
        if (ps == NVMTL_PRESENT_ERR_VALIDATE)
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_PM4_MALFORMED, (int32_t)ps, out_decision);
        if (ps == NVMTL_PRESENT_ERR_STATE)
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_STATE,
                                     NVMTL_NATIVE_REASON_PRESENT_STATE, (int32_t)ps, out_decision);
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)ps, out_decision);
    }
    uint32_t epdw = (uint32_t)eib.ndw;
    if (epdw == 0u) epdw = epi.ndw;
    if (epdw == 0u || nvmtl_present_validate_epilogue(eib.buf, epdw, depth_active ? 1 : 0, NULL) != NVMTL_PRESENT_OK) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_PM4_MALFORMED, 0, out_decision);
    }
    uint32_t cur = nvmtl_native_core_cmdbuf_ib_dwords(cb->core);
    if (cur > bus->effective_ib_cap || epdw > bus->effective_ib_cap - cur) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_IB_CAPACITY, 0, out_decision);
    }
    ps = nvmtl_present_present(&tr);
    if (ps != NVMTL_PRESENT_OK) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_STATE,
                                 NVMTL_NATIVE_REASON_PRESENT_STATE, (int32_t)ps, out_decision);
    }
    nvmtl_native_core_runtime_status est =
        nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb->core, eib.buf, epdw);
    if (est != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, est, out_decision);

    bus_pending_present *p = &bus->presents[(uint32_t)pslot];
    memset(p, 0, sizeof(*p));
    p->used = 1;
    p->armed = 0;
    p->cb = cb;
    p->queue_kind = cb->queue_kind;
    p->submit_seq = 0ull;
    p->fence_seq = fseq;
    p->tracker = tr;

    bus->counters.bus_present_ops++;
    bus->counters.bus_present_pm4_dwords += (uint64_t)epdw;
    if (out_fence_seq) *out_fence_seq = fseq;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

/* ---- Public: ICB Bridge ----------------------------------------------------------------------------------------- */

static nvmtl_native_bus_status bus_icb_emit_error(nvmtl_native_bus *bus, const char *op,
                                                  nvmtl_icb_status st,
                                                  nvmtl_native_bus_decision *out)
{
    switch (st) {
    case NVMTL_ICB_ERR_RANGE:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE,
                                 (int32_t)st, out);
    case NVMTL_ICB_ERR_ALIGN:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_MISALIGNED,
                                 (int32_t)st, out);
    case NVMTL_ICB_ERR_NOMEM:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_NOMEM,
                                 NVMTL_NATIVE_REASON_CORE_ERROR,
                                 (int32_t)st, out);
    case NVMTL_ICB_ERR_OVERFLOW:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_IB_CAPACITY,
                                 (int32_t)st, out);
    case NVMTL_ICB_ERR_ARG:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG,
                                 (int32_t)st, out);
    case NVMTL_ICB_ERR_CMD_MASK:
    case NVMTL_ICB_ERR_INHERIT:
    case NVMTL_ICB_ERR_MIXED_QUEUE:
    default:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_ICB_ERROR,
                                 (int32_t)st, out);
    }
}

static int bus_icb_binding_valid(const nvmtl_icb_buffer_bind *b, uint64_t align, uint64_t *out_va)
{
    if (!b || !bus_va_nonzero_canonical(b->gpu_va)) return 0;
    if (b->offset > UINT64_MAX - b->gpu_va) return 0;
    uint64_t va = b->gpu_va + b->offset;
    if (!bus_va_nonzero_canonical(va)) return 0;
    if (align > 1ull && (va & (align - 1ull)) != 0ull) return 0;
    if (out_va) *out_va = va;
    return 1;
}

static nvmtl_native_bus_status bus_icb_pin_bindings(nvmtl_native_bus *bus,
                                                    nvmtl_native_bus_cmdbuf *cb,
                                                    uint32_t mask,
                                                    const nvmtl_icb_buffer_bind bufs[NVMTL_ICB_MAX_BUFFER_BINDS],
                                                    uint64_t align, const char *op,
                                                    nvmtl_native_bus_decision *out,
                                                    nvmtl_native_bus_status *st_out)
{
    for (uint32_t i = 0u; i < NVMTL_ICB_MAX_BUFFER_BINDS; i++) {
        if ((mask & (1u << i)) == 0u) continue;
        uint64_t va = 0ull;
        if (!bus_icb_binding_valid(&bufs[i], align, &va)) {
            *st_out = bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                        NVMTL_NATIVE_REASON_ICB_ERROR, 0, out);
            return *st_out;
        }
        nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, va, 1ull, op, out);
        if (pst != NVMTL_NATIVE_BUS_OK) { *st_out = pst; return pst; }
    }
    return NVMTL_NATIVE_BUS_OK;
}

static nvmtl_native_bus_status bus_icb_pin_pipeline(nvmtl_native_bus *bus,
                                                    nvmtl_native_bus_cmdbuf *cb,
                                                    const nvmtl_icb_pipeline_ref *pl,
                                                    int is_compute, const char *op,
                                                    nvmtl_native_bus_decision *out,
                                                    nvmtl_native_bus_status *st_out)
{
    if (is_compute) {
        if (!bus_va_nonzero_canonical(pl->cs_isa_va) || (pl->cs_isa_va & 255ull) != 0ull) {
            *st_out = bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                        NVMTL_NATIVE_REASON_ICB_ERROR, 0, out);
            return *st_out;
        }
        nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, pl->cs_isa_va, 256ull, op, out);
        if (pst != NVMTL_NATIVE_BUS_OK) { *st_out = pst; return pst; }
        return NVMTL_NATIVE_BUS_OK;
    }
    if (!bus_va_nonzero_canonical(pl->vs_isa_va) || (pl->vs_isa_va & 255ull) != 0ull) {
        *st_out = bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                    NVMTL_NATIVE_REASON_ICB_ERROR, 0, out);
        return *st_out;
    }
    nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, pl->vs_isa_va, 256ull, op, out);
    if (pst != NVMTL_NATIVE_BUS_OK) { *st_out = pst; return pst; }
    if (pl->ps_isa_va != 0ull) {
        if (!bus_va_nonzero_canonical(pl->ps_isa_va) || (pl->ps_isa_va & 255ull) != 0ull) {
            *st_out = bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                        NVMTL_NATIVE_REASON_ICB_ERROR, 0, out);
            return *st_out;
        }
        pst = bus_cb_pin_span_decision(bus, cb, pl->ps_isa_va, 256ull, op, out);
        if (pst != NVMTL_NATIVE_BUS_OK) { *st_out = pst; return pst; }
    }
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_icb_execute(nvmtl_native_bus *bus,
                                                     nvmtl_native_bus_cmdbuf *cb,
                                                     const nvmtl_native_icb *icb,
                                                     uint32_t start,
                                                     uint32_t count,
                                                     const nvmtl_icb_inherited_state *inherited_or_null,
                                                     nvmtl_icb_emit_stats *out_stats,
                                                     nvmtl_native_bus_decision *out_decision)
{
    const char *op = "icb.execute";
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!icb) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (count == 0u) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    uint32_t total = nvmtl_icb_get_command_count(icb);
    if (start > total || count > total - start) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, 0, out_decision);
    }

    nvmtl_icb_inherited_state inh;
    memset(&inh, 0, sizeof(inh));
    if (inherited_or_null) {
        inh = *inherited_or_null;
        if (inh.pass_kind != NVMTL_ICB_PASS_RENDER && inh.pass_kind != NVMTL_ICB_PASS_COMPUTE) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_ICB_ERROR, 0, out_decision);
        }
        if ((inh.vertex_buf_mask & ~0xFFu) != 0u || (inh.fragment_buf_mask & ~0xFFu) != 0u ||
            (inh.kernel_buf_mask & ~0xFFu) != 0u) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_ICB_ERROR, 0, out_decision);
        }
    } else {
        int have_render = 0, have_compute = 0;
        for (uint32_t i = 0u; i < count; i++) {
            const nvmtl_icb_cmd_slot *slot = nvmtl_icb_get_slot(icb, start + i);
            if (!slot) continue;
            if (slot->opcode == NVMTL_ICB_SLOT_DRAW || slot->opcode == NVMTL_ICB_SLOT_DRAW_INDEXED)
                have_render = 1;
            else if (slot->opcode == NVMTL_ICB_SLOT_DISPATCH ||
                     slot->opcode == NVMTL_ICB_SLOT_DISPATCH_THREADS ||
                     slot->opcode == NVMTL_ICB_SLOT_DISPATCH_INDIRECT)
                have_compute = 1;
        }
        if (have_render && have_compute) {
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                     NVMTL_NATIVE_REASON_ICB_ERROR, 0, out_decision);
        }
        if (have_compute) inh.pass_kind = NVMTL_ICB_PASS_COMPUTE;
        else if (have_render) inh.pass_kind = NVMTL_ICB_PASS_RENDER;
        else inh.pass_kind = (cb->queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE)
                                 ? NVMTL_ICB_PASS_COMPUTE : NVMTL_ICB_PASS_RENDER;
    }

    int is_compute = (inh.pass_kind == NVMTL_ICB_PASS_COMPUTE);
    nvmtl_native_queue_kind need_q = is_compute ? NVMTL_NATIVE_QUEUE_COMPUTE : NVMTL_NATIVE_QUEUE_GFX;
    if (!bus_cb_queue_check(bus, cb, need_q, op, out_decision, &rj)) return rj;

    size_t cap = bus->effective_ib_cap;
    nvmtl_icb_pm4_buf pm4;
    memset(&pm4, 0, sizeof(pm4));
    pm4.dwords = (uint32_t *)calloc(cap ? cap : 1u, sizeof(uint32_t));
    pm4.capacity_dwords = cap;
    pm4.count_dwords = 0u;
    if (!pm4.dwords) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_NOMEM,
                                 NVMTL_NATIVE_REASON_CORE_ERROR, 0, out_decision);
    }

    nvmtl_icb_emit_stats stats;
    memset(&stats, 0, sizeof(stats));
    nvmtl_icb_status ist = nvmtl_icb_emit_pm4_range(icb, start, count, &inh, &pm4, &stats);
    if (ist != NVMTL_ICB_OK) {
        free(pm4.dwords);
        return bus_icb_emit_error(bus, op, ist, out_decision);
    }

    /* Pin inherited encoder state. */
    if (inh.has_pipeline) {
        nvmtl_native_bus_status pst = bus_icb_pin_pipeline(bus, cb, &inh.pipeline, is_compute, op, out_decision, &rj);
        if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
    }
    if (is_compute) {
        nvmtl_native_bus_status pst = bus_icb_pin_bindings(bus, cb, inh.kernel_buf_mask,
                                                           inh.kernel_buffers, 4ull, op, out_decision, &rj);
        if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
    } else {
        nvmtl_native_bus_status pst = bus_icb_pin_bindings(bus, cb, inh.vertex_buf_mask,
                                                           inh.vertex_buffers, 4ull, op, out_decision, &rj);
        if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
        pst = bus_icb_pin_bindings(bus, cb, inh.fragment_buf_mask, inh.fragment_buffers, 4ull,
                                   op, out_decision, &rj);
        if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
    }

    /* Pin per-slot pipeline, buffer bindings, index buffers and indirect args. */
    for (uint32_t i = 0u; i < count; i++) {
        const nvmtl_icb_cmd_slot *slot = nvmtl_icb_get_slot(icb, start + i);
        if (!slot || slot->opcode == NVMTL_ICB_SLOT_EMPTY) continue;
        int inherit_pl = nvmtl_icb_get_descriptor(icb)->inherit_pipeline_state ? 1 : 0;
        if (!inherit_pl && slot->has_pipeline) {
            nvmtl_icb_pipeline_ref pl = slot->pipeline;
            nvmtl_native_bus_status pst =
                bus_icb_pin_pipeline(bus, cb, &pl, is_compute, op, out_decision, &rj);
            if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
        }
        if (is_compute) {
            nvmtl_native_bus_status pst = bus_icb_pin_bindings(bus, cb, slot->kernel_buf_mask,
                                                               slot->kernel_buffers, 4ull,
                                                               op, out_decision, &rj);
            if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
            if (slot->opcode == NVMTL_ICB_SLOT_DISPATCH_INDIRECT) {
                if (slot->indirect_args_offset > UINT32_MAX ||
                    slot->indirect_args_va == 0ull ||
                    (uint64_t)slot->indirect_args_offset > UINT64_MAX - slot->indirect_args_va) {
                    free(pm4.dwords);
                    return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                             NVMTL_NATIVE_REASON_ICB_ERROR, 0, out_decision);
                }
                uint64_t va = slot->indirect_args_va + (uint64_t)slot->indirect_args_offset;
                nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, va, 12ull, op, out_decision);
                if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
            }
        } else {
            nvmtl_native_bus_status pst = bus_icb_pin_bindings(bus, cb, slot->vertex_buf_mask,
                                                               slot->vertex_buffers, 4ull,
                                                               op, out_decision, &rj);
            if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
            pst = bus_icb_pin_bindings(bus, cb, slot->fragment_buf_mask, slot->fragment_buffers, 4ull,
                                       op, out_decision, &rj);
            if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
            if (slot->opcode == NVMTL_ICB_SLOT_DRAW_INDEXED) {
                uint64_t esize = (slot->index_type == NVMTL_ICB_INDEX_UINT32) ? 4ull : 2ull;
                if (slot->index_buffer_va == 0ull ||
                    slot->index_buffer_offset > UINT64_MAX - slot->index_buffer_va) {
                    free(pm4.dwords);
                    return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                             NVMTL_NATIVE_REASON_ICB_ERROR, 0, out_decision);
                }
                uint64_t va = slot->index_buffer_va + slot->index_buffer_offset;
                uint64_t sz = (uint64_t)slot->index_max_count * esize;
                if (sz == 0ull) sz = esize;
                nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, va, sz, op, out_decision);
                if (pst != NVMTL_NATIVE_BUS_OK) { free(pm4.dwords); return pst; }
            }
        }
    }

    if (pm4.count_dwords > 0u) {
        if (pm4.count_dwords > UINT32_MAX) {
            free(pm4.dwords);
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                     NVMTL_NATIVE_REASON_IB_CAPACITY, 0, out_decision);
        }
        uint32_t cur = nvmtl_native_core_cmdbuf_ib_dwords(cb->core);
        if (cur > bus->effective_ib_cap ||
            (uint64_t)pm4.count_dwords > (uint64_t)(bus->effective_ib_cap - cur)) {
            free(pm4.dwords);
            return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                     NVMTL_NATIVE_REASON_IB_CAPACITY, 0, out_decision);
        }
        nvmtl_native_core_runtime_status est =
            nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb->core, pm4.dwords, (uint32_t)pm4.count_dwords);
        if (est != NVMTL_CORE_RT_OK) {
            free(pm4.dwords);
            return bus_decide_core_error(bus, op, est, out_decision);
        }
    }

    bus->counters.bus_icb_execs++;
    bus->counters.bus_icb_pm4_dwords += (uint64_t)pm4.count_dwords;
    if (out_stats) *out_stats = stats;
    free(pm4.dwords);
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

/* ---- Public: Query Bridge --------------------------------------------------------------------------------------- */

static nvmtl_native_bus_status bus_query_emit_error(nvmtl_native_bus *bus, const char *op,
                                                    nvmtl_query_status st,
                                                    nvmtl_native_bus_decision *out)
{
    switch (st) {
    case NVMTL_QUERY_ERR_RANGE:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_OUT_OF_RANGE, (int32_t)st, out);
    case NVMTL_QUERY_ERR_ALIGN:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_MISALIGNED, (int32_t)st, out);
    case NVMTL_QUERY_ERR_OVERFLOW:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_IB_CAPACITY, (int32_t)st, out);
    case NVMTL_QUERY_ERR_DOMAIN:
    case NVMTL_QUERY_ERR_STATE:
    case NVMTL_QUERY_ERR_NOT_READY:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_QUERY_ERROR, (int32_t)st, out);
    case NVMTL_QUERY_ERR_ARG:
    default:
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, (int32_t)st, out);
    }
}

static nvmtl_native_bus_status bus_query_emit_pm4(nvmtl_native_bus *bus,
                                                  nvmtl_native_bus_cmdbuf *cb,
                                                  const char *op,
                                                  const uint32_t *pm4, uint32_t ndw,
                                                  uint64_t pin_va, uint64_t pin_size,
                                                  nvmtl_native_bus_decision *out_decision)
{
    uint32_t cur = nvmtl_native_core_cmdbuf_ib_dwords(cb->core);
    if (cur > bus->effective_ib_cap || ndw > bus->effective_ib_cap - cur) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_CAPACITY,
                                 NVMTL_NATIVE_REASON_IB_CAPACITY, 0, out_decision);
    }
    nvmtl_native_bus_status pst = bus_cb_pin_span_decision(bus, cb, pin_va, pin_size, op, out_decision);
    if (pst != NVMTL_NATIVE_BUS_OK) return pst;
    nvmtl_native_core_runtime_status est =
        nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb->core, pm4, ndw);
    if (est != NVMTL_CORE_RT_OK) return bus_decide_core_error(bus, op, est, out_decision);
    bus->counters.bus_query_samples++;
    bus->counters.bus_query_pm4_dwords += (uint64_t)ndw;
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_occlusion_begin(nvmtl_native_bus *bus,
                                                         nvmtl_native_bus_cmdbuf *cb,
                                                         const nvmtl_occlusion_heap *heap,
                                                         uint32_t slot_index,
                                                         nvmtl_native_bus_decision *out_decision)
{
    const char *op = "query.occlusion_begin";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!heap) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[8];
    nvmtl_query_pm4_buf pm4 = { tmp, sizeof(tmp) / sizeof(tmp[0]), 0u };
    nvmtl_query_status qst = nvmtl_occlusion_emit_begin_pm4(heap, slot_index, &pm4);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    uint64_t bva = 0ull, eva = 0ull;
    qst = nvmtl_occlusion_slot_vas(heap, slot_index, &bva, &eva);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    (void)eva;
    return bus_query_emit_pm4(bus, cb, op, pm4.dwords, (uint32_t)pm4.count_dwords,
                              bva, heap->slot_stride_bytes, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_occlusion_end(nvmtl_native_bus *bus,
                                                       nvmtl_native_bus_cmdbuf *cb,
                                                       const nvmtl_occlusion_heap *heap,
                                                       uint32_t slot_index,
                                                       nvmtl_native_bus_decision *out_decision)
{
    const char *op = "query.occlusion_end";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!heap) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[8];
    nvmtl_query_pm4_buf pm4 = { tmp, sizeof(tmp) / sizeof(tmp[0]), 0u };
    nvmtl_query_status qst = nvmtl_occlusion_emit_end_pm4(heap, slot_index, &pm4);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    uint64_t bva = 0ull, eva = 0ull;
    qst = nvmtl_occlusion_slot_vas(heap, slot_index, &bva, &eva);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    (void)eva;
    return bus_query_emit_pm4(bus, cb, op, pm4.dwords, (uint32_t)pm4.count_dwords,
                              bva, heap->slot_stride_bytes, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_counter_timestamp(nvmtl_native_bus *bus,
                                                           nvmtl_native_bus_cmdbuf *cb,
                                                           const nvmtl_counter_sample_buffer *csb,
                                                           uint32_t slot_index,
                                                           nvmtl_native_bus_decision *out_decision)
{
    const char *op = "query.timestamp";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!csb) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;

    nvmtl_query_queue_kind qk = (cb->queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE)
                                    ? NVMTL_QUERY_QUEUE_COMPUTE : NVMTL_QUERY_QUEUE_GFX;
    uint32_t tmp[8];
    nvmtl_query_pm4_buf pm4 = { tmp, sizeof(tmp) / sizeof(tmp[0]), 0u };
    nvmtl_query_status qst = nvmtl_counter_emit_timestamp_pm4(csb, qk, slot_index, &pm4);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    uint64_t va = 0ull;
    qst = nvmtl_counter_timestamp_va(csb, slot_index, &va);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    return bus_query_emit_pm4(bus, cb, op, pm4.dwords, (uint32_t)pm4.count_dwords,
                              va, 8ull, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_counter_pipelinestat(nvmtl_native_bus *bus,
                                                              nvmtl_native_bus_cmdbuf *cb,
                                                              const nvmtl_counter_sample_buffer *csb,
                                                              uint32_t slot_index,
                                                              int is_end,
                                                              nvmtl_native_bus_decision *out_decision)
{
    const char *op = "query.pipelinestat";
    nvmtl_native_bus_status rj = NVMTL_NATIVE_BUS_ERR_INVALID;
    if (!csb) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (!bus_cb_open_check(bus, cb, op, out_decision, &rj)) return rj;
    if (!bus_cb_queue_check(bus, cb, NVMTL_NATIVE_QUEUE_GFX, op, out_decision, &rj)) return rj;

    uint32_t tmp[8];
    nvmtl_query_pm4_buf pm4 = { tmp, sizeof(tmp) / sizeof(tmp[0]), 0u };
    nvmtl_query_status qst = nvmtl_counter_emit_pipelinestat_pm4(
        csb, NVMTL_QUERY_QUEUE_GFX, slot_index, is_end ? 1 : 0, &pm4);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    uint64_t bva = 0ull, eva = 0ull;
    qst = nvmtl_counter_pipelinestat_vas(csb, slot_index, &bva, &eva);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    uint64_t target_va = is_end ? eva : bva;
    return bus_query_emit_pm4(bus, cb, op, pm4.dwords, (uint32_t)pm4.count_dwords,
                              target_va, NVMTL_QUERY_PIPELINESTAT_SNAP_BYTES, out_decision);
}

nvmtl_native_bus_status nvmtl_native_bus_query_resolve_occlusion(nvmtl_native_bus *bus,
                                                                 const nvmtl_occlusion_heap *heap,
                                                                 const void *raw_slot_bytes,
                                                                 size_t raw_slot_len,
                                                                 nvmtl_visibility_mode mode,
                                                                 uint64_t *result_out,
                                                                 nvmtl_native_bus_decision *out_decision)
{
    const char *op = "query.resolve_occlusion";
    if (result_out) *result_out = 0ull;
    if (!bus || !heap || !raw_slot_bytes || !result_out) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    nvmtl_query_status qst = nvmtl_occlusion_resolve_slot(heap, raw_slot_bytes, raw_slot_len,
                                                          mode, result_out);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

nvmtl_native_bus_status nvmtl_native_bus_query_resolve_timestamps(nvmtl_native_bus *bus,
                                                                 const nvmtl_counter_sample_buffer *csb,
                                                                 const uint64_t *raw_ticks,
                                                                 uint32_t count,
                                                                 const nvmtl_clock_calibration *calib,
                                                                 uint64_t *resolved_ns_out,
                                                                 nvmtl_native_bus_decision *out_decision)
{
    const char *op = "query.resolve_timestamps";
    if (!bus || !csb || !raw_ticks || !resolved_ns_out || count == 0u) {
        return bus_decide_reject(bus, op, NVMTL_NATIVE_BUS_ERR_INVALID,
                                 NVMTL_NATIVE_REASON_INVALID_ARG, 0, out_decision);
    }
    if (bus_reject_quarantined(bus, op, out_decision))
        return NVMTL_NATIVE_BUS_ERR_QUARANTINED;
    nvmtl_query_status qst = nvmtl_query_resolve_timestamps(csb, raw_ticks, count, calib, resolved_ns_out);
    if (qst != NVMTL_QUERY_OK) return bus_query_emit_error(bus, op, qst, out_decision);
    bus_decide_ok(bus, op, out_decision);
    return NVMTL_NATIVE_BUS_OK;
}

/* ---- Objective-C Bridge (see nvmtl_native_metal_bus_objc.h) ---------------------------------------------------- */

/* Keep the ObjC-safe numeric mirrors in lockstep with the bus enums. */
_Static_assert((int)NVMTL_NATIVE_BUS_OK == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_OK, "status mirror OK");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_DISABLED == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED, "status mirror DISABLED");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_INVALID == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID, "status mirror INVALID");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_NOMEM == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_NOMEM, "status mirror NOMEM");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_CORE == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_CORE, "status mirror CORE");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_RESIDENCY == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_RESIDENCY, "status mirror RESIDENCY");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_UNSUPPORTED == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_UNSUPPORTED, "status mirror UNSUPPORTED");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_CAPACITY == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_CAPACITY, "status mirror CAPACITY");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_PENDING == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_PENDING, "status mirror PENDING");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_QUARANTINED == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_QUARANTINED, "status mirror QUARANTINED");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_TIMEOUT == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_TIMEOUT, "status mirror TIMEOUT");
_Static_assert((int)NVMTL_NATIVE_BUS_ERR_STATE == (int)NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_STATE, "status mirror STATE");

_Static_assert((int)NVMTL_NATIVE_ROUTE_NATIVE_OK == (int)NVMTL_NATIVE_BUS_OBJC_VERDICT_NATIVE_OK, "verdict mirror NATIVE_OK");
_Static_assert((int)NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED == (int)NVMTL_NATIVE_BUS_OBJC_VERDICT_FALLBACK_UNSUPPORTED, "verdict mirror FALLBACK_UNSUPPORTED");
_Static_assert((int)NVMTL_NATIVE_ROUTE_REJECT_INVALID == (int)NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_INVALID, "verdict mirror REJECT_INVALID");
_Static_assert((int)NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED == (int)NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_QUARANTINED, "verdict mirror REJECT_QUARANTINED");

_Static_assert((int)NVMTL_NATIVE_REASON_NONE == (int)NVMTL_NATIVE_BUS_OBJC_REASON_NONE, "reason mirror NONE");
_Static_assert((int)NVMTL_NATIVE_REASON_DISABLED == (int)NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED, "reason mirror DISABLED");
_Static_assert((int)NVMTL_NATIVE_REASON_UNSUPPORTED_OP == (int)NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, "reason mirror UNSUPPORTED_OP");
_Static_assert((int)NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT == (int)NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_FORMAT, "reason mirror UNSUPPORTED_FORMAT");
_Static_assert((int)NVMTL_NATIVE_REASON_UNSUPPORTED_TILING == (int)NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_TILING, "reason mirror UNSUPPORTED_TILING");
_Static_assert((int)NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED == (int)NVMTL_NATIVE_BUS_OBJC_REASON_STRICT_FAIL_CLOSED, "reason mirror STRICT_FAIL_CLOSED");
_Static_assert((int)NVMTL_NATIVE_REASON_INVALID_ARG == (int)NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, "reason mirror INVALID_ARG");
_Static_assert((int)NVMTL_NATIVE_REASON_OUT_OF_RANGE == (int)NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE, "reason mirror OUT_OF_RANGE");
_Static_assert((int)NVMTL_NATIVE_REASON_MISALIGNED == (int)NVMTL_NATIVE_BUS_OBJC_REASON_MISALIGNED, "reason mirror MISALIGNED");
_Static_assert((int)NVMTL_NATIVE_REASON_OVERLAP == (int)NVMTL_NATIVE_BUS_OBJC_REASON_OVERLAP, "reason mirror OVERLAP");
_Static_assert((int)NVMTL_NATIVE_REASON_RESIDENCY_MISSING == (int)NVMTL_NATIVE_BUS_OBJC_REASON_RESIDENCY_MISSING, "reason mirror RESIDENCY_MISSING");
_Static_assert((int)NVMTL_NATIVE_REASON_UNINITIALIZED == (int)NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED, "reason mirror UNINITIALIZED");
_Static_assert((int)NVMTL_NATIVE_REASON_IB_CAPACITY == (int)NVMTL_NATIVE_BUS_OBJC_REASON_IB_CAPACITY, "reason mirror IB_CAPACITY");
_Static_assert((int)NVMTL_NATIVE_REASON_PM4_MALFORMED == (int)NVMTL_NATIVE_BUS_OBJC_REASON_PM4_MALFORMED, "reason mirror PM4_MALFORMED");
_Static_assert((int)NVMTL_NATIVE_REASON_QUARANTINED == (int)NVMTL_NATIVE_BUS_OBJC_REASON_QUARANTINED, "reason mirror QUARANTINED");
_Static_assert((int)NVMTL_NATIVE_REASON_CORE_ERROR == (int)NVMTL_NATIVE_BUS_OBJC_REASON_CORE_ERROR, "reason mirror CORE_ERROR");
_Static_assert((int)NVMTL_NATIVE_REASON_MP_REJECTED == (int)NVMTL_NATIVE_BUS_OBJC_REASON_MP_REJECTED, "reason mirror MP_REJECTED");
_Static_assert((int)NVMTL_NATIVE_REASON_PRESENT_STATE == (int)NVMTL_NATIVE_BUS_OBJC_REASON_PRESENT_STATE, "reason mirror PRESENT_STATE");
_Static_assert((int)NVMTL_NATIVE_REASON_QUERY_ERROR == (int)NVMTL_NATIVE_BUS_OBJC_REASON_QUERY_ERROR, "reason mirror QUERY_ERROR");
_Static_assert((int)NVMTL_NATIVE_REASON_ICB_ERROR == (int)NVMTL_NATIVE_BUS_OBJC_REASON_ICB_ERROR, "reason mirror ICB_ERROR");
_Static_assert((int)NVMTL_NATIVE_REASON_ARGBUF_ERROR == (int)NVMTL_NATIVE_BUS_OBJC_REASON_ARGBUF_ERROR, "reason mirror ARGBUF_ERROR");
_Static_assert((int)NVMTL_NATIVE_REASON_FUNCCONST_ERROR == (int)NVMTL_NATIVE_BUS_OBJC_REASON_FUNCCONST_ERROR, "reason mirror FUNCCONST_ERROR");
_Static_assert((int)NVMTL_NATIVE_REASON_CAPACITY == (int)NVMTL_NATIVE_BUS_OBJC_REASON_CAPACITY, "reason mirror CAPACITY");
_Static_assert((int)NVMTL_NATIVE_REASON_STATE == (int)NVMTL_NATIVE_BUS_OBJC_REASON_STATE, "reason mirror STATE");
_Static_assert((int)NVMTL_NATIVE_REASON_TIMEOUT == (int)NVMTL_NATIVE_BUS_OBJC_REASON_TIMEOUT, "reason mirror TIMEOUT");

_Static_assert(NVMTL_NATIVE_BUS_CACHE_DIR_MAX == NVMTL_NATIVE_BUS_OBJC_CACHE_DIR_MAX, "cache dir mirror");

typedef struct {
    int      parsed;
    int      enabled;
    int      device_refs;
    int      transport_supplied;
    int      bus_created;
    int      strict_fail_closed;
    int      shadow_diff;
    int      cache_dir_enabled;
    char     cache_dir[NVMTL_NATIVE_BUS_CACHE_DIR_MAX];
    nvmtl_native_transport_ops transport;
    nvmtl_native_bus *bus;
    uint64_t routing_calls;
    uint64_t routing_native_ok;
    uint64_t routing_fallbacks;
    uint64_t routing_rejects;
} nvmtl_native_bus_objc_state;

static nvmtl_native_bus_objc_state g_nvmtl_objc_bus_state;
static pthread_mutex_t g_nvmtl_objc_bus_lock = PTHREAD_MUTEX_INITIALIZER;
/* Default-OFF lock-free fast path read by ObjC hooks on every entry call. */
static atomic_int g_nvmtl_objc_bus_enabled = 0;
/* Production transport teardown hook, installed by nvmtl_native_metal_bus_objc.c. Kept as a
 * function pointer so this translation unit never links against the PhxBringup transport. */
static void (*g_nvmtl_objc_bus_teardown_hook)(void);
/* Production diag augmentation hook (transport source, takeover, session counters). */
static void (*g_nvmtl_objc_bus_diag_hook)(nvmtl_native_bus_objc_diag *out_diag);
/* Wave 10 / W10-NM2: called before a bus is destroyed so the ObjC bridge can stop its EOP-retirement poller
 * (which may be polling this bus) and drain pending takeover completions with an error status. */
static void (*g_nvmtl_objc_bus_predestroy_hook)(void);

/* Weak defaults keep this translation unit linkable without the production ObjC bridge. The strong definitions
 * live in nvmtl_native_metal_bus_objc.c. */
__attribute__((weak)) void nvmtl_native_bus_objc_install_hooks(void) {}
__attribute__((weak)) void nvmtl_native_bus_objc_fill_extra_telemetry(nvmtl_native_bus_objc_telemetry *out) { (void)out; }
__attribute__((weak)) void nvmtl_native_bus_objc_maybe_log_summary(const char *tag) { (void)tag; }
__attribute__((weak)) void nvmtl_native_bus_objc_reset_summary_latch(void) {}

void nvmtl_native_bus_objc_set_teardown_hook(void (*fn)(void))
{
    g_nvmtl_objc_bus_teardown_hook = fn;
}

void nvmtl_native_bus_objc_set_diag_hook(void (*fn)(nvmtl_native_bus_objc_diag *))
{
    g_nvmtl_objc_bus_diag_hook = fn;
}

void nvmtl_native_bus_objc_set_predestroy_hook(void (*fn)(void))
{
    g_nvmtl_objc_bus_predestroy_hook = fn;
}

nvmtl_native_bus *nvmtl_native_bus_objc_bus_borrow(void)
{
    if (!nvmtl_native_bus_objc_is_enabled()) return NULL;
    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    nvmtl_native_bus *bus = g_nvmtl_objc_bus_state.bus;
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    return bus;
}

static int objc_transport_complete(const nvmtl_native_transport_ops *ops)
{
    return ops != NULL &&
           ops->bo_alloc && ops->bo_free && ops->bo_import_iosurface &&
           ops->submit_ib && ops->query_fence && ops->wait_fence &&
           ops->query_device_caps && ops->reset_or_quarantine;
}

/* Caller holds g_nvmtl_objc_bus_lock. Stack struct + getenv only: zero heap allocation. */
static void objc_parse_env_locked(void)
{
    if (g_nvmtl_objc_bus_state.parsed) return;
    nvmtl_native_bus_env env;
    nvmtl_native_bus_parse_env(&env);
    g_nvmtl_objc_bus_state.parsed = 1;
    g_nvmtl_objc_bus_state.enabled = env.enabled ? 1 : 0;
    g_nvmtl_objc_bus_state.strict_fail_closed = env.strict_fail_closed ? 1 : 0;
    g_nvmtl_objc_bus_state.shadow_diff = env.shadow_diff ? 1 : 0;
    if (env.cache_dir[0] != '\0') {
        bus_str_copy(g_nvmtl_objc_bus_state.cache_dir,
                     sizeof(g_nvmtl_objc_bus_state.cache_dir), env.cache_dir);
        g_nvmtl_objc_bus_state.cache_dir_enabled = 1;
    }
    atomic_store_explicit(&g_nvmtl_objc_bus_enabled, env.enabled ? 1 : 0, memory_order_release);
}

static const char *objc_entry_name_internal(int entry)
{
    switch (entry) {
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_BLIT:      return "objc.blit";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_EVENT:     return "objc.event";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_FENCE:     return "objc.fence";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_HEAP:      return "objc.heap";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_PRESENT:   return "objc.present";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_ICB:       return "objc.icb";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_QUERY:     return "objc.query";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_ARGBUF:    return "objc.argbuf";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_FUNCCONST: return "objc.funcconst";
    case NVMTL_NATIVE_BUS_OBJC_ENTRY_COUNT:
    default:                                    return "objc.unknown";
    }
}

const char *nvmtl_native_bus_objc_entry_name(int entry)
{
    return objc_entry_name_internal(entry);
}

void nvmtl_native_bus_objc_device_init(void)
{
    int first_ref = 0;
    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    objc_parse_env_locked();
    if (g_nvmtl_objc_bus_state.device_refs == 0) first_ref = 1;
    if (g_nvmtl_objc_bus_state.device_refs < INT32_MAX)
        g_nvmtl_objc_bus_state.device_refs++;
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    if (first_ref) nvmtl_native_bus_objc_reset_summary_latch();
}

void nvmtl_native_bus_objc_device_dealloc(void)
{
    int should_log = 0;
    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    if (g_nvmtl_objc_bus_state.device_refs == 1 && g_nvmtl_objc_bus_state.enabled &&
        g_nvmtl_objc_bus_state.bus != NULL) {
        should_log = 1;
    }
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    if (should_log) nvmtl_native_bus_objc_maybe_log_summary("dealloc");

    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    if (g_nvmtl_objc_bus_state.device_refs > 0)
        g_nvmtl_objc_bus_state.device_refs--;
    if (g_nvmtl_objc_bus_state.device_refs == 0) {
        if (g_nvmtl_objc_bus_state.bus) {
            /* Stop any EOP-retirement poller before the bus it polls is destroyed. */
            if (g_nvmtl_objc_bus_predestroy_hook) g_nvmtl_objc_bus_predestroy_hook();
            nvmtl_native_bus_destroy(g_nvmtl_objc_bus_state.bus);
            g_nvmtl_objc_bus_state.bus = NULL;
        }
        memset(&g_nvmtl_objc_bus_state, 0, sizeof(g_nvmtl_objc_bus_state));
        atomic_store_explicit(&g_nvmtl_objc_bus_enabled, 0, memory_order_release);
        /* The bus (and every command buffer it owned) is gone; release the borrowed PhxBringup
         * transport and the session metadata only now, so the transport outlived every bus BO free. */
        if (g_nvmtl_objc_bus_teardown_hook) g_nvmtl_objc_bus_teardown_hook();
    }
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
}

size_t nvmtl_native_bus_objc_transport_ops_size(void)
{
    return sizeof(nvmtl_native_transport_ops);
}

nvmtl_native_bus_objc_status nvmtl_native_bus_objc_configure_transport_raw(
    const void *transport_ops, size_t transport_ops_size)
{
    /* Install the production bridge hooks whenever the bridge is used, including unit tests that call
     * nvmtl_native_bus_objc_device_init() + configure_transport_raw() directly. The weak no-op default
     * keeps this TU linkable without the ObjC bridge. */
    nvmtl_native_bus_objc_install_hooks();
    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    if (!g_nvmtl_objc_bus_state.parsed) objc_parse_env_locked();
    if (!g_nvmtl_objc_bus_state.enabled) {
        pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
        return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED;
    }
    if (!transport_ops || transport_ops_size != sizeof(nvmtl_native_transport_ops)) {
        pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
        return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID;
    }
    nvmtl_native_transport_ops transport;
    memcpy(&transport, transport_ops, sizeof(transport));
    if (!objc_transport_complete(&transport)) {
        pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
        return NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID;
    }

    nvmtl_native_bus_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.transport = transport;
    cfg.enabled = 1;
    cfg.isa_cache_auto_prewarm = -1;
    cfg.strict_fail_closed = g_nvmtl_objc_bus_state.strict_fail_closed;
    cfg.shadow_diff = g_nvmtl_objc_bus_state.shadow_diff;
    if (g_nvmtl_objc_bus_state.cache_dir_enabled) {
        bus_str_copy(cfg.cache_dir, sizeof(cfg.cache_dir), g_nvmtl_objc_bus_state.cache_dir);
    }

    /* Build the replacement bus before tearing down the previous one: a create failure leaves the
     * previous bus and its transport fully intact (and no live bus ever references a freed transport). */
    nvmtl_native_bus *bus = NULL;
    nvmtl_native_bus_status st = nvmtl_native_bus_create(&cfg, &bus);
    if (st != NVMTL_NATIVE_BUS_OK || !bus) {
        if (bus) nvmtl_native_bus_destroy(bus);
        pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
        return (nvmtl_native_bus_objc_status)st;
    }
    nvmtl_native_bus *old_bus = g_nvmtl_objc_bus_state.bus;
    g_nvmtl_objc_bus_state.transport = transport;
    g_nvmtl_objc_bus_state.transport_supplied = 1;
    g_nvmtl_objc_bus_state.bus = bus;
    g_nvmtl_objc_bus_state.bus_created = 1;
    if (old_bus) {
        /* The old bus may still be polled by the ObjC EOP-retirement thread; stop it before the bus dies. */
        if (g_nvmtl_objc_bus_predestroy_hook) g_nvmtl_objc_bus_predestroy_hook();
        nvmtl_native_bus_destroy(old_bus);
    }
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    return NVMTL_NATIVE_BUS_OBJC_STATUS_OK;
}

int nvmtl_native_bus_objc_is_enabled(void)
{
    return atomic_load_explicit(&g_nvmtl_objc_bus_enabled, memory_order_acquire) ? 1 : 0;
}

int nvmtl_native_bus_objc_bus_is_active(void)
{
    if (!nvmtl_native_bus_objc_is_enabled()) return 0;
    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    const int active = (g_nvmtl_objc_bus_state.bus &&
                        nvmtl_native_bus_device_is_enabled(g_nvmtl_objc_bus_state.bus)) ? 1 : 0;
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    return active;
}

int nvmtl_native_bus_objc_is_quarantined(void)
{
    if (!nvmtl_native_bus_objc_is_enabled()) return 0;
    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    const int q = (g_nvmtl_objc_bus_state.bus &&
                   nvmtl_native_bus_is_quarantined(g_nvmtl_objc_bus_state.bus)) ? 1 : 0;
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    return q;
}

void nvmtl_native_bus_objc_get_diag(nvmtl_native_bus_objc_diag *out_diag)
{
    if (!out_diag) return;
    memset(out_diag, 0, sizeof(*out_diag));
    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    out_diag->parsed = g_nvmtl_objc_bus_state.parsed;
    out_diag->enabled = g_nvmtl_objc_bus_state.enabled;
    out_diag->transport_configured = g_nvmtl_objc_bus_state.transport_supplied;
    out_diag->bus_created = (g_nvmtl_objc_bus_state.bus && g_nvmtl_objc_bus_state.bus_created) ? 1 : 0;
    out_diag->strict_fail_closed = g_nvmtl_objc_bus_state.strict_fail_closed;
    out_diag->shadow_diff = g_nvmtl_objc_bus_state.shadow_diff;
    out_diag->quarantined = (g_nvmtl_objc_bus_state.bus &&
                             nvmtl_native_bus_is_quarantined(g_nvmtl_objc_bus_state.bus)) ? 1 : 0;
    out_diag->transport_source = (int)NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE;
    out_diag->takeover_enabled = 0;
    out_diag->routing_calls = g_nvmtl_objc_bus_state.routing_calls;
    out_diag->routing_native_ok = g_nvmtl_objc_bus_state.routing_native_ok;
    out_diag->routing_fallbacks = g_nvmtl_objc_bus_state.routing_fallbacks;
    out_diag->routing_rejects = g_nvmtl_objc_bus_state.routing_rejects;
    if (g_nvmtl_objc_bus_state.bus) {
        nvmtl_native_bus_stats st;
        memset(&st, 0, sizeof(st));
        nvmtl_native_bus_get_stats(g_nvmtl_objc_bus_state.bus, &st);
        out_diag->submits_fail_transport = st.core.cmdsched.submits_fail_transport;
    }
    memcpy(out_diag->cache_dir, g_nvmtl_objc_bus_state.cache_dir, sizeof(out_diag->cache_dir));
    out_diag->cache_dir[sizeof(out_diag->cache_dir) - 1] = '\0';
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    if (g_nvmtl_objc_bus_diag_hook) g_nvmtl_objc_bus_diag_hook(out_diag);
}

void nvmtl_native_bus_objc_get_telemetry(nvmtl_native_bus_objc_telemetry *out_telemetry)
{
    if (!out_telemetry) return;
    memset(out_telemetry, 0, sizeof(*out_telemetry));
    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    if (g_nvmtl_objc_bus_state.bus) {
        nvmtl_native_bus_counters c;
        nvmtl_native_bus_get_counters(g_nvmtl_objc_bus_state.bus, &c);
        out_telemetry->bus_cmdbufs_created = c.bus_cmdbufs_created;
        out_telemetry->bus_cmdbufs_committed = c.bus_cmdbufs_committed;
        out_telemetry->bus_blit_ops = c.bus_blit_ops;
        out_telemetry->bus_compute_ops = c.bus_compute_ops;
        out_telemetry->bus_render_ops = c.bus_render_ops;
        out_telemetry->bus_present_ops = c.bus_present_ops;
        out_telemetry->bus_icb_execs = c.bus_icb_execs;
        out_telemetry->bus_query_samples = c.bus_query_samples;
        out_telemetry->bus_argbuf_residency_checks = c.bus_argbuf_residency_checks;
        out_telemetry->bus_funcconst_specializations = c.bus_funcconst_specializations;
        out_telemetry->bus_fallbacks = c.bus_fallbacks;
        out_telemetry->bus_quarantine_rejects = c.bus_quarantine_rejects;
        out_telemetry->bus_invalid_rejects = c.bus_invalid_rejects;
        out_telemetry->bus_present_retired = c.bus_present_retired;
        out_telemetry->bus_mp_submits = c.bus_mp_submits;
        out_telemetry->bus_render_ext_ops = c.bus_render_ext_ops;
        out_telemetry->bus_events_signaled = c.bus_events_signaled;
        out_telemetry->bus_events_waited = c.bus_events_waited;
        out_telemetry->bus_fences_updated = c.bus_fences_updated;
        out_telemetry->bus_fences_waited = c.bus_fences_waited;
        out_telemetry->bus_resources_registered = c.bus_resources_registered;
        out_telemetry->bus_resources_unregistered = c.bus_resources_unregistered;
        out_telemetry->bus_pipelines_released = c.bus_pipelines_released;
        nvmtl_native_bus_stats st;
        memset(&st, 0, sizeof(st));
        nvmtl_native_bus_get_stats(g_nvmtl_objc_bus_state.bus, &st);
        out_telemetry->submits_fail_transport = st.core.cmdsched.submits_fail_transport;
    }
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    /* Wave 10 / W10-NM2 takeover + per-op blit counters live beside the sessions in the ObjC bridge. */
    nvmtl_native_bus_objc_fill_extra_telemetry(out_telemetry);
}

static nvmtl_native_route_reason objc_reason_from_int(int reason_hint)
{
    if (reason_hint >= (int)NVMTL_NATIVE_REASON_NONE &&
        reason_hint <= (int)NVMTL_NATIVE_REASON_TIMEOUT) {
        return (nvmtl_native_route_reason)reason_hint;
    }
    return NVMTL_NATIVE_REASON_NONE;
}

static void objc_set_decision(nvmtl_native_bus_objc_decision *out_decision,
                              nvmtl_native_route_verdict verdict,
                              nvmtl_native_route_reason reason,
                              int32_t detail,
                              const char *operation)
{
    if (!out_decision) return;
    out_decision->verdict = (int)verdict;
    out_decision->reason = (int)reason;
    out_decision->detail = detail;
    out_decision->operation = operation;
}

nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_route(nvmtl_native_bus_objc_entry entry,
                                                        const char *operation,
                                                        int supported, int valid,
                                                        int reason_hint, int32_t detail,
                                                        nvmtl_native_bus_objc_decision *out_decision)
{
    const char *op = operation ? operation : objc_entry_name_internal((int)entry);
    if (!nvmtl_native_bus_objc_is_enabled()) {
        objc_set_decision(out_decision, NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED,
                          NVMTL_NATIVE_REASON_DISABLED, 0, op);
        return NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH;
    }

    pthread_mutex_lock(&g_nvmtl_objc_bus_lock);
    if (!g_nvmtl_objc_bus_state.enabled) {
        objc_set_decision(out_decision, NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED,
                          NVMTL_NATIVE_REASON_DISABLED, 0, op);
        pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
        return NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH;
    }
    g_nvmtl_objc_bus_state.routing_calls++;
    if ((int)entry < 0 || (int)entry >= (int)NVMTL_NATIVE_BUS_OBJC_ENTRY_COUNT) {
        g_nvmtl_objc_bus_state.routing_rejects++;
        objc_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                          NVMTL_NATIVE_REASON_INVALID_ARG, detail, op);
        pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
        return NVMTL_NATIVE_BUS_OBJC_GATE_REJECT;
    }
    if (!g_nvmtl_objc_bus_state.bus) {
        /* Opt-in enabled but no transport configured yet: fail closed under strict, else clean fallback. */
        const int strict = g_nvmtl_objc_bus_state.strict_fail_closed;
        if (strict) {
            g_nvmtl_objc_bus_state.routing_rejects++;
            objc_set_decision(out_decision, NVMTL_NATIVE_ROUTE_REJECT_INVALID,
                              NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED,
                              (int32_t)NVMTL_NATIVE_BUS_ERR_INVALID, op);
        } else {
            g_nvmtl_objc_bus_state.routing_fallbacks++;
            objc_set_decision(out_decision, NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED,
                              NVMTL_NATIVE_REASON_UNINITIALIZED,
                              (int32_t)NVMTL_NATIVE_BUS_ERR_INVALID, op);
        }
        pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
        return strict ? NVMTL_NATIVE_BUS_OBJC_GATE_REJECT : NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH;
    }

    nvmtl_native_bus_decision dec;
    memset(&dec, 0, sizeof(dec));
    const nvmtl_native_route_verdict verdict = nvmtl_native_bus_route_decision(
        g_nvmtl_objc_bus_state.bus, op, supported, valid,
        objc_reason_from_int(reason_hint), detail, &dec);
    objc_set_decision(out_decision, dec.verdict, dec.reason, dec.detail, dec.operation ? dec.operation : op);

    nvmtl_native_bus_objc_gate gate;
    switch (verdict) {
    case NVMTL_NATIVE_ROUTE_NATIVE_OK:
        g_nvmtl_objc_bus_state.routing_native_ok++;
        gate = NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK;
        break;
    case NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED:
        g_nvmtl_objc_bus_state.routing_fallbacks++;
        gate = NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH;
        break;
    case NVMTL_NATIVE_ROUTE_REJECT_INVALID:
    case NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED:
    default:
        g_nvmtl_objc_bus_state.routing_rejects++;
        gate = NVMTL_NATIVE_BUS_OBJC_GATE_REJECT;
        break;
    }
    pthread_mutex_unlock(&g_nvmtl_objc_bus_lock);
    return gate;
}

#define NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(NAME, ENUM)                                                        \
    nvmtl_native_bus_objc_gate nvmtl_native_bus_objc_gate_##NAME(                                          \
        int supported, int valid, int reason_hint, int32_t detail,                                         \
        nvmtl_native_bus_objc_decision *out_decision)                                                      \
    {                                                                                                      \
        return nvmtl_native_bus_objc_route(NVMTL_NATIVE_BUS_OBJC_ENTRY_##ENUM, "objc." #NAME,              \
                                           supported, valid, reason_hint, detail, out_decision);           \
    }

NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(blit, BLIT)
NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(event, EVENT)
NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(fence, FENCE)
NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(heap, HEAP)
NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(present, PRESENT)
NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(icb, ICB)
NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(query, QUERY)
NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(argbuf, ARGBUF)
NVMTL_NATIVE_BUS_OBJC_GATE_IMPL(funcconst, FUNCCONST)

#undef NVMTL_NATIVE_BUS_OBJC_GATE_IMPL
