/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * nullarc_native_resources.h - Native 3E independent resource management:
 * Buffer, Texture and Heap ownership, generation-tagged handles, reference
 * leases and in-flight submission retirement (C ABI v1).
 *
 * Pure C11, standard C headers plus the existing BO/GPUVA and GPUVM heap
 * contract headers only. Zero Vulkan, RADV, Turnip, metal2vulkan, LLVM,
 * IOKit, Metal framework, Objective-C or dynamic-loader dependencies.
 *
 * Boundary contract shared with the adjacent native layers:
 *   - 3D owns queues. A submission is addressed by a non-zero uint64_t
 *     queue_id plus a non-zero per-queue strictly increasing uint64_t seq.
 *   - 3E (this module) owns resources. Resource handles are non-zero
 *     generation-tagged uint64_t values: generation in bits 63..32 (never
 *     zero), slot index in bits 31..0 (see nullarc_native_res_handle_make()).
 *     This encoding is byte-for-byte identical to the 3G
 *     nullarc_native_resource_handle_make() helper.
 *   - 3F owns immutable plans and holds resources through 3E reference leases
 *     (nullarc_native_res_lease) while a plan is alive.
 *   - 3G owns completion and notification. Its validate_resource /
 *     resource_retire callbacks drive nullarc_native_res_sync_validate_resource()
 *     and nullarc_native_res_retire_submission_resource(); its contiguous
 *     queue watermark drives nullarc_native_res_notify_completion().
 *
 * Ownership / lifetime:
 *   - create/import returns a resource with user_refs == 1. nullarc_native_res_release()
 *     drops one user reference. When user_refs, lease_count and in_flight_count
 *     are all zero the resource is physically reclaimed (BO unref'd, heap
 *     sub-allocation freed, imported IOSurface release callback invoked) and
 *     its slot generation is bumped so the old handle fails STALE.
 *   - A resource with user_refs == 0 that still has leases or in-flight
 *     submissions is CLOSING: it remains queryable and can still be used by
 *     an existing lease, but new user retain/lease operations are rejected
 *     until it is reclaimed. Handles remain valid until physical reclaim.
 *   - Hardware memory is never allocated here: BOs use the existing
 *     nvmtl_native_device BO/GPUVA interface through the typed device_ops
 *     table; heap sub-allocation and aliasing reuse the existing nvmtl_heap
 *     GPUVM sub-allocator ([nvmtl_native_heap.h]) through the real adapter
 *     nullarc_native_res_device_ops_native_device().
 *
 * Caller-serialized (no internal locks), fail-closed on invalid arguments,
 * overflow, out-of-bounds ranges, stale handles, aliasing conflicts and
 * non-monotonic submission/completion sequences.
 */
#ifndef NULLARC_NATIVE_RESOURCES_H
#define NULLARC_NATIVE_RESOURCES_H

#include <stddef.h>
#include <stdint.h>

#include "../../nmplugin/nvmtl_native_device.h"
#include "../../nmplugin/nvmtl_native_heap.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- ABI / limits ---------------------------------------------------------------------------------------------- */

#define NULLARC_NATIVE_RES_ABI_VERSION              1u

#define NULLARC_NATIVE_RES_DEFAULT_MAX_RESOURCES    1024u
#define NULLARC_NATIVE_RES_MAX_RESOURCES            16384u
#define NULLARC_NATIVE_RES_DEFAULT_MAX_LEASES       2048u
#define NULLARC_NATIVE_RES_MAX_LEASES               65536u
#define NULLARC_NATIVE_RES_DEFAULT_MAX_USAGES       4096u
#define NULLARC_NATIVE_RES_MAX_USAGES               65536u
#define NULLARC_NATIVE_RES_DEFAULT_MAX_QUEUES       64u
#define NULLARC_NATIVE_RES_MAX_QUEUES               1024u

