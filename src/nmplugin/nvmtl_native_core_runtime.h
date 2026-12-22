/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_core_runtime.h - Item 189 (P8-4): Standalone Native Metal Core
 * Runtime Orchestrator composing the six zero-RADV/zero-Vulkan foundation
 * modules into a cohesive GFX11 execution engine:
 *
 *   1. nvmtl_native_device     - GPUVM/BO bookkeeping, 48-bit VA validation,
 *                                pluggable transport (mock or PhxBringup N48N),
 *                                refcount + EOP pin lifecycle, quarantine latch
 *   2. nvmtl_native_cmdsched   - Independent GFX & Compute hardware queues,
 *                                256B-aligned ring IB slabs, PM4 Type-3 checks,
 *                                trailing 64-bit EOP fence, FIFO retirement,
 *                                structured hang diagnostics
 *   3. nvmtl_native_isa_cache  - Deterministic SHA-256 keyed GFX11 ISA disk
 *                                persistence cache, atomic writes, CRC-32
 *                                validation, startup prewarm index
 *   4. nvmtl_native_scratch    - Per-queue (GFX & Compute) GFX11 dynamic
 *                                scratch ring allocator + SPI/COMPUTE TMPRING
 *                                and scratch-base PM4 programming
 *   5. nvmtl_native_heap       - Deterministic MTLHeap GPUVM sub-allocator
 *                                (Automatic + Placement, makeAliasable,
 *                                Tracked/Untracked hazards, EOP-deferred free)
 *   6. nvmtl_native_sync       - Cross-queue MTLEvent/MTLSharedEvent 64-bit
 *                                timeline state machine, fail-closed deadlock
 *                                detection, intra-queue MTLFence barriers, and
 *                                GFX11 PM4 packet emitters
 *
 * Pure C11, zero Vulkan, zero RADV, zero Mesa runtime, zero Objective-C, and
 * zero IOKit calls. Caller-serialized and strictly fail-closed:
 *   - No partial submission on invalid PM4, cross-queue cycle, stale handle, or
 *     quarantined device/scheduler state.
 *   - Replaced scratch BOs and deferred heap allocations remain protected until
 *     their EOP fence completes; teardown releases every BO, pin, cache handle,
 *     and host allocation with zero leaks under ASan + UBSan.
 */
#ifndef NVMTL_NATIVE_CORE_RUNTIME_H
#define NVMTL_NATIVE_CORE_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_cmdsched.h"
#include "nvmtl_native_device.h"
#include "nvmtl_native_heap.h"
#include "nvmtl_native_isa_cache.h"
#include "nvmtl_native_scratch.h"
#include "nvmtl_native_sync.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits & Constants ---------------------------------------------------------------------------------------- */

#define NVMTL_CORE_RT_MAX_PIPELINES             256u
#define NVMTL_CORE_RT_MAX_HEAPS                 32u
#define NVMTL_CORE_RT_MAX_EVENTS                NVMTL_SYNC_MAX_EVENTS
#define NVMTL_CORE_RT_MAX_FENCES                NVMTL_SYNC_MAX_FENCES
#define NVMTL_CORE_RT_MAX_CMDBUF_SIGNALS        16u
#define NVMTL_CORE_RT_MAX_CMDBUF_RETIRE_TRACK   64u
#define NVMTL_CORE_RT_MAX_CMDBUF_PINNED_BOS     NVMTL_NATIVE_SCHED_MAX_PINNED_BOS
#define NVMTL_CORE_RT_DEFAULT_IB_CAP_DWORDS     4096u
#define NVMTL_CORE_RT_ISA_BO_ALIGN              4096ull
#define NVMTL_CORE_RT_SCRATCH_BO_ALIGN          4096ull
#define NVMTL_CORE_RT_SYNC_BO_ALIGN             4096ull

