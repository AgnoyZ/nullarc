/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_buf_coh.h - P0 zero-copy: the explicit coherence state machine for a Shared MTLBuffer that is
 * backed by two physical copies.
 *
 * THE PROBLEM. A Metal MTLResourceStorageModeShared buffer is CPU-visible and GPU-visible. RADV allocates the
 * VMID A VkBuffer/VkDeviceMemory that graphics, blit and fallback compute use. The native compute path runs in
 * VMID B and cannot name a VMID A address, so the zero-copy path gives such a buffer a persistent VMID B BO
 * (nvmtl_phxn_c_bo_alloc). Its CPU map is the buffer's `contents` pointer, so CPU reads and writes touch the
 * VMID B copy directly and a native compute submission binds it with is_native_backed = 1 and copies nothing.
 *
 * Two copies therefore exist:
 *
 *   A (RADV,   VMID A)  -- nvk_buffer._b.map   -- used by every RADV command buffer
 *   B (native, VMID B)  -- nvmtl_native_buf    -- CPU-visible `contents`, used by native compute
 *
 * THE CONTRACT. CPU access goes to B. Pure native compute streams (the 16-CB async chain and MTLSharedEvent
 * chains) stay entirely in B: zero copies in either direction. A RADV command buffer that touches the buffer is
 * a boundary: before it is submitted the native submissions that still reference the buffer are drained and B is
 * copied to A; after the RADV submission retires A is copied back to B. Both copies are then identical and the
 * CPU-visible B is authoritative again. The state machine below is the whole rule, kept pure C with no locks,
 * allocation or I/O so tests can enumerate every transition.
 *
 * States:
 *
 *   NVMTL_COH_BOTH_CLEAN  A and B are known identical.
 *   NVMTL_COH_NATIVE      B is authoritative (CPU writes or native GPU writes); A may be stale.
 *   NVMTL_COH_RADV        A is authoritative (a RADV submission wrote it); B may be stale.
 *
 * Reference counts:
 *
 *   in_flight_native_refs  number of submitted native command buffers that still bind this buffer. The runtime's
 *                          retirement callback decrements it; a buffer released by the app while this is non-zero
 *                          is freed only when the count reaches zero (no GPU use-after-free).
 *   in_flight_radv_refs    number of RADV submissions that entered a boundary for this buffer. A native submit
 *                          waits for this to reach zero before binding B, and RADV release performs the A -> B
 *                          writeback before clearing it.
 *
 * Cached `contents` pointers. Metal allows an app to keep the pointer returned by -[MTLBuffer contents] for the
 * buffer's lifetime. Because `contents` always points at B (from creation, never moved), CPU writes through a
 * cached pointer can happen without another `contents` call. The state machine therefore treats B as
 * authoritative after any RADV writeback (`NVMTL_COH_NATIVE`): a later RADV boundary copies B -> A even when the
 * app never called `contents` again. That is conservative on a mixed path and costs nothing on a pure native
 * stream, where no RADV boundary exists.
 *
 * Pure C11, no allocation, no locks. tests/test_native_compute_zerocopy.c drives every transition.
 */
#ifndef NVMTL_NATIVE_BUF_COH_H
#define NVMTL_NATIVE_BUF_COH_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The largest Shared buffer that gets a persistent VMID B BO. A larger buffer safely stays on the staged path
 * (host <-> VMID B copies), so a burst of huge allocations cannot pin an unbounded amount of extra GTT memory. */
#define NVMTL_NATIVE_BUF_MAX_BYTES (64ull << 20)

/* P3 opt-in (Item 197 / P10-1): bounded cap for MTLStorageModePrivate buffers admitted to persistent VMID B
 * backing when NVMTL_COMPUTE_P3=1 + NVMTL_COMPUTE_BACKEND=native + NVMTL_COMPUTE_WAVE_SIZE=32 is active. */
#define NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES NVMTL_NATIVE_BUF_MAX_BYTES

typedef enum {
    NVMTL_COH_BOTH_CLEAN = 0,
    NVMTL_COH_NATIVE = 1,
    NVMTL_COH_RADV = 2
} nvmtl_coh_state;

