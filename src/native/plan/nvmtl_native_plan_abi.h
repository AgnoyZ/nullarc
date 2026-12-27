/*
 * NullArc - 3F native unified command plan: shared C ABI boundary types for
 * the 3D (queues), 3E (resources), 3F (immutable plans) and 3G (completion and
 * notification) layers.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Pure C11 value types only. This header defines the versioned opaque handle,
 * submission identity and typed callback tables that cross the native layer
 * boundary. It contains no pointer to GPU memory, no raw address field and no
 * dependency on AIR/PM4 emitters, graphics drivers or external runtimes.
 */
#ifndef NVMTL_NATIVE_PLAN_ABI_H
#define NVMTL_NATIVE_PLAN_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_NATIVE_PLAN_ABI_VERSION 1u

/* ---- Opaque resource handle (owned by 3E) -------------------------------
 * A resource is referenced only by a non-zero opaque uint64_t carrying a
 * non-zero generation. Layout: bits 63..32 = generation, bits 31..0 = slot.
 * Both fields must be non-zero, so handle 0, slot 0 and generation 0 are all
 * invalid. 3E allocates slots and generations; 3F stores handles by value and
 * never stores a raw pointer or backing address. */
typedef uint64_t nvmtl_native_resource_handle_t;

#define NVMTL_NATIVE_RESOURCE_GENERATION_SHIFT 32u
#define NVMTL_NATIVE_RESOURCE_SLOT_MASK        0xFFFFFFFFull

static inline nvmtl_native_resource_handle_t
nvmtl_native_resource_handle_make(uint32_t slot, uint32_t generation)
{
    return ((uint64_t)generation << NVMTL_NATIVE_RESOURCE_GENERATION_SHIFT) |
           (uint64_t)slot;
}

static inline uint32_t nvmtl_native_resource_handle_slot(
    nvmtl_native_resource_handle_t handle)
{
    return (uint32_t)(handle & NVMTL_NATIVE_RESOURCE_SLOT_MASK);
}

static inline uint32_t nvmtl_native_resource_handle_generation(
    nvmtl_native_resource_handle_t handle)
{
    return (uint32_t)(handle >> NVMTL_NATIVE_RESOURCE_GENERATION_SHIFT);
}

static inline int nvmtl_native_resource_handle_valid(
    nvmtl_native_resource_handle_t handle)
{
    return handle != 0u &&
           nvmtl_native_resource_handle_slot(handle) != 0u &&
           nvmtl_native_resource_handle_generation(handle) != 0u;
}

/* Resource kinds used by the 3E query contract. */
#define NVMTL_NATIVE_RESOURCE_KIND_UNKNOWN       0u
#define NVMTL_NATIVE_RESOURCE_KIND_BUFFER        1u
#define NVMTL_NATIVE_RESOURCE_KIND_TEXTURE       2u
#define NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET 3u

/* ---- Submission identity (owned by 3D) ----------------------------------
 * Every submission is located by a non-zero queue identifier and a non-zero
 * sequence number that increases strictly within that queue. */
typedef struct {
    uint64_t queue_id; /* non-zero */
    uint64_t sequence; /* non-zero, strictly increasing within queue_id */
} nvmtl_native_submission_t;

/* ---- 3E resource layer callback ----------------------------------------- */
typedef struct {
    uint32_t abi_version; /* 3E sets NVMTL_NATIVE_PLAN_ABI_VERSION */
    uint32_t live;        /* 1 iff handle is live for the queried generation */
    uint32_t kind;        /* NVMTL_NATIVE_RESOURCE_KIND_* */
    uint32_t reserved;    /* must be zero */
    nvmtl_native_resource_handle_t handle; /* must echo the queried handle */
    uint64_t length;      /* current extent in bytes */
} nvmtl_native_resource_info_t;

typedef struct nvmtl_native_resource_ops {
    uint32_t abi_version; /* NVMTL_NATIVE_PLAN_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_native_resource_ops_t) */
    void *ctx;            /* opaque 3E context (may be NULL) */
    /* Query liveness/generation/extent for one handle. Returns 0 on success.
     * A non-zero return, live == 0, mismatched handle/generation identity or
     * a short extent rejects the plan fail-closed. */
    int (*query)(void *ctx, nvmtl_native_resource_handle_t handle,
                 nvmtl_native_resource_info_t *out_info);
    uint32_t reserved[4]; /* must be zero for ABI v1 */
} nvmtl_native_resource_ops_t;

/* ---- 3G completion/notification layer callback -------------------------- */
typedef struct {
    uint64_t queue_id;    /* echoes submission queue_id (non-zero) */
    uint64_t sequence;    /* echoes submission sequence (non-zero) */
    uint64_t plan_digest; /* canonical digest of the submitted immutable plan */
    int32_t status;       /* 0 = completed; non-zero = failure/cancel */
    uint32_t reserved;    /* must be zero */
} nvmtl_native_completion_t;

typedef struct nvmtl_native_completion_ops {
    uint32_t abi_version; /* NVMTL_NATIVE_PLAN_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_native_completion_ops_t) */
    void *ctx;            /* opaque 3G context (may be NULL) */
    /* Completion notification invoked by 3G/3D exactly once per successfully
     * submitted plan. 3F never fabricates a completion. Returns 0 on success. */
    int (*notify)(void *ctx, const nvmtl_native_completion_t *completion);
    uint32_t reserved[4]; /* must be zero for ABI v1 */
} nvmtl_native_completion_ops_t;

/* ---- 3D queue layer callbacks ------------------------------------------- */
struct nvmtl_native_plan;
typedef struct nvmtl_native_plan nvmtl_native_plan_t;

typedef struct nvmtl_native_queue_ops {
    uint32_t abi_version; /* NVMTL_NATIVE_PLAN_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_native_queue_ops_t) */
    void *ctx;            /* opaque 3D context (may be NULL) */
    /* Atomically enqueue the complete immutable plan on queue_id (non-zero).
     * The callback must either accept the whole plan and write a non-zero,
     * strictly increasing in-queue sequence into *out_submission (echoing
     * queue_id), or return non-zero with no partial enqueue. On success the
     * provided completion sink is the 3G contract for the eventual completion
     * of this submission. */
    int (*submit)(void *ctx, uint64_t queue_id, const nvmtl_native_plan_t *plan,
                  const nvmtl_native_completion_ops_t *completion,
                  nvmtl_native_submission_t *out_submission);
    /* Optional (NULL allowed): return the most recent sequence assigned on
     * queue_id through *out_last (0 when the queue is empty). Returns 0 on
     * success. When provided, 3F checks strict in-queue sequence increase. */
    int (*last_sequence)(void *ctx, uint64_t queue_id, uint64_t *out_last);
    uint32_t reserved[4]; /* must be zero for ABI v1 */
} nvmtl_native_queue_ops_t;

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_PLAN_ABI_H */
