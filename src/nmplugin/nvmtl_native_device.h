/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_device.h - Standalone Native Metal device, GPUVM/BO bookkeeping,
 * and direct PhxBringup transport abstraction (Item 186 / P8-1).
 *
 * Pure C11. ZERO Vulkan, ZERO RADV, ZERO Mesa runtime, ZERO IOKit calls.
 * The live device path is abstracted behind the pluggable
 * `nvmtl_native_transport_ops` vtable so the same bookkeeping, budget guards,
 * 48-bit GPUVM VA validation, IOSurface pinning and fault isolation can be
 * driven by either:
 *
 *   - a direct PhxBringup ('N48N') transport shim described by
 *     `nvmtl_phxbringup_transport_desc` (the optional live descriptor mirrors
 *     the selectors and wire structs in src/phxbringup/PhxNativeABI.h), or
 *   - `nvmtl_native_mock_transport`, a deterministic in-memory mock used by
 *     the offline ASan + UBSan test suite.
 *
 * The BO table is serialized across resource and scheduler callers. Transport
 * submission and fence sequencing remain caller-managed. The device is fail-closed:
 * budgets, alignment, 48-bit canonical GPUVM VA bounds, overlaps and stale
 * generation-tagged handles are all validated before any transport call. Once
 * a fatal device-lost/quarantine transition latches, new BO allocations,
 * imports, submissions and fence queries/waits return
 * NVMTL_NATIVE_ERR_DEVICE_LOST without touching the transport.
 */
#ifndef NVMTL_NATIVE_DEVICE_H
#define NVMTL_NATIVE_DEVICE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Status codes ------------------------------------------------------------------------------------------------
 *
 * Negative errno-compatible values (Darwin): NVMTL_NATIVE_ERR_NOMEM == -ENOMEM (-12), matching the fail-closed
 * budget contract. Transport callbacks return 0 on success and a negative `nvmtl_native_status` on failure. */
typedef enum {
    NVMTL_NATIVE_OK                = 0,
    NVMTL_NATIVE_ERR_INVALID       = -22, /* -EINVAL      */
    NVMTL_NATIVE_ERR_NOMEM         = -12, /* -ENOMEM      */
    NVMTL_NATIVE_ERR_BUSY          = -16, /* -EBUSY       */
    NVMTL_NATIVE_ERR_VA_OVERLAP    = -48, /* -EADDRINUSE  */
    NVMTL_NATIVE_ERR_TIMEOUT       = -60, /* -ETIMEDOUT   */
    NVMTL_NATIVE_ERR_STALE         = -70, /* -ESTALE      */
    NVMTL_NATIVE_ERR_OVERFLOW      = -84, /* -EOVERFLOW   */
    NVMTL_NATIVE_ERR_DEVICE_LOST   = -19, /* -ENODEV      */
    NVMTL_NATIVE_ERR_TRANSPORT     = -5,  /* -EIO         */
    NVMTL_NATIVE_ERR_UNSUPPORTED   = -45  /* -ENOTSUP     */
} nvmtl_native_status;

const char *nvmtl_native_status_name(nvmtl_native_status status);

/* ---- Hardware / ABI constants ---------------------------------------------------------------------------------- */

#define NVMTL_NATIVE_GFX_IP_MAJOR        11u
#define NVMTL_NATIVE_GFX_IP_MINOR        0u
#define NVMTL_NATIVE_GFX_IP_REV          3u
#define NVMTL_NATIVE_GFX1103_CU_COUNT    12u

#define NVMTL_NATIVE_PAGE_SIZE           4096ull
#define NVMTL_NATIVE_IB_ALIGN            256u
#define NVMTL_NATIVE_TILED_ALIGN         65536ull /* 64 KiB, GFX11 DB SW_MODE=24 (SW_64KB_Z_X) */
#define NVMTL_NATIVE_FENCE_ALIGN         8ull     /* RELEASE_MEM 64-bit data writes */

