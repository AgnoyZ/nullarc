/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_metal_bus.h - Item 191 (P9-1): Unified Opt-In Native Metal
 * Execution Bus.
 *
 * Pure C11 facade that composes every standalone zero-RADV Native Metal
 * subsystem behind one device / queue / command-buffer lifecycle:
 *
 *   - nvmtl_native_core_runtime   (Device + CmdSched + ISA Cache + Scratch +
 *                                  Heap + Sync)
 *   - nvmtl_native_blit           (MEC blit / texture / mipmap encoder)
 *   - nvmtl_native_argbuf + nvmtl_native_funcconst
 *                                 (Tier 1/2 argument buffers + residency checks,
 *                                  function-constant specialization folded into
 *                                  the 256-bit ISA cache key)
 *   - nvmtl_native_render_multipass + nvmtl_pm4_gfx11_render_ext +
 *     nvmtl_native_present_iosurface
 *                                 (G1/G2 multi-pass, extended RGBA16F/4x MSAA
 *                                  resolve/instanced/indirect draws, IOSurface
 *                                  Present EOP handoff)
 *   - nvmtl_native_icb + nvmtl_native_query
 *                                 (Indirect Command Buffer PM4 expansion,
 *                                  occlusion ZPASS_DONE and GPU timestamp /
 *                                  pipeline-stat sampling)
 *
 * STRICT DEFAULT-OFF FAIL-CLOSED CONTRACT:
 *   - The bus is inert unless the caller explicitly opts in through
 *     `NVMTL_BACKEND=native` (or `NVMTL_BACKEND=1`, case-insensitive for
 *     "native"). When unset, empty, or "radv", `nvmtl_native_bus_is_enabled()`
 *     returns 0 and `nvmtl_native_bus_create()` fails with ERR_DISABLED without
 *     allocating anything.
 *   - Optional granular sub-gates:
 *       NVMTL_NATIVE_BUS_CACHE_DIR            disk ISA cache directory
 *       NVMTL_NATIVE_BUS_SHADOW_DIFF          enable shadow pixel-diff telemetry
 *       NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED   convert unsupported fallbacks into
 *                                             explicit REJECT_INVALID verdicts
 *   - Every routing decision is explicit and structured
 *     (`nvmtl_native_bus_route_decision()`): NATIVE_OK, FALLBACK_UNSUPPORTED,
 *     REJECT_INVALID, or REJECT_QUARANTINED, with a reason code and counters.
 *   - Once a device/scheduler quarantine latches (hang/timeout/device-lost),
 *     every mutating bus operation fails closed with ERR_QUARANTINED and is
 *     counted in `bus_quarantine_rejects`. Cleanup calls (destroy/unref/free)
 *     remain safe and leak-free.
 *
 * Pure C11, zero Vulkan, zero RADV, zero Mesa runtime, zero Objective-C, zero
 * IOKit calls, strictly offline. Synthetic fixtures only.
 */
#ifndef NVMTL_NATIVE_METAL_BUS_H
#define NVMTL_NATIVE_METAL_BUS_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_argbuf.h"
#include "nvmtl_native_blit.h"
#include "nvmtl_native_core_runtime.h"
#include "nvmtl_native_funcconst.h"
#include "nvmtl_native_icb.h"
#include "nvmtl_native_present_iosurface.h"
#include "nvmtl_native_query.h"
#include "nvmtl_native_render_multipass.h"
#include "nvmtl_pm4_gfx11_render_ext.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits & Constants ---------------------------------------------------------------------------------------- */

#define NVMTL_NATIVE_BUS_MAX_RESOURCES           1024u
#define NVMTL_NATIVE_BUS_MAX_HEAPS               32u
#define NVMTL_NATIVE_BUS_MAX_ACTIVE_CMDBUFS      64u
#define NVMTL_NATIVE_BUS_MAX_PENDING_PRESENTS    32u
#define NVMTL_NATIVE_BUS_MAX_PIPELINES           256u
#define NVMTL_NATIVE_BUS_MAX_CMDBUF_PINNED_BOS   128u
#define NVMTL_NATIVE_BUS_MAX_CMDBUF_HEAP_REFS    64u
#define NVMTL_NATIVE_BUS_MAX_CMDBUF_TEMP_BOS     128u
#define NVMTL_NATIVE_BUS_DEFAULT_IB_DWORDS       NVMTL_CORE_RT_DEFAULT_IB_CAP_DWORDS
#define NVMTL_NATIVE_BUS_FENCE_BO_BYTES          4096ull
#define NVMTL_NATIVE_BUS_CACHE_DIR_MAX           NVMTL_ISA_CACHE_DIR_MAX

/* Fixed staging GPUVA slots used by the multi-pass coordinator (virtual
 * register staging addresses; not backed by bus BOs, pinned buffers are
 * tracked separately through capture native buffer descriptors). */