/* ---- Status Codes ---------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_CORE_RT_OK = 0,
    NVMTL_CORE_RT_ERR_INVALID,          /* null/malformed argument or invalid enum/state */
    NVMTL_CORE_RT_ERR_NOMEM,            /* host allocation, device budget, or heap OOM */
    NVMTL_CORE_RT_ERR_BUSY,             /* scheduler ring full / backpressure */
    NVMTL_CORE_RT_ERR_TIMEOUT,          /* wait timed out below hang threshold */
    NVMTL_CORE_RT_ERR_DEVICE_LOST,      /* device or scheduler quarantined (fail-closed) */
    NVMTL_CORE_RT_ERR_DEADLOCK,         /* cross-queue event cycle or self-deadlock rejected */
    NVMTL_CORE_RT_ERR_MONOTONIC,        /* non-monotonic event signal value */
    NVMTL_CORE_RT_ERR_FENCE_SCOPE,      /* intra-queue MTLFence used from wrong queue */
    NVMTL_CORE_RT_ERR_ORDER,            /* fence wait before update or out-of-order retire */
    NVMTL_CORE_RT_ERR_HAZARD,           /* tracked heap aliasing hazard violation */
    NVMTL_CORE_RT_ERR_DEFERRED,         /* heap range still awaiting EOP fence retirement */
    NVMTL_CORE_RT_ERR_OVERLAP,          /* invalid heap placement overlap */
    NVMTL_CORE_RT_ERR_CAPACITY,         /* fixed table or IB capacity exhausted */
    NVMTL_CORE_RT_ERR_COMPILE,          /* compiler callback missing or failed */
    NVMTL_CORE_RT_ERR_CACHE,            /* ISA cache open/IO/validation failure */
    NVMTL_CORE_RT_ERR_SCRATCH,          /* scratch layout/budget/retire failure */
    NVMTL_CORE_RT_ERR_NOT_FOUND,        /* unknown or stale handle */
    NVMTL_CORE_RT_ERR_MALFORMED_PM4,    /* invalid GFX11 PM4 Type-3 framing */
    NVMTL_CORE_RT_ERR_TRANSPORT         /* underlying transport failure */
} nvmtl_native_core_runtime_status;

const char *nvmtl_native_core_runtime_status_name(nvmtl_native_core_runtime_status st);

/* ---- Opaque Core Runtime & Command Buffer Types ---------------------------------------------------------------- */

typedef struct nvmtl_native_core_runtime nvmtl_native_core_runtime;
typedef struct nvmtl_native_core_cmdbuf  nvmtl_native_core_cmdbuf;

/* ---- Runtime Configuration ------------------------------------------------------------------------------------- */

typedef struct {
    nvmtl_native_device_config device_cfg;    /* required: transport ops & budgets */

    /* Scheduler overrides (0 -> module defaults). */
    uint32_t ring_slot_count;
    uint32_t max_ib_dwords;
    uint32_t max_pinned_bos;
    uint32_t retire_depth;
    uint32_t hang_timeout_threshold;
    uint64_t default_timeout_ns;

    /* Optional standalone GFX11 ISA disk cache.
     * Leave isa_cache_dir[0] == '\0' to run without disk persistence. */
    char     isa_cache_dir[NVMTL_ISA_CACHE_DIR_MAX];
    uint64_t isa_cache_max_bytes;             /* 0 -> NVMTL_ISA_DEFAULT_MAX_BYTES */
    uint32_t isa_cache_max_entries;           /* 0 -> NVMTL_ISA_DEFAULT_MAX_ENTRIES */
    uint32_t isa_cache_require_wave32;        /* 1 -> enforce RDNA 3 Wave32 interlock */
    uint32_t isa_cache_fsync_writes;          /* 1 -> fsync before atomic rename */
    uint32_t isa_cache_prewarm_max_keys;      /* 0 -> NVMTL_ISA_DEFAULT_PREWARM_KEYS */
    int      isa_cache_auto_prewarm;          /* 1 -> run startup prewarm into runtime pipeline table */

    /* Optional GFX11 scratch geometry & per-queue budget overrides (0 -> Phoenix 780M defaults). */
    int                    has_scratch_gpu_info;
    nvmtl_scratch_gpu_info scratch_gpu_info;
    uint64_t               scratch_budget_bytes; /* 0 -> gpu default (256 MiB) */

    uint32_t flags;                           /* reserved, must be 0 */
} nvmtl_native_core_runtime_config;

/* Initialize config with safe defaults and the caller's transport vtable. */
void nvmtl_native_core_runtime_config_init(nvmtl_native_core_runtime_config *cfg,
                                           nvmtl_native_transport_ops transport);