/* GPUVM is a 48-bit canonical address space (low half [0, 2^47), high half [0xFFFF8000_00000000, 2^64)). */
#define NVMTL_NATIVE_VA_BITS             48u
#define NVMTL_NATIVE_VA_LOW_LIMIT        (1ull << 47)
#define NVMTL_NATIVE_VA_HIGH_BASE        0xFFFF800000000000ull
#define NVMTL_NATIVE_VA_MASK             0x0000FFFFFFFFFFFFull

#define NVMTL_NATIVE_MAX_BO_BYTES        (1ull << 36) /* 64 GiB sanity cap (matches RADV winsys kRadvMaxBoSizeBytes) */
#define NVMTL_NATIVE_MAX_BOS_DEFAULT     4096u
#define NVMTL_NATIVE_MAX_BOS_LIMIT       65536u
#define NVMTL_NATIVE_MAX_IB_DWORDS_CAP   (1u << 22)   /* 16M dwords = 64 MiB hard cap */

/* Independent native hardware queues (indexes into per-queue state and transport callbacks). */
typedef enum {
    NVMTL_NATIVE_QUEUE_GFX     = 0,
    NVMTL_NATIVE_QUEUE_COMPUTE = 1,
    NVMTL_NATIVE_QUEUE_COUNT   = 2
} nvmtl_native_queue_kind;

/* BO flags. Unknown flag bits are rejected fail-closed. */
#define NVMTL_NATIVE_BO_CPU_MAPPED  (1u << 0) /* caller requires a valid CPU mapping */
#define NVMTL_NATIVE_BO_IOSURFACE   (1u << 1) /* imported IOSurface plane: zero-copy, pinned until EOP completion */
#define NVMTL_NATIVE_BO_TILED       (1u << 2) /* tiled / GFX11 SW_MODE=24: requires >= 64 KiB alignment */
#define NVMTL_NATIVE_BO_VRAM        (1u << 3) /* placed in VRAM/ReBAR visible aperture budget */
#define NVMTL_NATIVE_BO_RING        (1u << 4) /* scheduler ring slab / fence slot */
#define NVMTL_NATIVE_BO_HIGH_VA     (1u << 5) /* GFX11 SPI attribute-ring VA window */
#define NVMTL_NATIVE_BO_SW_MODE24   NVMTL_NATIVE_BO_TILED
#define NVMTL_NATIVE_BO_KNOWN_MASK  (NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_IOSURFACE | \
                                     NVMTL_NATIVE_BO_TILED | NVMTL_NATIVE_BO_VRAM | NVMTL_NATIVE_BO_RING | +                                     NVMTL_NATIVE_BO_HIGH_VA)

/* Fault reason codes passed to transport.reset_or_quarantine() (aligned with PHXN_SEL_DBG_FAULT reasons). */
#define NVMTL_NATIVE_FAULT_REASON_NONE         0u
#define NVMTL_NATIVE_FAULT_REASON_HANG_STAGE1  1u
#define NVMTL_NATIVE_FAULT_REASON_HANG_STAGE2  2u
#define NVMTL_NATIVE_FAULT_REASON_HANG_STAGE3  3u
#define NVMTL_NATIVE_FAULT_REASON_WAIT_TIMEOUT 4u
#define NVMTL_NATIVE_FAULT_REASON_SOFT_RESET   5u
#define NVMTL_NATIVE_FAULT_REASON_TRANSPORT    6u
#define NVMTL_NATIVE_FAULT_REASON_CAPS         7u