#define NVMTL_NATIVE_BUS_MP_ATTR_RING_VA         0xFFFF800000100000ull
#define NVMTL_NATIVE_BUS_MP_ATTR_RING_BYTES      NVMTL_G2_ATTR_RING_DEFAULT_BYTES
#define NVMTL_NATIVE_BUS_MP_SET0_VA              0xFFFF800000200000ull
#define NVMTL_NATIVE_BUS_MP_SET0_CAP             NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES

/* ---- Status Codes ---------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_NATIVE_BUS_OK = 0,
    NVMTL_NATIVE_BUS_ERR_DISABLED,      /* NVMTL_BACKEND=native not opted in */
    NVMTL_NATIVE_BUS_ERR_INVALID,       /* null/malformed argument or invalid state */
    NVMTL_NATIVE_BUS_ERR_NOMEM,         /* host allocation or device budget failure */
    NVMTL_NATIVE_BUS_ERR_CORE,          /* underlying core runtime failure */
    NVMTL_NATIVE_BUS_ERR_RESIDENCY,     /* resource was not registered / pinned */
    NVMTL_NATIVE_BUS_ERR_UNSUPPORTED,   /* subsystem cannot encode this operation */
    NVMTL_NATIVE_BUS_ERR_CAPACITY,      /* fixed table or IB capacity exhausted */
    NVMTL_NATIVE_BUS_ERR_PENDING,       /* state transition order violation */
    NVMTL_NATIVE_BUS_ERR_QUARANTINED,   /* device/scheduler quarantined (fail-closed) */
    NVMTL_NATIVE_BUS_ERR_TIMEOUT,       /* fence wait timed out below hang threshold */
    NVMTL_NATIVE_BUS_ERR_STATE          /* argument buffer / present / query state error */
} nvmtl_native_bus_status;

const char *nvmtl_native_bus_status_name(nvmtl_native_bus_status st);

/* ---- Structured Routing Verdict & Reason Codes ----------------------------------------------------------------- */

typedef enum {
    NVMTL_NATIVE_ROUTE_NATIVE_OK = 0,        /* supported & valid -> execute natively */
    NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED, /* unsupported -> report fallback (RADV path) */
    NVMTL_NATIVE_ROUTE_REJECT_INVALID,       /* invalid argument/state or strict fail-closed */
    NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED    /* quarantined device: hard reject */
} nvmtl_native_route_verdict;

typedef enum {
    NVMTL_NATIVE_REASON_NONE = 0,
    NVMTL_NATIVE_REASON_DISABLED,
    NVMTL_NATIVE_REASON_UNSUPPORTED_OP,
    NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT,
    NVMTL_NATIVE_REASON_UNSUPPORTED_TILING,
    NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED,
    NVMTL_NATIVE_REASON_INVALID_ARG,
    NVMTL_NATIVE_REASON_OUT_OF_RANGE,
    NVMTL_NATIVE_REASON_MISALIGNED,
    NVMTL_NATIVE_REASON_OVERLAP,
    NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
    NVMTL_NATIVE_REASON_UNINITIALIZED,
    NVMTL_NATIVE_REASON_IB_CAPACITY,
    NVMTL_NATIVE_REASON_PM4_MALFORMED,
    NVMTL_NATIVE_REASON_QUARANTINED,
    NVMTL_NATIVE_REASON_CORE_ERROR,
    NVMTL_NATIVE_REASON_MP_REJECTED,
    NVMTL_NATIVE_REASON_PRESENT_STATE,
    NVMTL_NATIVE_REASON_QUERY_ERROR,
    NVMTL_NATIVE_REASON_ICB_ERROR,
    NVMTL_NATIVE_REASON_ARGBUF_ERROR,
    NVMTL_NATIVE_REASON_FUNCCONST_ERROR,
    NVMTL_NATIVE_REASON_CAPACITY,
    NVMTL_NATIVE_REASON_STATE,
    NVMTL_NATIVE_REASON_TIMEOUT
} nvmtl_native_route_reason;

typedef struct {
    nvmtl_native_route_verdict verdict;
    nvmtl_native_route_reason  reason;
    int32_t                    detail;     /* subsystem status / reject bitmask */
    const char                *operation;  /* static string, never owned */
} nvmtl_native_bus_decision;

/* ---- Opt-In Environment & Configuration ------------------------------------------------------------------------ */

typedef struct {
    int  enabled;                           /* 1 iff NVMTL_BACKEND is native / 1 */
    char cache_dir[NVMTL_NATIVE_BUS_CACHE_DIR_MAX];
    int  shadow_diff;                       /* NVMTL_NATIVE_BUS_SHADOW_DIFF */
    int  strict_fail_closed;                /* NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED */
} nvmtl_native_bus_env;

/* Pure, NULL-safe parser over already-fetched env values (case-insensitive). */
void nvmtl_native_bus_env_parse_value(const char *backend,
                                      const char *cache_dir,
                                      const char *shadow_diff,
                                      const char *strict_fail_closed,
                                      nvmtl_native_bus_env *out_env);