/* Create/destroy the standalone Native Metal core runtime.
 * On failure *out_rt is set to NULL and all partial allocations are rolled back.
 * Destroy drains/retires pending state (or safely quarantines remaining work),
 * flushes the ISA cache prewarm index, and releases every BO with zero leaks. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_create(
    const nvmtl_native_core_runtime_config *cfg,
    nvmtl_native_core_runtime **out_rt);

void nvmtl_native_core_runtime_destroy(nvmtl_native_core_runtime *rt);

/* Query device caps & quarantine state. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_query_caps(
    const nvmtl_native_core_runtime *rt,
    nvmtl_native_device_caps *out_caps);

int nvmtl_native_core_runtime_is_quarantined(const nvmtl_native_core_runtime *rt);

/* Retrieve captured hang diagnostics (returns 1 if a hang/quarantine snapshot exists, else 0). */
int nvmtl_native_core_runtime_get_hang_diag(const nvmtl_native_core_runtime *rt,
                                            nvmtl_native_hang_diag *out_diag);

/* Explicit fail-closed quarantine trigger across device + scheduler + runtime. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_quarantine(
    nvmtl_native_core_runtime *rt,
    nvmtl_native_queue_kind queue_kind,
    uint32_t reason_code);

/* ---- Pipeline Resolution & Standalone ISA Disk Cache ----------------------------------------------------------- */

/* Pluggable compiler callback invoked ONLY on ISA cache miss.
 *
 * The callback receives the key preimage `request_meta` and fills:
 *   - `*out_meta` program metadata (rsrc1..4, lds_bytes, scratch_bytes,
 *     spi_ps_input_ena/addr, num_sgprs, num_vgprs; key-preimage fields default
 *     to `request_meta` when left unchanged),
 *   - `*out_code` / `*out_code_size` (malloc'd buffer of GFX11 ISA bytes),
 *   - optional `*out_resources` / `*out_resource_size` (malloc'd or NULL/0).
 *
 * The runtime takes ownership of `*out_code` and `*out_resources` on return 0
 * and frees them with free() after uploading into an executable ISA BO and
 * persisting into the disk cache. Return 0 on success, non-zero on compile
 * failure. */
typedef int (*nvmtl_native_core_compile_fn)(void *user_ctx,
                                            const nvmtl_isa_entry_meta_t *request_meta,
                                            nvmtl_isa_entry_meta_t *out_meta,
                                            uint8_t **out_code, size_t *out_code_size,
                                            uint8_t **out_resources, size_t *out_resource_size);

typedef struct {
    uint64_t              handle;               /* generation-tagged pipeline handle */
    nvmtl_isa_cache_key_t key;                  /* deterministic 256-bit SHA-256 key */
    nvmtl_isa_entry_meta_t meta;                /* validated GFX11 program metadata */
    uint64_t              isa_bo_handle;        /* pinned device BO holding uploaded GFX11 ISA */
    uint64_t              isa_gpu_va;           /* 48-bit GPUVM VA of uploaded ISA */
    uint64_t              isa_bo_size;          /* aligned ISA BO byte size */
    uint32_t              scratch_bytes_per_wave; /* 0 or 256B-aligned per-wave scratch requirement */
    int                   from_disk_cache;      /* 1 if resolved from ISA disk cache (0 compile calls) */
    int                   from_prewarm;         /* 1 if resolved from startup prewarm resident entry */
} nvmtl_native_core_pipeline_info;

/* Resolve a compiled GFX11 pipeline:
 *   1. Compute deterministic SHA-256 key from `request_meta`.
 *   2. Check in-memory resident table (including startup-prewarmed entries).
 *   3. Check on-disk `nvmtl_native_isa_cache` if enabled.
 *   4. On miss, invoke `compile_fn`, persist atomically to disk cache, and
 *      allocate + upload an executable ISA BO via `nvmtl_native_device`.
 *
 * Repeated calls for the same key return the existing resident pipeline handle
 * (incrementing its refcount) without recompiling or re-uploading. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_resolve_pipeline(
    nvmtl_native_core_runtime *rt,
    const nvmtl_isa_entry_meta_t *request_meta,
    nvmtl_native_core_compile_fn compile_fn,
    void *compile_ctx,
    uint64_t *out_pipeline_handle,
    nvmtl_native_core_pipeline_info *out_info);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_get_pipeline_info(
    const nvmtl_native_core_runtime *rt,
    uint64_t pipeline_handle,
    nvmtl_native_core_pipeline_info *out_info);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_release_pipeline(
    nvmtl_native_core_runtime *rt,
    uint64_t pipeline_handle);

/* ---- MTLHeap Sub-Allocation Managed with EOP Fence Retirement -------------------------------------------------- */