/* ---- Device capabilities ---------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t gfx_ip_major;          /* 11 */
    uint32_t gfx_ip_minor;          /* 0 */
    uint32_t gfx_ip_rev;            /* 3 (GFX1103 / Phoenix 780M) */
    uint32_t cu_count;              /* 12 on Radeon 780M */
    uint32_t max_waves_per_cu;      /* 32 */
    uint32_t supports_wave32;       /* 1: Wave32 path available (NN/MPS interlock requires wave32) */
    uint32_t supports_wave64;       /* 1: Wave64 ISA encodable (not permitted for NN/MPS) */

    uint64_t vram_bytes;            /* total VRAM / carved-out UMA aperture */
    uint64_t vram_visible_bytes;    /* ReBAR / visible aperture cap */
    uint64_t gtt_bytes;             /* GTT/system allocation budget */
    uint64_t wired_budget_bytes;    /* UMA wired host-RAM budget */
    uint64_t max_bo_bytes;          /* per-BO cap (0 -> NVMTL_NATIVE_MAX_BO_BYTES) */

    uint32_t max_ib_dwords;         /* maximum IB length in dwords */
    uint32_t max_ibs_per_submit;    /* per-submission IB count limit (PHXN_MAX_IBS = 64) */
    uint32_t max_ring_dwords;       /* ring buffer capacity in dwords */
    uint32_t max_doorbell_slots;    /* doorbell window slots */
    uint32_t max_fence_slots;       /* hardware fence slots (PHXN_FENCE_SLOTS = 16) */
    uint32_t max_bos;               /* BO handle capacity (PHXN_MAX_BOS = 4096) */
    uint32_t page_size_bytes;       /* 4096 */
    uint32_t ring_alignment_bytes;  /* 256 (64 dwords) CP/MEC IB start alignment */
    uint32_t tiled_alignment_bytes; /* 65536 (GFX11 SW_MODE=24 / DB SW_64KB_Z_X) */

    uint64_t va_low_first;          /* kernel-reported low GPUVM window (inclusive) */
    uint64_t va_low_last;
    uint64_t va_high_first;         /* kernel-reported high GPUVM window (inclusive, 0xFFFF8000_xxxxxxxx) */
    uint64_t va_high_last;

    uint32_t reserved[8];
} nvmtl_native_device_caps;

/* ---- Pluggable transport ops vtable ----------------------------------------------------------------------------
 *
 * Every callback returns 0 on success or a negative nvmtl_native_status on failure. `ctx` is opaque to the device
 * layer. The live PhxBringup shim maps these calls onto N48N selectors 1 (QUERYINFO), 3 (BOCREATE), 4 (BOFREE),
 * 5 (GEMVA), 7 (SUBMIT), 8 (WAITSEQ) and 23 (SURF_SHARE import); the offline mock implements them in memory. */
typedef struct {
    uint32_t width, height, pitch, format;
} nvmtl_native_iosurface_layout;

typedef struct {
    /* Allocate a BO, return an opaque transport handle, its GPUVA and an optional CPU mapping. */
    int (*bo_alloc)(void *ctx, uint64_t size, uint64_t align, uint32_t flags,
                    uint32_t *out_bo_handle, uint64_t *out_gpu_va, void **out_cpu_ptr);

    /* Free a BO. Must reject handles that are not live (return negative status). */
    int (*bo_free)(void *ctx, uint32_t bo_handle);

    /* Import one IOSurface plane as a zero-copy Shared Bo (selector-23 style). No CPU mapping is returned. */
    int (*bo_import_iosurface)(void *ctx, uint32_t surface_id, uint64_t size, uint64_t align,
                               uint32_t flags, uint32_t *out_bo_handle, uint64_t *out_gpu_va);

    /* Submit one IB on queue_kind; the trailing 64-bit EOP fence writes fence_seq to fence_va. */
    int (*submit_ib)(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t ib_va,
                     uint32_t ib_dwords, uint64_t fence_va, uint64_t fence_seq,
                     uint64_t *out_submit_id);

    /* Non-blocking fence rollup for queue_kind: latest completed sequence written to fence_va. */
    int (*query_fence)(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t fence_va,
                       uint64_t *out_completed_seq);

    /* Wait up to timeout_ns for fence_va >= target_seq. 0 = retired, NVMTL_NATIVE_ERR_TIMEOUT = not retired. */
    int (*wait_fence)(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t fence_va,
                      uint64_t target_seq, uint64_t timeout_ns);

    /* Report device capabilities once at device creation. */
    int (*query_device_caps)(void *ctx, nvmtl_native_device_caps *out_caps);

    /* Fatal fault / hang rollout: reset or quarantine the queue/device. Invoked once per fault transition. */
    int (*reset_or_quarantine)(void *ctx, nvmtl_native_queue_kind queue_kind, uint32_t reason_code);

    void *ctx;

    /* Optional direct sharing of a task-owned, offset-zero plane. */
    int (*bo_export_iosurface)(void *ctx, uint32_t surface_id, uint64_t size, uint64_t align,
        uint32_t flags, const nvmtl_native_iosurface_layout *layout, uint32_t *handle, uint64_t *va);
} nvmtl_native_transport_ops;