#define NULLARC_NATIVE_RES_PAGE_SIZE                4096ull
#define NULLARC_NATIVE_RES_MAX_BO_BYTES             NVMTL_NATIVE_MAX_BO_BYTES
#define NULLARC_NATIVE_RES_HEAP_GRANULE             256ull
#define NULLARC_NATIVE_RES_HEAP_MIN_ALIGN           NVMTL_HEAP_MIN_ALIGN
#define NULLARC_NATIVE_RES_HEAP_MAX_ALIGN           NVMTL_HEAP_MAX_ALIGN
#define NULLARC_NATIVE_RES_TEXTURE_ROW_ALIGN        256u
#define NULLARC_NATIVE_RES_TEXTURE_MAX_DIM          16384u
#define NULLARC_NATIVE_RES_TEXTURE_MAX_DEPTH        2048u
#define NULLARC_NATIVE_RES_TEXTURE_MAX_LAYERS       2048u
#define NULLARC_NATIVE_RES_TEXTURE_MAX_MIPS         16u
#define NULLARC_NATIVE_RES_MAX_MIPS                 NULLARC_NATIVE_RES_TEXTURE_MAX_MIPS

#define NULLARC_NATIVE_RES_HANDLE_INDEX_MASK        0xFFFFFFFFu

typedef uint64_t nullarc_native_res_handle;
typedef uint64_t nullarc_native_res_lease;

/* ---- Status codes (negative errno-compatible values; shared values match nvmtl_native_status) ----------------- */

typedef enum {
    NULLARC_NATIVE_RES_OK                  = 0,
    NULLARC_NATIVE_RES_ERR_INVALID         = -22, /* -EINVAL: malformed argument/descriptor/state */
    NULLARC_NATIVE_RES_ERR_NOMEM           = -12, /* -ENOMEM: host allocation, BO budget or table memory */
    NULLARC_NATIVE_RES_ERR_BUSY            = -16, /* -EBUSY: heap range deferred or retryable state */
    NULLARC_NATIVE_RES_ERR_OOB             = -34, /* -ERANGE: offset/size/coordinate outside resource */
    NULLARC_NATIVE_RES_ERR_OVERFLOW        = -84, /* -EOVERFLOW: arithmetic/size/sequence overflow */
    NULLARC_NATIVE_RES_ERR_STALE           = -70, /* -ESTALE: unknown, reclaimed or generation-stale handle */
    NULLARC_NATIVE_RES_ERR_ALIAS           = -17, /* -EEXIST: aliasing/overlap/hazard conflict */
    NULLARC_NATIVE_RES_ERR_ORDER           = -33, /* -EDOM: non-monotonic queue sequence/completion */
    NULLARC_NATIVE_RES_ERR_CAPACITY        = -28, /* -ENOSPC: fixed table capacity exhausted */
    NULLARC_NATIVE_RES_ERR_UNSUPPORTED     = -45, /* -ENOTSUP: unsupported feature/callback unavailable */
    NULLARC_NATIVE_RES_ERR_DEVICE_LOST     = -19, /* -ENODEV: device/BO provider quarantined */
    NULLARC_NATIVE_RES_ERR_TRANSPORT       = -5,  /* -EIO: BO/GPUVA provider failure */
    NULLARC_NATIVE_RES_ERR_SURFACE         = -71  /* IOSurface retain callback refused the import */
} nullarc_native_res_status;

const char *nullarc_native_res_status_name(nullarc_native_res_status status);
uint32_t nullarc_native_res_abi_version(void);

/* ---- Handle helpers (identical encoding to 3G resource handles) ------------------------------------------------- */

/* make(index, generation): returns 0 when generation == 0; otherwise (generation << 32) | index. */
nullarc_native_res_handle nullarc_native_res_handle_make(uint32_t index, uint32_t generation);
uint32_t nullarc_native_res_handle_index(nullarc_native_res_handle handle);
uint32_t nullarc_native_res_handle_generation(nullarc_native_res_handle handle);
/* 1 when handle is non-zero and has a non-zero generation; does not prove a live slot. */
int nullarc_native_res_handle_is_valid(nullarc_native_res_handle handle);

/* ---- Kinds / states / reclaim / terminal parity ----------------------------------------------------------------- */

typedef enum {
    NULLARC_NATIVE_RES_KIND_BUFFER  = 1,
    NULLARC_NATIVE_RES_KIND_TEXTURE = 2,
    NULLARC_NATIVE_RES_KIND_HEAP    = 3
} nullarc_native_res_kind;

typedef enum {
    NULLARC_NATIVE_RES_STATE_FREE    = 0,
    NULLARC_NATIVE_RES_STATE_LIVE    = 1, /* user_refs > 0 */
    NULLARC_NATIVE_RES_STATE_CLOSING = 2  /* user_refs == 0, retained by leases/in-flight/children */
} nullarc_native_res_state;