typedef struct nvmtl_buf_coh {
    nvmtl_coh_state state;
    uint32_t in_flight_native_refs;
    uint32_t in_flight_radv_refs;
    int      pending_free;
    /* Wave 18C (Item 273): pre-acquire clean-state tracking for a group of overlapping native/RADV
     * acquires. A group that started from BOTH_CLEAN and released every member with gpu_wrote == 0
     * restores BOTH_CLEAN (a failed native attempt or a read-only RADV pass did not dirty either copy). */
    uint8_t  native_started_clean;
    uint8_t  native_group_wrote;
    uint8_t  radv_started_clean;
    uint8_t  radv_group_wrote;
    uint64_t native_submits;
    uint64_t radv_submits;
    uint64_t sync_in_copies;    /* A -> B copies requested (RADV -> native boundary) */
    uint64_t sync_out_copies;   /* B -> A copies requested (native -> RADV boundary) */
    uint64_t copies_skipped;    /* boundaries that needed no copy because both copies were clean */
    uint64_t overwrite_recoveries; /* Wave 17 W17-NM1: overwrite-aware desync recoveries committed */
} nvmtl_buf_coh;

/* P3 extended buffer eligibility predicate (Item 197 / P10-1):
 *   - Default / non-P3 (`optin_p3 == 0`): strictly identical to P0/P1/P2 (plain Shared <= 64 MiB only).
 *   - Under P3 opt-in (`optin_native == 1 && optin_p3 == 1`): also admits plain, bounded MTLStorageModePrivate
 *     buffers (0 < size <= NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES) with persistent VMID B backing + explicit
 *     coherency tracking. Managed, heap-placed, imported/no-copy, zero-sized, or oversized buffers stay refused. */
static inline int nvmtl_native_buf_eligible_p3(int optin_native, int optin_p3,
                                               int storage_shared, int storage_private,
                                               int plain, uint64_t size)
{
    if (!optin_native || !plain) return 0;
    if (!size || size > NVMTL_NATIVE_BUF_MAX_BYTES) return 0;
    if (storage_shared) return 1;
    if (optin_p3 && storage_private && size <= NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES) return 1;
    return 0;
}

/* Is a buffer allowed onto the persistent VMID B zero-copy path? Everything is opt-in: the default (radv or
 * unset NVMTL_COMPUTE_BACKEND) never calls this with optin_native = 1, so no BO is allocated and no behaviour
 * changes. Only a plain, CPU-mapped Shared buffer at or below NVMTL_NATIVE_BUF_MAX_BYTES qualifies; anything else
 * (Private, Managed, heap-placed, imported/no-copy, oversized) stays on the staged path unless P3 opt-in calls
 * nvmtl_native_buf_eligible_p3(). */
static inline int nvmtl_native_buf_eligible(int optin_native, int storage_shared, int plain, uint64_t size)
{
    return nvmtl_native_buf_eligible_p3(optin_native, 0, storage_shared, 0, plain, size);
}

static inline const char *nvmtl_coh_state_name(nvmtl_coh_state s)
{
    switch (s) {
    case NVMTL_COH_BOTH_CLEAN: return "BOTH_CLEAN";
    case NVMTL_COH_NATIVE:     return "NATIVE";
    case NVMTL_COH_RADV:       return "RADV";
    default:                   return "?";
    }
}

static inline void nvmtl_coh_init(nvmtl_buf_coh *c)
{
    if (!c) return;
    memset(c, 0, sizeof *c);
    c->state = NVMTL_COH_BOTH_CLEAN;
}

/* The CPU-visible copy is B: -[MTLBuffer contents], didModifyRange: and zero-fill all write B. */
static inline void nvmtl_coh_mark_native(nvmtl_buf_coh *c)
{
    if (c) c->state = NVMTL_COH_NATIVE;
}

/* A RADV write (or any operation on A that can change it) makes A authoritative. */
static inline void nvmtl_coh_mark_radv(nvmtl_buf_coh *c)
{
    if (c) c->state = NVMTL_COH_RADV;
}

/* Both copies were just made identical. */
static inline void nvmtl_coh_mark_both_clean(nvmtl_buf_coh *c)
{
    if (c) c->state = NVMTL_COH_BOTH_CLEAN;
}