/* ---- Device configuration & opaque device ---------------------------------------------------------------------- */

typedef struct {
    nvmtl_native_transport_ops transport; /* all 8 callbacks must be non-NULL (fail-closed) */
    uint32_t max_bos;                     /* 0 -> caps.max_bos (or 4096) */
    uint32_t max_ib_dwords;               /* 0 -> caps.max_ib_dwords */
    uint64_t wired_budget_bytes;          /* 0 -> caps.wired_budget_bytes */
    uint64_t vram_budget_bytes;           /* 0 -> min(caps.vram_bytes, caps.vram_visible_bytes) */
    uint64_t max_bo_bytes;                /* 0 -> caps.max_bo_bytes (or 64 GiB) */
    uint32_t flags;                       /* reserved, must be 0 */
} nvmtl_native_device_config;

typedef struct nvmtl_native_device nvmtl_native_device;

typedef struct {
    uint64_t handle;           /* generation-tagged opaque handle: (generation << 32) | (slot_index + 1) */
    uint64_t gpu_va;
    uint64_t size;             /* aligned byte size */
    uint64_t alignment;        /* effective power-of-two alignment */
    uint32_t flags;            /* NVMTL_NATIVE_BO_* */
    uint32_t refcount;         /* logical references (unref to 0 while pinned defers physical free) */
    uint32_t pin_count;        /* in-flight EOP pins owned by the scheduler */
    uint32_t generation;       /* slot generation tag */
    uint32_t transport_handle; /* opaque handle owned by the transport */
    uint32_t surface_id;       /* nonzero only for NVMTL_NATIVE_BO_IOSURFACE imports */
    void    *cpu_ptr;          /* transport CPU map, or NULL */
} nvmtl_native_bo_info;

typedef struct {
    uint64_t bo_alloc_ok;
    uint64_t bo_alloc_fail;
    uint64_t bo_free_ok;
    uint64_t bo_free_stale_reject; /* double-free, stale generation handle, or refcount underflow */
    uint64_t bo_free_fail;         /* transport bo_free returned an error */
    uint64_t iosurface_imports;
    uint64_t iosurface_import_fail;
    uint64_t handle_stale_rejects; /* bo_get/ref on a stale or invalid handle */
    uint64_t pin_underflow_rejects;

    uint64_t wired_bytes_current;
    uint64_t wired_bytes_peak;
    uint64_t vram_bytes_current;
    uint64_t vram_bytes_peak;

    uint64_t va_overlap_rejects;
    uint64_t va_invalid_rejects;
    uint64_t alignment_rejects;
    uint64_t budget_rejects;
    uint64_t table_full_rejects;
    uint64_t flag_rejects;

    uint64_t submit_ok;
    uint64_t submit_fail;
    uint64_t fence_query_ok;
    uint64_t fence_query_fail;
    uint64_t fence_waits_ok;
    uint64_t fence_waits_timeout;
    uint64_t fence_waits_error;

    uint64_t device_lost_count; /* fatal device-lost / quarantine latch transitions */
    uint64_t quarantine_events; /* every quarantine request (including repeated queues) */
    uint64_t post_quarantine_rejects;
    uint32_t active_bos;
    uint32_t total_pins;
    uint32_t quarantined;
    nvmtl_native_queue_kind last_fault_queue;
    uint32_t last_fault_reason;
} nvmtl_native_device_stats;

/* Convenience initializer: zeroes cfg and copies the transport vtable. */
void nvmtl_native_device_config_init(nvmtl_native_device_config *cfg,
                                     nvmtl_native_transport_ops transport);

/* Create/destroy. On failure *out_dev is set to NULL and nothing is leaked. Destroy frees every still-live BO
 * (including pinned/deferred-free BOs) through transport.bo_free so the transport never leaks handles. */
nvmtl_native_status nvmtl_native_device_create(const nvmtl_native_device_config *cfg,
                                               nvmtl_native_device **out_dev);
void nvmtl_native_device_destroy(nvmtl_native_device *dev);