typedef enum {
    NULLARC_NATIVE_RES_RECLAIM_IMMEDIATE = 0, /* released with no in-flight/lease/deferred work */
    NULLARC_NATIVE_RES_RECLAIM_DEFERRED  = 1, /* reclaimed on completion / deferred heap retirement */
    NULLARC_NATIVE_RES_RECLAIM_DESTROY   = 2  /* manager teardown */
} nullarc_native_res_reclaim_kind;

/* Numeric values match the 3G nullarc_native_submission_state terminal states. */
typedef enum {
    NULLARC_NATIVE_RES_TERMINAL_SUCCESS     = 3,
    NULLARC_NATIVE_RES_TERMINAL_UNSUBMITTED = 4,
    NULLARC_NATIVE_RES_TERMINAL_TERMINATED  = 5
} nullarc_native_res_terminal_state;

/* Numeric values match the 3G nullarc_native_reason values plus 8 for local owner release. */
typedef enum {
    NULLARC_NATIVE_RES_REASON_NONE           = 0,
    NULLARC_NATIVE_RES_REASON_SUBMIT_REFUSED = 1,
    NULLARC_NATIVE_RES_REASON_TIMEOUT        = 2,
    NULLARC_NATIVE_RES_REASON_GPU_ERROR      = 3,
    NULLARC_NATIVE_RES_REASON_DEVICE_LOST    = 4,
    NULLARC_NATIVE_RES_REASON_ABORTED        = 5,
    NULLARC_NATIVE_RES_REASON_QUEUE_DESTROYED = 6,
    NULLARC_NATIVE_RES_REASON_SHUTDOWN       = 7,
    NULLARC_NATIVE_RES_REASON_OWNER          = 8
} nullarc_native_res_terminal_reason;

const char *nullarc_native_res_kind_name(nullarc_native_res_kind kind);
const char *nullarc_native_res_state_name(nullarc_native_res_state state);

/* ---- Typed callbacks to adjacent layers ------------------------------------------------------------------------ */

/* BO and GPUVA provider. Every callback is required except none; a NULL entry fails manager_create.
 * Signatures match the existing nvmtl_native_device level; bind nullarc_native_res_device_ops_native_device()
 * to reuse nvmtl_native_device_bo_alloc/import_iosurface/unref/pin/unpin and nvmtl_native_va_validate_range. */
typedef struct {
    void *ctx;
    nvmtl_native_status (*bo_alloc)(void *ctx, uint64_t size, uint64_t align, uint32_t flags,
                                    uint64_t *out_handle, nvmtl_native_bo_info *out_info);
    nvmtl_native_status (*bo_import_iosurface)(void *ctx, uint32_t surface_id, uint64_t size,
                                               uint64_t align, uint32_t flags,
                                               uint64_t *out_handle, nvmtl_native_bo_info *out_info);
    nvmtl_native_status (*bo_unref)(void *ctx, uint64_t handle);
    nvmtl_native_status (*bo_pin)(void *ctx, uint64_t handle);
    nvmtl_native_status (*bo_unpin)(void *ctx, uint64_t handle);
    nvmtl_native_status (*va_validate)(void *ctx, uint64_t va, uint64_t size, uint64_t alignment);
} nullarc_native_res_device_ops;

/* Real adapter over the existing pure-C device/GPUVA module
 * (src/nmplugin/nvmtl_native_device.h/.c). The device stays caller-owned. */
nullarc_native_res_device_ops nullarc_native_res_device_ops_native_device(nvmtl_native_device *device);

/* IOSurface ownership boundary callbacks (optional; both must be NULL or both non-NULL).
 * retain() is called once only after the imported BO has been installed; release() is called
 * exactly once after that BO has been successfully unref'd (i.e. no driver-side reference can
 * touch the surface pages anymore). Neither callback is invoked when import fails. */
typedef struct {
    void *ctx;
    int  (*retain)(void *ctx, uint32_t surface_id, uint32_t plane);
    void (*release)(void *ctx, uint32_t surface_id, uint32_t plane);
} nullarc_native_res_iosurface_ops;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nullarc_native_res_handle handle; /* handle invalidated by this reclaim */
    nullarc_native_res_kind kind;
    nullarc_native_res_reclaim_kind reclaim_kind;
    uint32_t terminal_state;
    uint64_t queue_id;  /* completion queue or heap owner queue, 0 for immediate release */
    uint64_t seq;       /* completion/fence sequence, 0 for immediate release */
    uint32_t terminal_reason;
    uint32_t reserved;
} nullarc_native_res_reclaim_event;