typedef struct {
    uint64_t        handle;           /* generation-tagged heap handle */
    uint64_t        bo_handle;        /* backing nvmtl_native_device BO handle */
    uint64_t        base_va;          /* 48-bit GPUVM base VA of backing BO */
    uint64_t        total_bytes;      /* backing heap capacity */
    nvmtl_heap_type type;             /* Automatic or Placement */
    nvmtl_native_queue_kind owner_queue; /* queue whose EOP fence retires deferred frees */
} nvmtl_native_core_heap_info;

typedef struct {
    uint64_t              heap_handle;
    uint64_t              backing_bo_handle;
    uint32_t              alloc_id;
    nvmtl_heap_alloc_info info;
} nvmtl_native_core_heap_alloc;

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_create_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t size_bytes,
    uint64_t align_bytes,
    uint32_t bo_flags,
    nvmtl_heap_type type,
    nvmtl_native_queue_kind owner_queue,
    uint64_t *out_heap_handle,
    nvmtl_native_core_heap_info *out_info);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_destroy_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_alloc_from_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint64_t size_bytes,
    uint32_t align_bytes,
    nvmtl_heap_hazard_mode hazard,
    nvmtl_native_core_heap_alloc *out_alloc);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_alloc_placement_from_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint64_t offset_bytes,
    uint64_t size_bytes,
    uint32_t align_bytes,
    nvmtl_heap_hazard_mode hazard,
    nvmtl_native_core_heap_alloc *out_alloc);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_heap_make_aliasable(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint32_t alloc_id);

/* Mark a heap sub-allocation as used by the active/next submission fence on
 * the specified queue so freeing it before that EOP fence completes defers
 * recycling until retirement. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_heap_mark_used(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint32_t alloc_id,
    uint64_t fence_seq);

/* Free a heap sub-allocation. If its last_used_fence > completed EOP fence,
 * it is parked in the heap's deferred retirement queue and recycled only once
 * poll()/wait() observes the GPU pass that EOP fence. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_free_to_heap(
    nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    uint32_t alloc_id);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_get_heap_stats(
    const nvmtl_native_core_runtime *rt,
    uint64_t heap_handle,
    nvmtl_heap_stats *out_stats);

/* ---- Cross-Queue Events (MTLEvent / MTLSharedEvent) & Intra-Queue Fences (MTLFence) ---------------------------- */

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_create_event(
    nvmtl_native_core_runtime *rt,
    uint32_t *out_event_id,
    uint64_t *out_gpu_va);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_host_signal_event(
    nvmtl_native_core_runtime *rt,
    uint32_t event_id,
    uint64_t value);

/* Safe host-side setSignaledValue: completion/advance (Wave 11 / W11-NM2): completes already-encoded
 * signals (e.g. RADV fallback) and accepts idempotent repeats without ERR_MONOTONIC, writing the new
 * 64-bit timeline value into the CPU-mapped sync BO so live GPU WAIT_REG_MEM64 observes it. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_host_signal_event_safe(
    nvmtl_native_core_runtime *rt,
    uint32_t event_id,
    uint64_t value,
    int *out_advanced);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_get_event_state(
    const nvmtl_native_core_runtime *rt,
    uint32_t event_id,
    uint64_t *out_signaled,
    uint64_t *out_completed);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_create_fence(
    nvmtl_native_core_runtime *rt,
    uint32_t *out_fence_id,
    uint64_t *out_gpu_va);

/* ---- Direct Device BO Helpers (for buffers / textures / IOSurfaces) -------------------------------------------- */

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_bo_alloc(
    nvmtl_native_core_runtime *rt,
    uint64_t size,
    uint64_t align,
    uint32_t flags,
    uint64_t *out_handle,
    nvmtl_native_bo_info *out_info);

nvmtl_native_core_runtime_status nvmtl_native_core_runtime_bo_unref(
    nvmtl_native_core_runtime *rt,
    uint64_t handle);