/* Capabilities & fault state. */
nvmtl_native_status nvmtl_native_device_query_caps(const nvmtl_native_device *dev,
                                                   nvmtl_native_device_caps *out_caps);
int nvmtl_native_device_is_quarantined(const nvmtl_native_device *dev);

/* Latch fail-closed quarantine and notify transport.reset_or_quarantine(). Idempotent latch: the first call
 * increments device_lost_count and flips quarantined; every call increments quarantine_events and notifies the
 * transport for the given queue. Cleanup (bo_unref/bo_unpin/destroy) remains possible while quarantined. */
nvmtl_native_status nvmtl_native_device_quarantine(nvmtl_native_device *dev,
                                                   nvmtl_native_queue_kind queue_kind,
                                                   uint32_t reason_code);

/* ---- BO lifecycle (generation-tagged handles, refcount + EOP pin count) ----------------------------------------
 *
 * bo_alloc returns a handle with refcount = 1, pin_count = 0. bo_ref increments refcount; bo_unref decrements it
 * and frees the BO through transport.bo_free at 0 only when pin_count == 0 (otherwise the BO stays alive and VA
 * reserved until the last pin is released). Pin/unpin are used by the command scheduler around in-flight EOPs.
 * Any stale, double-freed, underflowed or foreign handle fails closed without double-freeing. */
nvmtl_native_status nvmtl_native_device_bo_alloc(nvmtl_native_device *dev, uint64_t size, uint64_t align,
                                                 uint32_t flags, uint64_t *out_handle,
                                                 nvmtl_native_bo_info *out_info);
nvmtl_native_status nvmtl_native_device_bo_import_iosurface(nvmtl_native_device *dev, uint32_t surface_id,
                                                            uint64_t size, uint64_t align, uint32_t flags,
                                                            uint64_t *out_handle,
                                                            nvmtl_native_bo_info *out_info);
nvmtl_native_status nvmtl_native_device_bo_export_iosurface(nvmtl_native_device *dev, uint32_t surface_id,
    uint64_t size, const nvmtl_native_iosurface_layout *layout, uint64_t *out_handle, nvmtl_native_bo_info *out_info);
nvmtl_native_status nvmtl_native_device_bo_get(nvmtl_native_device *dev, uint64_t handle,
                                               nvmtl_native_bo_info *out_info);
nvmtl_native_status nvmtl_native_device_bo_ref(nvmtl_native_device *dev, uint64_t handle);
nvmtl_native_status nvmtl_native_device_bo_unref(nvmtl_native_device *dev, uint64_t handle);
nvmtl_native_status nvmtl_native_device_bo_pin(nvmtl_native_device *dev, uint64_t handle);
nvmtl_native_status nvmtl_native_device_bo_unpin(nvmtl_native_device *dev, uint64_t handle);

/* ---- 48-bit GPUVM VA validation helpers ------------------------------------------------------------------------ */

/* Canonical 48-bit GPUVM check: low half [0x1, 2^47) or high half [0xFFFF8000_00000000, 2^64). */
int nvmtl_native_va_is_canonical_48(uint64_t va);

/* Full range check: nonzero, canonical 48-bit start, power-of-two alignment (>= 4 KiB), no uint64 wrap and no
 * crossing of the low/high canonical half boundary. Returns NVMTL_NATIVE_OK or NVMTL_NATIVE_ERR_INVALID /
 * NVMTL_NATIVE_ERR_OVERFLOW. */
nvmtl_native_status nvmtl_native_va_validate_range(uint64_t va, uint64_t size, uint64_t align);

/* ---- Device transport wrappers (used by nvmtl_native_cmdsched) ------------------------------------------------- */

nvmtl_native_status nvmtl_native_device_submit_ib(nvmtl_native_device *dev,
                                                  nvmtl_native_queue_kind queue_kind,
                                                  uint64_t ib_va, uint32_t ib_dwords,
                                                  uint64_t fence_va, uint64_t fence_seq,
                                                  uint64_t *out_submit_id);
nvmtl_native_status nvmtl_native_device_query_fence(nvmtl_native_device *dev,
                                                    nvmtl_native_queue_kind queue_kind,
                                                    uint64_t fence_va, uint64_t *out_completed_seq);