typedef void (*nullarc_native_res_reclaim_fn)(void *ctx, const nullarc_native_res_reclaim_event *event);

typedef struct {
    void *ctx;
    nullarc_native_res_reclaim_fn on_reclaimed; /* optional typed notification to 3G/3D/3F */
} nullarc_native_res_notify_ops;

typedef struct {
    uint32_t abi_version;            /* must be NULLARC_NATIVE_RES_ABI_VERSION */
    uint32_t struct_size;            /* must be sizeof(nullarc_native_res_config) */
    uint32_t max_resources;          /* 0 -> default; 1..MAX_RESOURCES */
    uint32_t max_leases;             /* 0 -> default; 1..MAX_LEASES */
    uint32_t max_usage_entries;      /* 0 -> default; 1..MAX_USAGES */
    uint32_t max_queues;             /* 0 -> default; 1..MAX_QUEUES */
    uint32_t flags;                  /* must be 0 */
    uint32_t reserved;               /* must be 0 */
    nullarc_native_res_device_ops device;
    nullarc_native_res_iosurface_ops iosurface;
    nullarc_native_res_notify_ops notify;
} nullarc_native_res_config;

typedef struct nullarc_native_res_manager nullarc_native_res_manager;

void nullarc_native_res_config_init(nullarc_native_res_config *config,
                                    nullarc_native_res_device_ops device);
nullarc_native_res_status nullarc_native_res_manager_create(const nullarc_native_res_config *config,
                                                          nullarc_native_res_manager **out_manager);
/* Deterministically reclaims every still-live resource, unpins all outstanding submission
 * references, releases imported surfaces and destroys the manager. Safe on NULL. */
void nullarc_native_res_manager_destroy(nullarc_native_res_manager *manager);

/* ---- Descriptors ----------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t size;       /* logical byte length (> 0, <= MAX_BO_BYTES) */
    uint64_t alignment;  /* 0 -> 4096 (65536 with TILED); power of two >= 4096 */
    uint32_t flags;      /* NVMTL_NATIVE_BO_CPU_MAPPED | TILED | VRAM; IOSURFACE/RING rejected */
    uint32_t reserved;   /* must be 0 */
} nullarc_native_res_buffer_desc;

/* Heap sub-allocation descriptors use the same struct: alignment 0 -> 256 (65536 with TILED),
 * must be power of two in [256, 65536]; only NVMTL_NATIVE_BO_TILED is accepted in flags. */

typedef enum {
    NULLARC_NATIVE_RES_FMT_R8_UNORM      = 1,
    NULLARC_NATIVE_RES_FMT_RG8_UNORM     = 2,
    NULLARC_NATIVE_RES_FMT_RGBA8_UNORM   = 3,
    NULLARC_NATIVE_RES_FMT_BGRA8_UNORM   = 4,
    NULLARC_NATIVE_RES_FMT_R16_UNORM     = 5,
    NULLARC_NATIVE_RES_FMT_R32_FLOAT     = 6,
    NULLARC_NATIVE_RES_FMT_RGBA16_FLOAT  = 7,
    NULLARC_NATIVE_RES_FMT_RGBA32_FLOAT  = 8,
    NULLARC_NATIVE_RES_FMT_D16_UNORM     = 9,
    NULLARC_NATIVE_RES_FMT_D32_FLOAT     = 10
} nullarc_native_res_pixel_format;

typedef struct {
    uint32_t bytes_per_texel;
    uint32_t is_depth;
    const char *name;
} nullarc_native_res_pixel_format_info;

nullarc_native_res_status nullarc_native_res_pixel_format_query(uint32_t pixel_format,
                                                              nullarc_native_res_pixel_format_info *out_info);

typedef struct {
    uint32_t width;        /* 1..16384 */
    uint32_t height;       /* 1..16384 */
    uint32_t depth;        /* 0 -> 1; 1..2048 */
    uint32_t array_layers; /* 0 -> 1; 1..2048 */
    uint32_t mip_levels;   /* 0 -> 1; 1..16 and <= floor(log2(max(width,height)))+1 */
    uint32_t pixel_format; /* nullarc_native_res_pixel_format */
    uint32_t flags;        /* standalone: CPU_MAPPED | TILED | VRAM; heap: TILED only */
    uint32_t reserved;     /* must be 0 */
    uint64_t alignment;    /* standalone 0 -> 4096; heap 0 -> 256; TILED requires >= 65536 */
} nullarc_native_res_texture_desc;