/* ---- Native Command Buffer Recording, Scratch Growth, Sync & Submission ---------------------------------------- */

typedef void (*nvmtl_native_core_cmdbuf_cb)(void *user_ctx,
                                            nvmtl_native_queue_kind queue_kind,
                                            uint64_t submit_seq,
                                            nvmtl_native_core_runtime_status status);

/* Begin recording a command buffer targeting GFX or Compute queue. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_begin(
    nvmtl_native_core_runtime *rt,
    nvmtl_native_queue_kind queue_kind,
    nvmtl_native_core_cmdbuf **out_cb);

/* Discard an uncommitted (or already-committed) command buffer cleanly. */
void nvmtl_native_core_cmdbuf_destroy(nvmtl_native_core_cmdbuf *cb);

/* Encode a cross-queue MTLEvent wait (WAIT_REG_MEM / WAIT_REG_MEM64) with
 * fail-closed cycle/self-deadlock detection. If another queue holds the
 * satisfying signal, also wires a scheduler dependency hint when appropriate. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_wait_event(
    nvmtl_native_core_cmdbuf *cb,
    uint32_t event_id,
    uint64_t value,
    uint64_t mask64,
    uint32_t poll_interval);

/* Encode a cross-queue MTLEvent signal (RELEASE_MEM 64-bit write) with
 * strict monotonicity and cycle detection. The signal is retired automatically
 * when this command buffer's EOP fence completes during poll()/wait(). */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_signal_event(
    nvmtl_native_core_cmdbuf *cb,
    uint32_t event_id,
    uint64_t value,
    nvmtl_sync_signal_type signal_type);

/* Encode intra-queue MTLFence update / wait PM4 barriers. Enforces queue scope
 * and update-before-wait ordering fail-closed. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_update_fence(
    nvmtl_native_core_cmdbuf *cb,
    uint32_t fence_id);

nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_wait_fence(
    nvmtl_native_core_cmdbuf *cb,
    uint32_t fence_id);

/* Bind a resolved pipeline to this command buffer:
 *   - Pins the pipeline's ISA BO.
 *   - Inspects `scratch_bytes_per_wave`; if > 0 and larger than the queue's
 *     current scratch ring, allocates a new 256B-aligned scratch BO via
 *     `nvmtl_native_device`, grows `nvmtl_native_scratch` (deferring the old
 *     scratch BO for retirement on its prior EOP fence), pins the active
 *     scratch BO, and emits GFX11 SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE or
 *     COMPUTE_DISPATCH_SCRATCH_BASE + COMPUTE_TMPRING_SIZE PM4 packets into
 *     the command buffer's IB.
 *   - If `scratch_bytes_per_wave == 0`, emits a zeroed scratch config to clear
 *     stale register state without disturbing the active scratch BO. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_bind_pipeline(
    nvmtl_native_core_cmdbuf *cb,
    uint64_t pipeline_handle,
    uint32_t requested_waves);

/* Pin an arbitrary device BO for the EOP lifetime of this command buffer. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_pin_bo(
    nvmtl_native_core_cmdbuf *cb,
    uint64_t bo_handle);

/* Reference a heap sub-allocation in this command buffer: pins the heap's
 * backing BO and binds the allocation's last_used_fence to this command
 * buffer's submission sequence at commit time so deferred frees stay protected
 * until this command buffer's EOP fence retires. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_use_heap_alloc(
    nvmtl_native_core_cmdbuf *cb,
    uint64_t heap_handle,
    uint32_t alloc_id);

/* Validate GFX11 PM4 Type-3 packet framing and append raw PM4 dwords into the
 * command buffer's IB (integrates with nvmtl_pm4_compute / nvmtl_native_render_multipass
 * generated packet streams). Atomic on error: IB is untouched on refusal. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(
    nvmtl_native_core_cmdbuf *cb,
    const uint32_t *dwords,
    uint32_t count);

/* Wave 14 W14-NM2: declare an explicit host-side cross-queue dependency. The
 * command buffer is not submitted until `dep_queue` has retired `dep_seq`.
 * Valid only before end/commit, for a different queue and a non-zero seq. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_set_dependency(
    nvmtl_native_core_cmdbuf *cb,
    nvmtl_native_queue_kind dep_queue,
    uint64_t dep_seq);

/* Finalize recording (validates non-empty PM4 stream and locks against further
 * encoding). */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_end(
    nvmtl_native_core_cmdbuf *cb);