nvmtl_native_status nvmtl_native_device_wait_fence(nvmtl_native_device *dev,
                                                   nvmtl_native_queue_kind queue_kind,
                                                   uint64_t fence_va, uint64_t target_seq,
                                                   uint64_t timeout_ns);

/* Copy telemetry snapshot (never fails; zeroes out_stats on NULL dev). */
void nvmtl_native_device_get_stats(const nvmtl_native_device *dev, nvmtl_native_device_stats *out_stats);

/* ---- Optional direct PhxBringup ('N48N') transport descriptor -------------------------------------------------
 *
 * Mirrors the N48N selectors, ABI identity and exact wire struct layouts from src/phxbringup/PhxNativeABI.h so a
 * host that owns an open IOConnect can bind a direct shim without RADV/Vulkan. Nothing in this module calls IOKit;
 * the test suite only validates descriptor/capability alignment and never opens a device. */
#define NVMTL_PHXN_UC_TYPE        0x4E34384Eu /* 'N48N' */
#define NVMTL_PHXN_ABI_VERSION    1u
#define NVMTL_PHXN_ABI_MINOR      12u
#define NVMTL_PHXN_KEXT_BUILD     36u
#define NVMTL_PHXN_MAX_IBS        64u
#define NVMTL_PHXN_MAX_BOS        4096u
#define NVMTL_PHXN_FENCE_SLOTS    16u
#define NVMTL_PHXN_VMID           8u
#define NVMTL_PHXN_SEQ_LAST       0xFFFFFFFFFFFFFFFFull

enum {
    NVMTL_PHXN_SEL_HELLO         = 0,
    NVMTL_PHXN_SEL_QUERYINFO     = 1,
    NVMTL_PHXN_SEL_READREGS      = 2,
    NVMTL_PHXN_SEL_BOCREATE      = 3,
    NVMTL_PHXN_SEL_BOFREE        = 4,
    NVMTL_PHXN_SEL_GEMVA         = 5,
    NVMTL_PHXN_SEL_CTX           = 6,
    NVMTL_PHXN_SEL_SUBMIT        = 7,
    NVMTL_PHXN_SEL_WAITSEQ       = 8,
    NVMTL_PHXN_SEL_BOIMPORTHOST  = 21,
    NVMTL_PHXN_SEL_SURF_GPU_MARK = 22,
    NVMTL_PHXN_SEL_SURF_SHARE    = 23,
    NVMTL_PHXN_SEL_TOPOLOGY      = 30
};

/* Pointer-width-robust N48N wire structs (sizes/layouts match PhxNativeABI.h). */
typedef struct {
    uint64_t bo_size;
    uint64_t alignment;
    uint64_t domains;
    uint64_t domain_flags;
} nvmtl_phxn_gem_create_in;

typedef struct {
    uint32_t handle;
    uint32_t _pad;
    uint32_t operation;
    uint32_t flags;
    uint64_t va_address;
    uint64_t offset_in_bo;
    uint64_t map_size;
    uint64_t vm_timeline_point;
    uint32_t vm_timeline_syncobj_out;
    uint32_t num_syncobj_handles;
    uint64_t input_fence_syncobj_handles;
} nvmtl_phxn_gem_va;

typedef struct {
    uint32_t op;
    uint32_t flags;
    uint32_t ctx_id;
    int32_t  priority;
} nvmtl_phxn_ctx;

typedef struct {
    uint32_t _pad;
    uint32_t flags;
    uint64_t va_start;
    uint32_t ib_bytes;
    uint32_t ip_type;
    uint32_t ip_instance;
    uint32_t ring;
} nvmtl_phxn_cs_ib;

typedef struct {
    uint32_t abi;
    uint32_t ctx_id;
    uint32_t num_ibs;
    uint32_t flags;
    uint32_t fence_handle;
    uint32_t fence_offset;
    uint64_t reserved;
} nvmtl_phxn_cs_in;