typedef struct {
    uint64_t size_bytes;     /* > 0, multiple of 256, <= MAX_BO_BYTES */
    uint64_t alignment;      /* 0 -> 4096; power of two >= 4096 */
    uint64_t owner_queue_id; /* non-zero queue id whose completion watermark retires deferred heap frees */
    nvmtl_heap_type type;    /* AUTOMATIC or PLACEMENT */
    uint32_t flags;          /* NVMTL_NATIVE_BO_CPU_MAPPED | TILED | VRAM */
    uint32_t reserved;       /* must be 0 */
} nullarc_native_res_heap_desc;

typedef struct {
    uint32_t surface_id; /* non-zero IOSurface ID */
    uint32_t plane;      /* must be 0 (SurfaceShare v1 plane-0 contract) */
    uint64_t size;       /* logical byte length (> 0, <= MAX_BO_BYTES) */
    uint64_t alignment;  /* 0 -> 4096; power of two >= 4096 */
    uint32_t flags;      /* TILED | VRAM; CPU_MAPPED/IOSURFACE/RING rejected */
    uint32_t reserved;   /* must be 0 */
} nullarc_native_res_iosurface_desc;

/* ---- Resource creation / import -------------------------------------------------------------------------------- */

nullarc_native_res_status nullarc_native_res_buffer_create(nullarc_native_res_manager *manager,
                                                         const nullarc_native_res_buffer_desc *desc,
                                                         nullarc_native_res_handle *out_handle);

/* Zero-copy imported IOSurface plane. Requires iosurface.retain/release callbacks. No CPU mapping. */
nullarc_native_res_status nullarc_native_res_buffer_import_iosurface(
    nullarc_native_res_manager *manager,
    const nullarc_native_res_iosurface_desc *desc,
    nullarc_native_res_handle *out_handle);

nullarc_native_res_status nullarc_native_res_texture_create(nullarc_native_res_manager *manager,
                                                          const nullarc_native_res_texture_desc *desc,
                                                          nullarc_native_res_handle *out_handle);

/* Imported IOSurface-backed linear texture. TILED is rejected (SurfaceShare v1 linear contract). */
nullarc_native_res_status nullarc_native_res_texture_import_iosurface(
    nullarc_native_res_manager *manager,
    const nullarc_native_res_texture_desc *desc,
    uint32_t surface_id, uint32_t plane,
    nullarc_native_res_handle *out_handle);

nullarc_native_res_status nullarc_native_res_heap_create(nullarc_native_res_manager *manager,
                                                       const nullarc_native_res_heap_desc *desc,
                                                       nullarc_native_res_handle *out_handle);

nullarc_native_res_status nullarc_native_res_heap_alloc_buffer(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap,
    const nullarc_native_res_buffer_desc *desc, nvmtl_heap_hazard_mode hazard,
    nullarc_native_res_handle *out_handle);
nullarc_native_res_status nullarc_native_res_heap_place_buffer(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap, uint64_t offset,
    const nullarc_native_res_buffer_desc *desc, nvmtl_heap_hazard_mode hazard,
    nullarc_native_res_handle *out_handle);
nullarc_native_res_status nullarc_native_res_heap_alloc_texture(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap,
    const nullarc_native_res_texture_desc *desc, nvmtl_heap_hazard_mode hazard,
    nullarc_native_res_handle *out_handle);
nullarc_native_res_status nullarc_native_res_heap_place_texture(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap, uint64_t offset,
    const nullarc_native_res_texture_desc *desc, nvmtl_heap_hazard_mode hazard,
    nullarc_native_res_handle *out_handle);

/* Mark a live heap sub-allocation as aliasable (models MTLResource makeAliasable). */
nullarc_native_res_status nullarc_native_res_heap_make_aliasable(
    nullarc_native_res_manager *manager, nullarc_native_res_handle resource);

/* ---- Ownership, leases, validation and queries ----------------------------------------------------------------- */