/* Commit a finalized command buffer to `nvmtl_native_cmdsched` (which appends
 * the trailing 64-bit EOP fence and pins all referenced BOs). Optional
 * completion callback fires in strict FIFO sequence order during poll()/wait().
 * On failure, no sequence is consumed and no dangling pins remain. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_commit(
    nvmtl_native_core_cmdbuf *cb,
    nvmtl_native_core_cmdbuf_cb callback,
    void *user_ctx,
    uint64_t *out_submit_seq);

/* Wait for this committed command buffer's EOP fence to complete, retiring
 * completed heap allocations, old scratch BOs, and cross-queue event signals. */
nvmtl_native_core_runtime_status nvmtl_native_core_cmdbuf_wait(
    nvmtl_native_core_cmdbuf *cb,
    uint64_t timeout_ns);

/* Inspect recorded IB dwords (read-only) for verification/debugging. */
uint32_t nvmtl_native_core_cmdbuf_ib_dwords(const nvmtl_native_core_cmdbuf *cb);
const uint32_t *nvmtl_native_core_cmdbuf_ib_data(const nvmtl_native_core_cmdbuf *cb);

/* ---- Runtime Polling & Fence Waiting --------------------------------------------------------------------------- */

typedef struct {
    nvmtl_native_poll_result sched_poll;
    uint32_t                 scratch_bos_retired;
    uint32_t                 heap_entries_retired;
    uint32_t                 event_signals_retired;
} nvmtl_native_core_poll_result;

/* Non-blocking rollup across both GFX & Compute queues:
 *   - Polls `nvmtl_native_cmdsched` (invokes completion callbacks in FIFO order
 *     and releases scheduler BO pins).
 *   - Advances `nvmtl_native_scratch` & frees retired old scratch BOs.
 *   - Advances `nvmtl_native_heap` EOP fences so deferred allocations coalesce.
 *   - Retires completed `nvmtl_native_sync` event signals in FIFO order.
 *   - Propagates device/scheduler quarantine fail-closed. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_poll(
    nvmtl_native_core_runtime *rt,
    nvmtl_native_core_poll_result *out_result);

/* Wait for `queue_kind` to reach `target_seq` and run full subsystem retirement
 * (scratch BOs, deferred heap ranges, sync signals). Propagates hang/timeout
 * quarantine cleanly. */
nvmtl_native_core_runtime_status nvmtl_native_core_runtime_wait(
    nvmtl_native_core_runtime *rt,
    nvmtl_native_queue_kind queue_kind,
    uint64_t target_seq,
    uint64_t timeout_ns);

/* ---- Unified Telemetry & Health Snapshot ----------------------------------------------------------------------- */

typedef struct {
    /* Subsystem snapshots */
    nvmtl_native_device_stats   device;
    nvmtl_native_cmdsched_stats cmdsched;
    nvmtl_isa_cache_stats_t     isa_cache;
    nvmtl_scratch_stats         scratch[NVMTL_NATIVE_QUEUE_COUNT];
    nvmtl_sync_stats            sync;

    /* Aggregate heap telemetry across all live heaps */
    uint32_t active_heaps;
    uint64_t heap_total_bytes;
    uint64_t heap_used_bytes;
    uint64_t heap_deferred_bytes;
    uint64_t heap_free_bytes;
    uint64_t heap_reclaimed_count;

    /* Orchestrator pipeline / ISA cache / scratch / lifecycle counters */
    uint32_t resident_pipelines;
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

    uint64_t cmdbufs_created;
    uint64_t cmdbufs_committed;
    uint64_t cmdbufs_rejected;
    uint64_t poll_calls;
    uint64_t wait_calls;
    uint64_t event_signals_retired;
    uint64_t post_quarantine_rejects;
    int      quarantined;
    int      isa_cache_enabled;
} nvmtl_native_core_runtime_stats;

void nvmtl_native_core_runtime_get_stats(const nvmtl_native_core_runtime *rt,
                                         nvmtl_native_core_runtime_stats *out_stats);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_CORE_RUNTIME_H */