typedef struct {
    uint32_t abi_version;
    uint32_t kext_build;
    uint32_t flags;
    uint32_t vmid;
    uint32_t gb_addr_config;
    uint32_t gc_version;
    uint32_t ring_size_dw;
    uint32_t max_ibs;
    uint64_t vram_vis_total;
    uint64_t vram_vis_free;
    uint64_t vram_hi_total;
    uint64_t vram_hi_free;
    uint64_t gtt_cap;
    uint64_t gtt_used;
    uint64_t gtt_max_bo;
    uint64_t pt_cap;
    uint64_t pt_used;
    uint64_t seq_emitted;
    uint64_t seq_retired;
    uint64_t va_low_first;
    uint64_t va_low_last;
    uint64_t va_high_first;
    uint64_t va_high_last;
    uint32_t max_bos;
    uint32_t fence_slots;
    uint32_t reserved[8];
} nvmtl_phxn_info;

#if defined(__cplusplus)
#define NVMTL_NATIVE_ABI_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define NVMTL_NATIVE_ABI_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

NVMTL_NATIVE_ABI_ASSERT(sizeof(nvmtl_phxn_gem_create_in) == 32, "phxn_gem_create_in must be 32 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(nvmtl_phxn_gem_va) == 64, "phxn_gem_va must be 64 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(nvmtl_phxn_ctx) == 16, "phxn_ctx must be 16 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(nvmtl_phxn_cs_ib) == 32, "phxn_cs_ib must be 32 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(nvmtl_phxn_cs_in) == 32, "phxn_cs_in must be 32 B");
NVMTL_NATIVE_ABI_ASSERT(sizeof(nvmtl_phxn_info) == 192, "phxn_info must be 192 B");

/* Optional direct PhxBringup descriptor: ABI identity + kernel-reported limits/budgets + direct ops shim. */
typedef struct {
    uint32_t uc_type;             /* must be NVMTL_PHXN_UC_TYPE ('N48N') */
    uint32_t abi_version;         /* must be NVMTL_PHXN_ABI_VERSION (1) */
    uint32_t abi_minor;           /* must be >= NVMTL_PHXN_ABI_MINOR (12) */
    uint32_t kext_build;          /* must be NVMTL_PHXN_KEXT_BUILD (36) */
    uint32_t vmid;                /* NVMTL_PHXN_VMID (8) */
    uint32_t cu_count;            /* 12 for GFX1103 */
    uint32_t supports_wave32;
    uint32_t supports_wave64;
    uint32_t max_ib_dwords;
    uint32_t max_bos;
    uint32_t fence_slots;
    uint32_t ring_size_dwords;
    uint32_t max_doorbell_slots;
    uint64_t vram_bytes;
    uint64_t vram_visible_bytes;
    uint64_t gtt_bytes;
    uint64_t wired_budget_bytes;
    uint64_t va_low_first;
    uint64_t va_low_last;
    uint64_t va_high_first;
    uint64_t va_high_last;
    nvmtl_native_transport_ops ops; /* direct N48N shim; validated by config_from_phxbringup() */
} nvmtl_phxbringup_transport_desc;

/* Populate the ABI/capability fields of `out_desc` from a mirrored N48N QUERYINFO snapshot. Leaves `out_desc->ops`
 * zeroed so the host binds its direct shim (BOCREATE/GEMVA/BOFREE/SUBMIT/WAITSEQ/SURF_SHARE) afterward. */
nvmtl_native_status nvmtl_phxbringup_desc_from_info(nvmtl_phxbringup_transport_desc *out_desc,
                                                    const nvmtl_phxn_info *info,
                                                    uint32_t cu_count, uint32_t supports_wave32,
                                                    uint32_t supports_wave64);

/* Validate N48N ABI identity (uc_type/abi_version/abi_minor/kext_build/vmid) and limits, and translate the
 * descriptor into a validated nvmtl_native_device_caps snapshot. Fail-closed on drift. */
nvmtl_native_status nvmtl_phxbringup_desc_to_caps(const nvmtl_phxbringup_transport_desc *desc,
                                                  nvmtl_native_device_caps *out_caps);

/* Build a device config from the descriptor: validates caps and that all 8 transport ops are bound. */
nvmtl_native_status nvmtl_native_device_config_from_phxbringup(
    const nvmtl_phxbringup_transport_desc *desc,
    nvmtl_native_device_config *out_cfg);