/* Enter a native submission for this buffer (call once per unique buffer per command buffer).
 * Returns 1 when the caller must copy A -> B (sync in) before submitting, 0 for the zero-copy fast path.
 * Increments in_flight_native_refs. When 1 is returned the state is BOTH_CLEAN until the caller finishes the
 * copy and calls nvmtl_coh_native_synced(). */
static inline int nvmtl_coh_native_acquire(nvmtl_buf_coh *c)
{
    if (!c) return 0;
    /* Wave 18C (Item 273): the first acquire of a group records whether it started from BOTH_CLEAN so a
     * failed (gpu_wrote == 0) release can restore the pre-acquire clean state instead of leaving the plane
     * marked NATIVE after a native attempt that never submitted anything. */
    if (c->in_flight_native_refs == 0u) {
        c->native_started_clean = (c->state == NVMTL_COH_BOTH_CLEAN) ? 1u : 0u;
        c->native_group_wrote = 0u;
    }
    const int need = (c->state == NVMTL_COH_RADV) ? 1 : 0;
    if (need) {
        c->sync_in_copies++;
        c->state = NVMTL_COH_BOTH_CLEAN;
    } else {
        if (c->state == NVMTL_COH_BOTH_CLEAN) c->copies_skipped++;
        c->state = NVMTL_COH_NATIVE;
    }
    c->in_flight_native_refs++;
    c->native_submits++;
    return need;
}

/* The A -> B copy requested by nvmtl_coh_native_acquire() is done: B is now authoritative. */
static inline void nvmtl_coh_native_synced(nvmtl_buf_coh *c)
{
    if (c) c->state = NVMTL_COH_NATIVE;
}

/* A native submission retired. `gpu_wrote` is 1 when the submission succeeded (the GPU may have written B).
 * Returns 1 when a deferred free may now release the VMID B BO (pending_free and no native refs left). */
static inline int nvmtl_coh_native_release(nvmtl_buf_coh *c, int gpu_wrote)
{
    if (!c) return 0;
    if (gpu_wrote) {
        c->native_group_wrote = 1u;
        c->state = NVMTL_COH_NATIVE;
    }
    if (c->in_flight_native_refs) c->in_flight_native_refs--;
    if (c->in_flight_native_refs == 0u) {
        /* Wave 18C (Item 273): every release in a clean-started group had gpu_wrote == 0 (failed compile,
         * validation, or encode: nothing was submitted): restore the pre-acquire clean state. Any write
         * in the group keeps NATIVE. */
        if (c->native_started_clean && !c->native_group_wrote && c->state == NVMTL_COH_NATIVE)
            c->state = NVMTL_COH_BOTH_CLEAN;
        c->native_started_clean = 0u;
        c->native_group_wrote = 0u;
    }
    return (c->pending_free && c->in_flight_native_refs == 0 && c->in_flight_radv_refs == 0) ? 1 : 0;
}

/* Enter a RADV submission that touches this buffer. The caller must have drained in_flight_native_refs to 0
 * first; -1 is returned (fail closed) if it did not. Returns 1 when the caller must copy B -> A (sync out), 0
 * when A already holds the authoritative bytes. Increments in_flight_radv_refs. */
static inline int nvmtl_coh_radv_acquire(nvmtl_buf_coh *c)
{
    if (!c) return 0;
    if (c->in_flight_native_refs) return -1;
    /* Wave 18C (Item 273): record whether the RADV group started from BOTH_CLEAN so a read-only
     * (gpu_wrote == 0) release can keep BOTH_CLEAN instead of promoting to NATIVE. */
    if (c->in_flight_radv_refs == 0u) {
        c->radv_started_clean = (c->state == NVMTL_COH_BOTH_CLEAN) ? 1u : 0u;
        c->radv_group_wrote = 0u;
    }
    const int need = (c->state == NVMTL_COH_NATIVE) ? 1 : 0;
    if (need) {
        c->sync_out_copies++;
        c->state = NVMTL_COH_BOTH_CLEAN;
    } else {
        c->copies_skipped++;
    }
    c->in_flight_radv_refs++;
    c->radv_submits++;
    return need;
}