/* Read NVMTL_BACKEND / NVMTL_NATIVE_BUS_* from the process environment. */
void nvmtl_native_bus_parse_env(nvmtl_native_bus_env *out_env);

/* Convenience: 1 iff NVMTL_BACKEND explicitly opts in to the native bus. */
int nvmtl_native_bus_is_enabled(void);

typedef struct {
    nvmtl_native_transport_ops transport;
    int      enabled;
    int      isa_cache_auto_prewarm;        /* -1 -> inherit default (1) */
    int      strict_fail_closed;
    int      shadow_diff;
    char     cache_dir[NVMTL_NATIVE_BUS_CACHE_DIR_MAX];
    uint32_t max_ib_dwords;                 /* 0 -> core default (4096) */
    uint32_t ring_slot_count;               /* 0 -> scheduler default */
    uint32_t max_pinned_bos;                /* 0 -> scheduler default */
    uint32_t hang_timeout_threshold;        /* 0 -> scheduler default (2) */
    uint64_t default_timeout_ns;            /* 0 -> scheduler default */
} nvmtl_native_bus_config;

void nvmtl_native_bus_config_init(nvmtl_native_bus_config *cfg,
                                  nvmtl_native_transport_ops transport);

/* ---- Telemetry & Health ---------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t bus_cmdbufs_created;
    uint64_t bus_cmdbufs_committed;
    uint64_t bus_blit_ops;
    uint64_t bus_compute_ops;
    uint64_t bus_render_ops;
    uint64_t bus_present_ops;
    uint64_t bus_icb_execs;
    uint64_t bus_query_samples;
    uint64_t bus_argbuf_residency_checks;
    uint64_t bus_funcconst_specializations;
    uint64_t bus_fallbacks;
    uint64_t bus_quarantine_rejects;

    /* Extended diagnostics */
    uint64_t bus_invalid_rejects;
    uint64_t bus_argbuf_residency_rejects;
    uint64_t bus_present_retired;
    uint64_t bus_mp_submits;
    uint64_t bus_render_ext_ops;
    uint64_t bus_blit_pm4_dwords;
    uint64_t bus_render_pm4_dwords;
    uint64_t bus_render_multipass_pm4_dwords;
    uint64_t bus_compute_pm4_dwords;
    uint64_t bus_icb_pm4_dwords;
    uint64_t bus_query_pm4_dwords;
    uint64_t bus_present_pm4_dwords;
    uint64_t bus_events_signaled;
    uint64_t bus_events_waited;
    uint64_t bus_fences_updated;
    uint64_t bus_fences_waited;
    uint64_t bus_resources_registered;
    uint64_t bus_resources_unregistered;
    uint64_t bus_pipelines_released;
} nvmtl_native_bus_counters;

typedef struct {
    nvmtl_native_bus_counters     counters;
    nvmtl_native_core_runtime_stats core;
    int enabled;
    int quarantined;
    int strict_fail_closed;
    int shadow_diff;
} nvmtl_native_bus_stats;

typedef struct {
    nvmtl_native_core_poll_result core;
    uint64_t completed_seq[NVMTL_NATIVE_QUEUE_COUNT];
    uint32_t presents_retired;
} nvmtl_native_bus_poll_result;

/* ---- Resource, Heap, Command Buffer & Pipeline Descriptors ----------------------------------------------------- */

typedef enum {
    NVMTL_NATIVE_BUS_RES_FREE = 0,
    NVMTL_NATIVE_BUS_RES_DIRECT_BO,     /* bus-owned nvmtl_native_device BO */
    NVMTL_NATIVE_BUS_RES_INTERNAL_BO,   /* bus-internal temp / fence BO */
    NVMTL_NATIVE_BUS_RES_HEAP_BACKING,  /* metadata span of a core heap backing BO */
    NVMTL_NATIVE_BUS_RES_HEAP_ALLOC,    /* metadata span of a heap sub-allocation */
    NVMTL_NATIVE_BUS_RES_EXTERNAL_BO    /* caller-registered span (incl. pipeline ISA) */
} nvmtl_native_bus_resource_kind;

const char *nvmtl_native_bus_resource_kind_name(nvmtl_native_bus_resource_kind kind);

typedef struct {
    uint64_t                       res_handle;
    nvmtl_native_bus_resource_kind kind;
    uint64_t                       core_bo_handle;  /* 0 for external metadata-only spans */
    uint64_t                       gpu_va;
    uint64_t                       size;
    uint64_t                       heap_handle;     /* HEAP_ALLOC / HEAP_BACKING */
    uint32_t                       alloc_id;        /* HEAP_ALLOC */
    int                            owned;           /* 1 iff bus owns the core BO ref */
} nvmtl_native_bus_resource_info;

typedef struct {
    uint64_t                    heap_handle;
    uint64_t                    backing_res_handle;
    uint64_t                    backing_bo_handle;
    uint64_t                    base_va;
    uint64_t                    total_bytes;
    nvmtl_heap_type             type;
    nvmtl_native_queue_kind     owner_queue;
} nvmtl_native_bus_heap_info;