/* ---- Deterministic in-memory mock transport (offline testing only) --------------------------------------------- */

#define NVMTL_NATIVE_MOCK_MAX_BOS     512u
#define NVMTL_NATIVE_MOCK_LOG_CAP     1024u
#define NVMTL_NATIVE_MOCK_VA_BASE     0x0000000100000000ull /* 4 GiB low canonical window */
#define NVMTL_NATIVE_MOCK_VA_STRIDE   0x0000000000010000ull /* 64 KiB */

typedef struct {
    uint32_t handle;
    uint32_t surface_id;
    uint32_t flags;
    int      live;
    uint64_t size;
    uint64_t gpu_va;
    void    *cpu_ptr;
} nvmtl_native_mock_bo;

typedef struct {
    uint64_t submit_id;
    nvmtl_native_queue_kind queue_kind;
    uint64_t ib_va;
    uint32_t ib_dwords;
    uint64_t fence_va;
    uint64_t fence_seq;
} nvmtl_native_mock_submit;

typedef struct nvmtl_native_mock_transport {
    nvmtl_native_device_caps caps;

    /* Fault injection knobs (0 = healthy). */
    int fail_caps;
    int fail_bo_alloc;
    int fail_bo_free;
    int fail_import;
    int fail_submit;
    int fail_query;
    int fail_wait;
    int fail_reset;
    int override_next_va;
    uint64_t next_alloc_va;

    /* Completion behavior. Default: explicit manual completion via nvmtl_native_mock_complete_up_to().
     * auto_complete=1 retires immediately on submit; wait_completes_pending=1 lets wait_fence complete a pending
     * target (simulating forward GPU progress during a dependency wait). */
    int auto_complete;
    int wait_completes_pending;

    /* Deterministic bookkeeping. */
    uint64_t next_va, next_high_va;
    uint64_t next_submit_id;
    uint64_t total_bo_allocs;
    uint64_t total_bo_frees;
    uint64_t total_imports;
    uint64_t total_submits;
    uint64_t bo_free_calls;

    uint64_t current_fence_seq[NVMTL_NATIVE_QUEUE_COUNT];
    uint64_t completed_seq[NVMTL_NATIVE_QUEUE_COUNT];
    uint64_t queue_fence_va[NVMTL_NATIVE_QUEUE_COUNT];
    int      queue_fence_registered[NVMTL_NATIVE_QUEUE_COUNT];

    uint64_t reset_calls;
    uint64_t reset_queue_count[NVMTL_NATIVE_QUEUE_COUNT];
    nvmtl_native_queue_kind last_reset_queue;
    uint32_t last_reset_reason;

    nvmtl_native_mock_bo bos[NVMTL_NATIVE_MOCK_MAX_BOS];
    uint32_t live_bos;

    nvmtl_native_mock_submit submit_log[NVMTL_NATIVE_MOCK_LOG_CAP];
    uint64_t submit_log_base; /* monotonic index of submit_log[0] */
} nvmtl_native_mock_transport;

void nvmtl_native_mock_init(nvmtl_native_mock_transport *m);
/* Frees any CPU mappings still live in the mock (normally none after device destroy) and clears state. */
void nvmtl_native_mock_cleanup(nvmtl_native_mock_transport *m);
nvmtl_native_transport_ops nvmtl_native_mock_ops(nvmtl_native_mock_transport *m);

/* Deterministically complete all submissions on queue_kind with sequence <= seq. Never advances backwards. */
nvmtl_native_status nvmtl_native_mock_complete_up_to(nvmtl_native_mock_transport *m,
                                                     nvmtl_native_queue_kind queue_kind,
                                                     uint64_t seq);
/* Accessors for the bounded submit log: nth submit (0-based monotonic index) or NULL if evicted/invalid. */
const nvmtl_native_mock_submit *nvmtl_native_mock_submit_nth(const nvmtl_native_mock_transport *m,
                                                             uint64_t nth);
const nvmtl_native_mock_bo *nvmtl_native_mock_find_bo_va(const nvmtl_native_mock_transport *m,
                                                         uint64_t gpu_va);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_DEVICE_H */