/* The B -> A copy requested by nvmtl_coh_radv_acquire() is done: A and B are identical. */
static inline void nvmtl_coh_radv_synced(nvmtl_buf_coh *c)
{
    if (c) c->state = NVMTL_COH_BOTH_CLEAN;
}

/* The RADV submission finished (its fence retired). `gpu_wrote` is 1 when the GPU may have written A, in which
 * case the caller must copy A -> B and call nvmtl_coh_radv_writeback_done(). Returns 1 for that writeback. */
static inline int nvmtl_coh_radv_release(nvmtl_buf_coh *c, int gpu_wrote)
{
    if (!c) return 0;
    if (gpu_wrote) {
        c->radv_group_wrote = 1u;
        c->state = NVMTL_COH_RADV;
    }
    if (c->in_flight_radv_refs) c->in_flight_radv_refs--;
    if (c->in_flight_radv_refs == 0u) {
        /* Wave 18C (Item 273): a clean-started group whose every member only read A (gpu_wrote == 0)
         * leaves A and B identical: keep BOTH_CLEAN. A group that started from NATIVE (B authoritative,
         * A synced before the boundary) or any write in the group keeps B authoritative / RADV. */
        if (gpu_wrote) {
            /* RADV authoritative. */
        } else if (c->radv_started_clean && !c->radv_group_wrote) {
            /* Both copies remain identical. */
        } else if (c->state == NVMTL_COH_BOTH_CLEAN) {
            /* B was authoritative before the boundary: keep B authoritative so a later RADV boundary
             * copies any CPU write through a cached contents pointer. */
            c->state = NVMTL_COH_NATIVE;
        }
        c->radv_started_clean = 0u;
        c->radv_group_wrote = 0u;
    }
    return gpu_wrote ? 1 : 0;
}

/* The A -> B writeback is done. B is authoritative again: it is the CPU-visible copy and the next RADV boundary
 * copies B -> A (which also catches CPU writes through a cached contents pointer). */
static inline void nvmtl_coh_radv_writeback_done(nvmtl_buf_coh *c)
{
    if (c) c->state = NVMTL_COH_NATIVE;
}

/* The RADV submission failed before it could run (nothing was written to A): release the RADV reference and
 * leave B authoritative so the next boundary copies it to A. */
static inline void nvmtl_coh_radv_abort(nvmtl_buf_coh *c)
{
    if (!c) return;
    if (c->in_flight_radv_refs) c->in_flight_radv_refs--;
    if (c->in_flight_radv_refs == 0u) {
        if (c->state == NVMTL_COH_BOTH_CLEAN) c->state = NVMTL_COH_NATIVE;
        c->radv_started_clean = 0u;
        c->radv_group_wrote = 0u;
    }
}

/* Wave 18C (Item 273): a full-plane CPU upload wrote identical bytes into both copies (A and B), so the
 * plane is coherent again. Caller must have positively proven the upload covered the full plane (level 0,
 * all layers, full width x height) and no native/RADV reference is in flight; otherwise fail closed
 * (returns 0, state and any sticky desync latch untouched). */
static inline int nvmtl_coh_mark_full_cpu_upload(nvmtl_buf_coh *c)
{
    if (!c) return 0;
    if (c->in_flight_native_refs != 0u || c->in_flight_radv_refs != 0u) return 0;
    c->state = NVMTL_COH_BOTH_CLEAN;
    c->native_started_clean = 0u;
    c->native_group_wrote = 0u;
    c->radv_started_clean = 0u;
    c->radv_group_wrote = 0u;
    return 1;
}

/* The app released the MTLBuffer. Returns 1 when the VMID B BO may be freed immediately; 0 when an in-flight
 * submission still references it (the retirement path frees it when the last reference drops). */
static inline int nvmtl_coh_request_free(nvmtl_buf_coh *c)
{
    if (!c) return 1;
    c->pending_free = 1;
    return (c->in_flight_native_refs == 0 && c->in_flight_radv_refs == 0) ? 1 : 0;
}

static inline int nvmtl_coh_should_free(const nvmtl_buf_coh *c)
{
    return c && c->pending_free && c->in_flight_native_refs == 0 && c->in_flight_radv_refs == 0;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_BUF_COH_H */