typedef struct {
    nvmtl_native_core_heap_alloc core;
    uint64_t                     res_handle;
} nvmtl_native_bus_heap_alloc_info;

typedef struct {
    nvmtl_native_queue_kind queue_kind;
    uint64_t                submit_seq;
    uint32_t                ib_dwords;
    uint32_t                pinned_bos;
    uint32_t                heap_refs;
    int                     ended;
    int                     committed;
} nvmtl_native_bus_cmdbuf_info;

typedef struct {
    uint64_t                 pipeline_handle;
    uint64_t                 isa_res_handle;
    nvmtl_native_core_pipeline_info core;
    nvmtl_isa_cache_key_t    key;
    int                      specialized;
} nvmtl_native_bus_pipeline_info;

typedef struct nvmtl_native_bus         nvmtl_native_bus;
typedef struct nvmtl_native_bus_cmdbuf  nvmtl_native_bus_cmdbuf;

typedef void (*nvmtl_native_bus_complete_fn)(void *user_ctx,
                                              nvmtl_native_queue_kind queue_kind,
                                              uint64_t submit_seq,
                                              nvmtl_native_bus_status status);

/* ---- Device / Bus Lifecycle ------------------------------------------------------------------------------------ */

/* Create the bus. Fails with ERR_DISABLED (and *out_bus = NULL) when
 * `cfg->enabled == 0`. Allocates the full core runtime + subsystem bridge state. */
nvmtl_native_bus_status nvmtl_native_bus_create(const nvmtl_native_bus_config *cfg,
                                                nvmtl_native_bus **out_bus);

/* Tear down every bus-owned resource, active command buffer wrapper, pending
 * present tracker, and the underlying core runtime with zero leaks. Safe on
 * NULL and safe while quarantined. */
void nvmtl_native_bus_destroy(nvmtl_native_bus *bus);

int nvmtl_native_bus_is_quarantined(const nvmtl_native_bus *bus);
int nvmtl_native_bus_device_is_enabled(const nvmtl_native_bus *bus);

nvmtl_native_bus_status nvmtl_native_bus_quarantine(nvmtl_native_bus *bus,
                                                    nvmtl_native_queue_kind queue_kind,
                                                    uint32_t reason_code);

void nvmtl_native_bus_get_counters(const nvmtl_native_bus *bus,
                                   nvmtl_native_bus_counters *out_counters);
void nvmtl_native_bus_get_stats(const nvmtl_native_bus *bus,
                                nvmtl_native_bus_stats *out_stats);
nvmtl_native_bus_status nvmtl_native_bus_query_caps(const nvmtl_native_bus *bus,
                                                    nvmtl_native_device_caps *out_caps);

/* Non-blocking rollup across both queues + present retirement; advances the
 * bus's completed sequence watermarks and retires ready IOSurface presents. */
nvmtl_native_bus_status nvmtl_native_bus_poll(nvmtl_native_bus *bus,
                                              nvmtl_native_bus_poll_result *out_result);

/* Wait for `queue_kind` to reach `target_seq`, retiring deferred heap ranges,
 * scratch BOs, event signals and present trackers. Propagates hang quarantine. */
nvmtl_native_bus_status nvmtl_native_bus_wait(nvmtl_native_bus *bus,
                                              nvmtl_native_queue_kind queue_kind,
                                              uint64_t target_seq,
                                              uint64_t timeout_ns,
                                              nvmtl_native_bus_poll_result *out_result);

/* ---- Unified Fail-Closed Routing Verdict ----------------------------------------------------------------------- */

/* Evaluates quarantine -> unsupported -> invalid -> NATIVE_OK, updating the
 * unified counters and filling `out_decision` (optional). */
nvmtl_native_route_verdict nvmtl_native_bus_route_decision(nvmtl_native_bus *bus,
                                                           const char *operation,
                                                           int supported,
                                                           int valid,
                                                           nvmtl_native_route_reason reason_hint,
                                                           int32_t detail,
                                                           nvmtl_native_bus_decision *out_decision);

/* ---- Resource Registry (buffers / textures / external spans) --------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_bo_alloc(nvmtl_native_bus *bus,
                                                  uint64_t size,
                                                  uint64_t align,
                                                  uint32_t flags,
                                                  uint64_t *out_res_handle,
                                                  nvmtl_native_bo_info *out_bo_info,
                                                  nvmtl_native_bus_decision *out_decision);

/* Cleanup: allowed while quarantined. Unrefs the core BO and removes metadata. */
nvmtl_native_bus_status nvmtl_native_bus_bo_unref(nvmtl_native_bus *bus,
                                                  uint64_t res_handle);

/* Register an externally owned BO/span (e.g. IOSurface or test fixture). The
 * bus never unrefs external resources on destroy. */