nullarc_native_res_status nullarc_native_res_retain(nullarc_native_res_manager *manager,
                                                  nullarc_native_res_handle handle);
nullarc_native_res_status nullarc_native_res_release(nullarc_native_res_manager *manager,
                                                   nullarc_native_res_handle handle);
/* OK when handle matches a live or closing slot (usable for submission); STALE otherwise. */
nullarc_native_res_status nullarc_native_res_validate(nullarc_native_res_manager *manager,
                                                    nullarc_native_res_handle handle);

nullarc_native_res_status nullarc_native_res_lease_acquire(nullarc_native_res_manager *manager,
                                                         nullarc_native_res_handle handle,
                                                         nullarc_native_res_lease *out_lease);
nullarc_native_res_status nullarc_native_res_lease_release(nullarc_native_res_manager *manager,
                                                         nullarc_native_res_lease lease);

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nullarc_native_res_lease lease;
    nullarc_native_res_handle resource;
    nullarc_native_res_kind kind;
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint64_t alignment;
} nullarc_native_res_lease_info;

nullarc_native_res_status nullarc_native_res_lease_describe(nullarc_native_res_manager *manager,
                                                          nullarc_native_res_lease lease,
                                                          nullarc_native_res_lease_info *out_info);

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nullarc_native_res_handle handle;
    nullarc_native_res_kind kind;
    nullarc_native_res_state state;
    uint32_t generation;
    uint32_t flags;
    uint32_t imported;
    uint32_t surface_id;
    uint32_t plane;
    uint32_t heap_type;
    uint32_t hazard;
    uint32_t heap_alloc_id;
    uint32_t tex_width;
    uint32_t tex_height;
    uint32_t tex_depth;
    uint32_t tex_layers;
    uint32_t tex_mips;
    uint32_t tex_pixel_format;
    uint32_t user_refs;
    uint32_t lease_count;
    uint32_t in_flight_count;
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint64_t backing_size;
    uint64_t alignment;
    uint64_t heap_handle;
    uint64_t heap_offset;
    uint64_t owner_queue_id;
    void *cpu_ptr;
} nullarc_native_res_info;

nullarc_native_res_status nullarc_native_res_query(nullarc_native_res_manager *manager,
                                                 nullarc_native_res_handle handle,
                                                 nullarc_native_res_info *out_info);

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nullarc_native_res_handle heap_handle;
    uint32_t state;
    uint32_t heap_type;
    uint32_t flags;
    uint32_t child_count;
    uint64_t backing_bo_handle;
    uint64_t base_va;
    uint64_t total_bytes;
    uint64_t alignment;
    uint64_t owner_queue_id;
    void *cpu_ptr;
    nvmtl_heap_stats stats;
} nullarc_native_res_heap_info;

nullarc_native_res_status nullarc_native_res_heap_query(nullarc_native_res_manager *manager,
                                                      nullarc_native_res_handle heap_handle,
                                                      nullarc_native_res_heap_info *out_info);

/* ---- Byte-range / texture-layout bounds checks ------------------------------------------------------------------ */

typedef struct {
    uint64_t offset;
    uint64_t size;
    uint64_t gpu_va;
} nullarc_native_res_byte_range;

nullarc_native_res_status nullarc_native_res_buffer_validate_range(
    nullarc_native_res_manager *manager, nullarc_native_res_handle buffer_handle,
    uint64_t offset, uint64_t size, nullarc_native_res_byte_range *out_range);

nullarc_native_res_status nullarc_native_res_heap_validate_range(
    nullarc_native_res_manager *manager, nullarc_native_res_handle heap_handle,
    uint64_t offset, uint64_t size, nullarc_native_res_byte_range *out_range);

typedef struct {
    uint64_t offset;     /* byte offset relative to the resource base */
    uint64_t size;       /* bytes in one 2D slice (row_pitch * height) */
    uint64_t row_pitch;
    uint64_t gpu_va;
    uint32_t width;
    uint32_t height;
} nullarc_native_res_texture_subresource_info;

nullarc_native_res_status nullarc_native_res_texture_subresource(
    nullarc_native_res_manager *manager, nullarc_native_res_handle texture_handle,
    uint32_t mip_level, uint32_t array_layer, uint32_t depth_slice,
    nullarc_native_res_texture_subresource_info *out_subresource);