nvmtl_native_bus_status nvmtl_native_bus_register_external_bo(nvmtl_native_bus *bus,
                                                             uint64_t core_bo_handle,
                                                             uint64_t gpu_va,
                                                             uint64_t size,
                                                             uint64_t *out_res_handle,
                                                             nvmtl_native_bus_decision *out_decision);

/* Cleanup: metadata-only removal for non-owned resources. */
nvmtl_native_bus_status nvmtl_native_bus_unregister_resource(nvmtl_native_bus *bus,
                                                             uint64_t res_handle);

nvmtl_native_bus_status nvmtl_native_bus_get_resource_info(const nvmtl_native_bus *bus,
                                                           uint64_t res_handle,
                                                           nvmtl_native_bus_resource_info *out_info,
                                                           nvmtl_native_bus_decision *out_decision);

/* Find the most specific registered resource fully containing [gpu_va, gpu_va + size). */
nvmtl_native_bus_status nvmtl_native_bus_find_resource_by_va(const nvmtl_native_bus *bus,
                                                             uint64_t gpu_va,
                                                             uint64_t size,
                                                             uint64_t *out_res_handle,
                                                             nvmtl_native_bus_resource_info *out_info,
                                                             nvmtl_native_bus_decision *out_decision);

/* ---- MTLHeap Bridge -------------------------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_heap_create(nvmtl_native_bus *bus,
                                                     uint64_t size_bytes,
                                                     uint64_t align_bytes,
                                                     uint32_t bo_flags,
                                                     nvmtl_heap_type type,
                                                     nvmtl_native_queue_kind owner_queue,
                                                     uint64_t *out_heap_handle,
                                                     nvmtl_native_bus_heap_info *out_info,
                                                     nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_heap_alloc(nvmtl_native_bus *bus,
                                                    uint64_t heap_handle,
                                                    uint64_t size_bytes,
                                                    uint32_t align_bytes,
                                                    nvmtl_heap_hazard_mode hazard,
                                                    nvmtl_native_bus_heap_alloc_info *out_alloc,
                                                    nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_heap_alloc_placement(nvmtl_native_bus *bus,
                                                             uint64_t heap_handle,
                                                             uint64_t offset_bytes,
                                                             uint64_t size_bytes,
                                                             uint32_t align_bytes,
                                                             nvmtl_heap_hazard_mode hazard,
                                                             nvmtl_native_bus_heap_alloc_info *out_alloc,
                                                             nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_heap_free(nvmtl_native_bus *bus,
                                                   uint64_t heap_handle,
                                                   uint32_t alloc_id,
                                                   nvmtl_native_bus_decision *out_decision);

/* Cleanup: safe while quarantined; removes all heap metadata and destroys the core heap. */
nvmtl_native_bus_status nvmtl_native_bus_heap_destroy(nvmtl_native_bus *bus,
                                                      uint64_t heap_handle);