typedef struct {
    uint32_t mip_level;
    uint32_t array_layer;
    uint32_t depth_slice;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t depth; /* must be 1 (single 2D slice region) */
} nullarc_native_res_texture_region;

nullarc_native_res_status nullarc_native_res_texture_validate_region(
    nullarc_native_res_manager *manager, nullarc_native_res_handle texture_handle,
    const nullarc_native_res_texture_region *region,
    nullarc_native_res_byte_range *out_range);

/* ---- Submission references and completion retirement ----------------------------------------------------------- */

/* Bind one resource to an in-flight submission. size == 0 means whole resource and requires offset == 0. */
typedef struct {
    nullarc_native_res_handle handle;
    uint64_t offset;
    uint64_t size;
} nullarc_native_res_binding;

/* Atomically validate, pin and record every binding for submission (queue_id, seq). Zero bindings
 * recordings happen on any failure (pins are rolled back). Sequences must be non-zero, non-decreasing
 * per queue (equal seq is allowed for additional resources of the same submission) and greater than
 * the queue's completed watermark. Heap-backed resources must be used on the heap's owner queue. */
nullarc_native_res_status nullarc_native_res_submission_acquire(
    nullarc_native_res_manager *manager,
    uint64_t queue_id, uint64_t seq,
    const nullarc_native_res_binding *bindings, uint32_t binding_count);

/* Advance the per-queue contiguous completion watermark (3D watermark / 3G queue_progress).
 * Retires every in-flight binding with seq <= completed_seq on that queue, unpins its BO,
 * advances deferred fences of heaps owned by that queue and reclaims eligible resources. */
nullarc_native_res_status nullarc_native_res_notify_completion(
    nullarc_native_res_manager *manager,
    uint64_t queue_id, uint64_t completed_seq);

/* Retire one resource's in-flight binding for (queue_id, seq) at a terminal state
 * (3G resource_retire callback). Terminal states are SUCCESS/UNSUBMITTED/TERMINATED. */
nullarc_native_res_status nullarc_native_res_retire_submission_resource(
    nullarc_native_res_manager *manager,
    nullarc_native_res_handle resource,
    uint64_t queue_id, uint64_t seq,
    uint32_t terminal_state, uint32_t terminal_reason);

/* 3G nullarc_native_sync_ops::validate_resource compatible callback (0 = valid, non-zero = reject). */
int nullarc_native_res_sync_validate_resource(void *ctx, uint64_t resource);

/* ---- Telemetry ------------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t buffers_created;
    uint64_t textures_created;
    uint64_t heaps_created;
    uint64_t heap_suballocs_created;
    uint64_t buffers_reclaimed;
    uint64_t textures_reclaimed;
    uint64_t heaps_reclaimed;
    uint64_t heap_suballocs_reclaimed;
    uint64_t iosurface_imports;
    uint64_t iosurface_releases;
    uint64_t iosurface_release_skipped;
    uint64_t surface_retain_failures;
    uint64_t leases_acquired;
    uint64_t leases_released;
    uint64_t submissions_acquired;
    uint64_t submission_bindings_acquired;
    uint64_t submission_bindings_retired;
    uint64_t submission_retire_calls;
    uint64_t completion_notifications;
    uint64_t completion_duplicates;
    uint64_t reclaim_notifications;
    uint64_t deferred_reclaims;
    uint64_t pins_ok;
    uint64_t pins_failed;
    uint64_t unpins_ok;
    uint64_t unpins_failed;
    uint64_t bo_release_errors;
    uint64_t heap_free_errors;
    uint64_t make_aliasable_ok;
    uint64_t reject_invalid;
    uint64_t reject_nomem;
    uint64_t reject_busy;
    uint64_t reject_oob;
    uint64_t reject_overflow;
    uint64_t reject_stale;
    uint64_t reject_alias;
    uint64_t reject_order;
    uint64_t reject_capacity;
    uint64_t reject_unsupported;
    uint64_t reject_device_lost;
    uint64_t reject_transport;
    uint64_t reject_surface;
    uint32_t active_resources;
    uint32_t active_leases;
    uint32_t active_usages;
    uint32_t active_queues;
    uint32_t active_heaps;
    uint32_t active_imports;
} nullarc_native_res_stats;

void nullarc_native_res_get_stats(const nullarc_native_res_manager *manager,
                                  nullarc_native_res_stats *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* NULLARC_NATIVE_RESOURCES_H */