nvmtl_native_bus_status nvmtl_native_bus_heap_make_aliasable(nvmtl_native_bus *bus,
                                                             uint64_t heap_handle,
                                                             uint32_t alloc_id,
                                                             nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_heap_mark_used(nvmtl_native_bus *bus,
                                                        uint64_t heap_handle,
                                                        uint32_t alloc_id,
                                                        uint64_t fence_seq,
                                                        nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_heap_get_stats(const nvmtl_native_bus *bus,
                                                        uint64_t heap_handle,
                                                        nvmtl_heap_stats *out_stats,
                                                        nvmtl_native_bus_decision *out_decision);

/* ---- Command Buffer Lifecycle ---------------------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_begin(nvmtl_native_bus *bus,
                                                      nvmtl_native_queue_kind queue_kind,
                                                      nvmtl_native_bus_cmdbuf **out_cb,
                                                      nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_end(nvmtl_native_bus_cmdbuf *cb,
                                                    nvmtl_native_bus_decision *out_decision);

/* Wave 14 W14-NM2: explicit host-side cross-queue dependency (e.g. GFX waits
 * for the COMPUTE session's submit sequence before submission). */
nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_set_dependency(
    nvmtl_native_bus_cmdbuf *cb,
    nvmtl_native_queue_kind dep_queue,
    uint64_t dep_seq,
    nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_commit(nvmtl_native_bus_cmdbuf *cb,
                                                       nvmtl_native_bus_complete_fn callback,
                                                       void *user_ctx,
                                                       uint64_t *out_submit_seq,
                                                       nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_wait(nvmtl_native_bus_cmdbuf *cb,
                                                     uint64_t timeout_ns,
                                                     nvmtl_native_bus_decision *out_decision);

/* Discard wrapper + underlying command buffer. Cleanup: safe while quarantined. */
void nvmtl_native_bus_cmdbuf_destroy(nvmtl_native_bus_cmdbuf *cb);

void nvmtl_native_bus_cmdbuf_get_info(const nvmtl_native_bus_cmdbuf *cb,
                                      nvmtl_native_bus_cmdbuf_info *out_info);
uint32_t nvmtl_native_bus_cmdbuf_ib_dwords(const nvmtl_native_bus_cmdbuf *cb);
const uint32_t *nvmtl_native_bus_cmdbuf_ib_data(const nvmtl_native_bus_cmdbuf *cb);

/* ---- Sync Bridge (Cross-Queue MTLEvent / Intra-Queue MTLFence) -------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_create_event(nvmtl_native_bus *bus,
                                                      uint32_t *out_event_id,
                                                      uint64_t *out_gpu_va,
                                                      nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_signal_event(nvmtl_native_bus *bus,
                                                             nvmtl_native_bus_cmdbuf *cb,
                                                             uint32_t event_id,
                                                             uint64_t value,
                                                             nvmtl_sync_signal_type signal_type,
                                                             nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_wait_event(nvmtl_native_bus *bus,
                                                           nvmtl_native_bus_cmdbuf *cb,
                                                           uint32_t event_id,
                                                           uint64_t value,
                                                           nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_host_signal_event(nvmtl_native_bus *bus,
                                                           uint32_t event_id,
                                                           uint64_t value,
                                                           nvmtl_native_bus_decision *out_decision);

/* Safe host-side setSignaledValue: completion/advance (Wave 11 / W11-NM2): completes already-encoded
 * signals (e.g. RADV fallback) and accepts idempotent repeats without ERR_STATE/routing_rejects while
 * writing any advanced value into the CPU-mapped sync BO for GPU WAIT_REG_MEM64 visibility. */
nvmtl_native_bus_status nvmtl_native_bus_host_signal_event_safe(nvmtl_native_bus *bus,
                                                                uint32_t event_id,
                                                                uint64_t value,
                                                                nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_get_event_state(const nvmtl_native_bus *bus,
                                                         uint32_t event_id,
                                                         uint64_t *out_signaled,
                                                         uint64_t *out_completed,
                                                         nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_create_fence(nvmtl_native_bus *bus,
                                                      uint32_t *out_fence_id,
                                                      uint64_t *out_gpu_va,
                                                      nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_update_fence(nvmtl_native_bus *bus,
                                                             nvmtl_native_bus_cmdbuf *cb,
                                                             uint32_t fence_id,
                                                             nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_cmdbuf_wait_fence(nvmtl_native_bus *bus,
                                                           nvmtl_native_bus_cmdbuf *cb,
                                                           uint32_t fence_id,
                                                           nvmtl_native_bus_decision *out_decision);

/* ---- Argument Buffer & Function Constants Bridge --------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_argbuf_validate_residency(nvmtl_native_bus *bus,
                                                                   const nvmtl_argbuf_encoder_t *enc,
                                                                   const nvmtl_argbuf_residency_set_t *residency,
                                                                   nvmtl_argbuf_residency_report_t *out_report,
                                                                   nvmtl_native_bus_decision *out_decision);

/* Bind a registered bus resource into an argument buffer slot with validated offset/length. */
nvmtl_native_bus_status nvmtl_native_bus_argbuf_bind_buffer(nvmtl_native_bus *bus,
                                                            nvmtl_argbuf_encoder_t *enc,
                                                            uint32_t arg_index,
                                                            uint64_t res_handle,
                                                            uint64_t offset,
                                                            uint64_t size_bytes,
                                                            uint32_t stride_bytes,
                                                            nvmtl_native_bus_decision *out_decision);

/* Specialize `base_meta` with `fc_or_null` (if non-NULL) into the canonical
 * 256-bit ISA cache key and resolve/compile through the core runtime. */
nvmtl_native_bus_status nvmtl_native_bus_pipeline_resolve(nvmtl_native_bus *bus,
                                                          const nvmtl_isa_entry_meta_t *base_meta,
                                                          const nvmtl_funcconst_table_t *fc_or_null,
                                                          nvmtl_native_core_compile_fn compile_fn,
                                                          void *compile_ctx,
                                                          nvmtl_native_bus_pipeline_info *out_pipeline,
                                                          nvmtl_native_bus_decision *out_decision);

/* Pure metadata specialization: folds `fc` into `base_meta` and computes the
 * canonical 256-bit ISA cache key without compiling or allocating a pipeline.
 * Increments `bus_funcconst_specializations` on success. */
nvmtl_native_bus_status nvmtl_native_bus_funcconst_specialize(nvmtl_native_bus *bus,
                                                              const nvmtl_isa_entry_meta_t *base_meta,
                                                              const nvmtl_funcconst_table_t *fc,
                                                              nvmtl_isa_entry_meta_t *out_specialized_meta,
                                                              nvmtl_isa_cache_key_t *out_key,
                                                              nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_pipeline_release(nvmtl_native_bus *bus,
                                                          uint64_t pipeline_handle,
                                                          nvmtl_native_bus_decision *out_decision);

/* ---- Compute Bridge -------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t pipeline_handle;
    uint32_t requested_waves;   /* 0 -> 1 */
    uint32_t grid_x;
    uint32_t grid_y;
    uint32_t grid_z;
    uint32_t tg_x;
    uint32_t tg_y;
    uint32_t tg_z;
} nvmtl_native_bus_compute_dispatch_desc;

nvmtl_native_bus_status nvmtl_native_bus_compute_dispatch(nvmtl_native_bus *bus,
                                                          nvmtl_native_bus_cmdbuf *cb,
                                                          const nvmtl_native_bus_compute_dispatch_desc *desc,
                                                          nvmtl_native_bus_decision *out_decision);

/* ---- Blit Encoder Bridge (Compute queue) ----------------------------------------------------------------------- */

typedef struct {
    const nvmtl_native_blit_buffer *src;
    uint64_t                        src_offset;
    uint64_t                        src_bytes_per_row;
    uint64_t                        src_bytes_per_image;
    const nvmtl_native_blit_texture *dst_tex;
    uint32_t                        dst_slice;
    uint32_t                        dst_level;
    uint32_t                        dst_x;
    uint32_t                        dst_y;
    uint32_t                        dst_z;
    uint32_t                        width;
    uint32_t                        height;
    uint32_t                        depth;
} nvmtl_native_bus_blit_buffer_to_texture_desc;

typedef struct {
    const nvmtl_native_blit_texture *src_tex;
    uint32_t                        src_slice;
    uint32_t                        src_level;
    uint32_t                        src_x;
    uint32_t                        src_y;
    uint32_t                        src_z;
    uint32_t                        width;
    uint32_t                        height;
    uint32_t                        depth;
    const nvmtl_native_blit_buffer *dst;
    uint64_t                        dst_offset;
    uint64_t                        dst_bytes_per_row;
    uint64_t                        dst_bytes_per_image;
} nvmtl_native_bus_blit_texture_to_buffer_desc;

typedef struct {
    const nvmtl_native_blit_texture *src_tex;
    uint32_t                        src_slice;
    uint32_t                        src_level;
    uint32_t                        src_x;
    uint32_t                        src_y;
    uint32_t                        src_z;
    const nvmtl_native_blit_texture *dst_tex;
    uint32_t                        dst_slice;
    uint32_t                        dst_level;
    uint32_t                        dst_x;
    uint32_t                        dst_y;
    uint32_t                        dst_z;
    uint32_t                        width;
    uint32_t                        height;
    uint32_t                        depth;
} nvmtl_native_bus_blit_texture_to_texture_desc;

nvmtl_native_bus_status nvmtl_native_bus_blit_fill_buffer(nvmtl_native_bus *bus,
                                                          nvmtl_native_bus_cmdbuf *cb,
                                                          const nvmtl_native_blit_buffer *dst,
                                                          uint64_t offset,
                                                          uint64_t length,
                                                          uint8_t value,
                                                          nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_blit_copy_buffer(nvmtl_native_bus *bus,
                                                          nvmtl_native_bus_cmdbuf *cb,
                                                          const nvmtl_native_blit_buffer *src,
                                                          uint64_t src_offset,
                                                          const nvmtl_native_blit_buffer *dst,
                                                          uint64_t dst_offset,
                                                          uint64_t size,
                                                          nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_blit_copy_buffer_to_texture(
    nvmtl_native_bus *bus,
    nvmtl_native_bus_cmdbuf *cb,
    const nvmtl_native_bus_blit_buffer_to_texture_desc *desc,
    nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_blit_copy_texture_to_buffer(
    nvmtl_native_bus *bus,
    nvmtl_native_bus_cmdbuf *cb,
    const nvmtl_native_bus_blit_texture_to_buffer_desc *desc,
    nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_blit_copy_texture_to_texture(
    nvmtl_native_bus *bus,
    nvmtl_native_bus_cmdbuf *cb,
    const nvmtl_native_bus_blit_texture_to_texture_desc *desc,
    nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_blit_generate_mipmaps(nvmtl_native_bus *bus,
                                                               nvmtl_native_bus_cmdbuf *cb,
                                                               const nvmtl_native_blit_texture *tex,
                                                               uint32_t flags,
                                                               nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_blit_synchronize_resource(nvmtl_native_bus *bus,
                                                                   nvmtl_native_bus_cmdbuf *cb,
                                                                   const nvmtl_native_blit_buffer *buf,
                                                                   nvmtl_native_bus_decision *out_decision);

/* ---- Extended Render Bridge (GFX queue) ------------------------------------------------------------------------ */

nvmtl_native_bus_status nvmtl_native_bus_render_ext_cb0(nvmtl_native_bus *bus,
                                                        nvmtl_native_bus_cmdbuf *cb,
                                                        const nvmtl_gfx11_ext_rt_desc *rt,
                                                        nvmtl_gfx11_blend_mode blend,
                                                        uint32_t spi_shader_col_format,
                                                        nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_render_ext_msaa_state(nvmtl_native_bus *bus,
                                                               nvmtl_native_bus_cmdbuf *cb,
                                                               const nvmtl_gfx11_ext_rt_desc *rt,
                                                               const nvmtl_gfx11_ext_depth_desc *depth_or_null,
                                                               nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_render_ext_msaa_restore_1x(nvmtl_native_bus *bus,
                                                                    nvmtl_native_bus_cmdbuf *cb,
                                                                    nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_render_ext_resolve(nvmtl_native_bus *bus,
                                                            nvmtl_native_bus_cmdbuf *cb,
                                                            const nvmtl_gfx11_ext_resolve_desc *desc,
                                                            nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_render_ext_num_instances(nvmtl_native_bus *bus,
                                                                  nvmtl_native_bus_cmdbuf *cb,
                                                                  uint32_t instance_count,
                                                                  nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_render_ext_draw_offsets(nvmtl_native_bus *bus,
                                                                 nvmtl_native_bus_cmdbuf *cb,
                                                                 uint32_t base_vertex,
                                                                 uint32_t base_instance,
                                                                 uint32_t vs_user_data_slot,
                                                                 nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_render_ext_indirect_draw(nvmtl_native_bus *bus,
                                                                  nvmtl_native_bus_cmdbuf *cb,
                                                                  const nvmtl_gfx11_ext_indirect_desc *desc,
                                                                  nvmtl_native_bus_decision *out_decision);

/* ---- Multi-Pass Render Coordinator Bridge (GFX queue) ---------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_render_multipass(nvmtl_native_bus *bus,
                                                          nvmtl_native_bus_cmdbuf *cb,
                                                          const nvmtl_mp_cb_capture *capture,
                                                          nvmtl_mp_submit_result *out_result,
                                                          nvmtl_native_bus_decision *out_decision);

/* ---- IOSurface Present Bridge (GFX queue) ---------------------------------------------------------------------- */

nvmtl_native_bus_status nvmtl_native_bus_present_record(nvmtl_native_bus *bus,
                                                        nvmtl_native_bus_cmdbuf *cb,
                                                        const nvmtl_present_desc *desc,
                                                        int depth_active,
                                                        uint64_t *out_fence_seq,
                                                        nvmtl_native_bus_decision *out_decision);

/* ---- ICB Bridge ------------------------------------------------------------------------------------------------ */

nvmtl_native_bus_status nvmtl_native_bus_icb_execute(nvmtl_native_bus *bus,
                                                     nvmtl_native_bus_cmdbuf *cb,
                                                     const nvmtl_native_icb *icb,
                                                     uint32_t start,
                                                     uint32_t count,
                                                     const nvmtl_icb_inherited_state *inherited_or_null,
                                                     nvmtl_icb_emit_stats *out_stats,
                                                     nvmtl_native_bus_decision *out_decision);

/* ---- Occlusion / Timestamp Query Bridge ------------------------------------------------------------------------ */

nvmtl_native_bus_status nvmtl_native_bus_occlusion_begin(nvmtl_native_bus *bus,
                                                         nvmtl_native_bus_cmdbuf *cb,
                                                         const nvmtl_occlusion_heap *heap,
                                                         uint32_t slot_index,
                                                         nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_occlusion_end(nvmtl_native_bus *bus,
                                                       nvmtl_native_bus_cmdbuf *cb,
                                                       const nvmtl_occlusion_heap *heap,
                                                       uint32_t slot_index,
                                                       nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_counter_timestamp(nvmtl_native_bus *bus,
                                                           nvmtl_native_bus_cmdbuf *cb,
                                                           const nvmtl_counter_sample_buffer *csb,
                                                           uint32_t slot_index,
                                                           nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_counter_pipelinestat(nvmtl_native_bus *bus,
                                                              nvmtl_native_bus_cmdbuf *cb,
                                                              const nvmtl_counter_sample_buffer *csb,
                                                              uint32_t slot_index,
                                                              int is_end,
                                                              nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_query_resolve_occlusion(nvmtl_native_bus *bus,
                                                                 const nvmtl_occlusion_heap *heap,
                                                                 const void *raw_slot_bytes,
                                                                 size_t raw_slot_len,
                                                                 nvmtl_visibility_mode mode,
                                                                 uint64_t *result_out,
                                                                 nvmtl_native_bus_decision *out_decision);

nvmtl_native_bus_status nvmtl_native_bus_query_resolve_timestamps(nvmtl_native_bus *bus,
                                                                 const nvmtl_counter_sample_buffer *csb,
                                                                 const uint64_t *raw_ticks,
                                                                 uint32_t count,
                                                                 const nvmtl_clock_calibration *calib,
                                                                 uint64_t *resolved_ns_out,
                                                                 nvmtl_native_bus_decision *out_decision);

const char *nvmtl_native_bus_verdict_name(nvmtl_native_route_verdict verdict);
const char *nvmtl_native_bus_reason_name(nvmtl_native_route_reason reason);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_METAL_BUS_H */
