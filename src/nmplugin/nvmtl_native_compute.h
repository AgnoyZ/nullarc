/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_compute.h - Stage 2 Phase 1: per-command-buffer native eligibility and the batch state machine.
 *
 * Stage 0 (nvmtl_compute_backend.h) decides ONCE PER PROCESS whether compute work may go to the native backend, and
 * answers per DISPATCH whether one dispatch is encodable. Stage 2 adds the missing layer: a decision per COMMAND
 * BUFFER, because the batch engine submits a whole command buffer's dispatches as ONE IB. A command buffer routes to
 * native only when EVERY dispatch in it is eligible; one texture, one indirect dispatch, one render pass, and the
 * whole buffer goes to radv, with a counted reason.
 *
 * The state machine, per command buffer:
 *
 *   begin(cb)                 -> ELIGIBLE, native_dispatches = 0, why = OK
 *   note_dispatch(cb, d)      -> stays ELIGIBLE if d is eligible, else FALLBACK with the first reason that fired
 *   note_texture/indirect/... -> FALLBACK immediately (a sticky decision: once fallen back, always radv)
 *   finish(cb)                -> returns the final decision; NATIVE only if ELIGIBLE and >= 1 dispatch
 *
 * The decision is STICKY downward: a command buffer that has fallen back never returns to native, so a later
 * eligible dispatch cannot resurrect a buffer that already bound a texture. The reason recorded is the FIRST one that
 * fired, which is the one a reader wants (the cause, not a downstream symptom).
 *
 * This file is pure C with no Vulkan, no Objective-C and no device, so it compiles under ASan/UBSan on the host and
 * tests/test_native_compute_backend.c drives it directly. The NVMTLDriver hook (nvmtl_vk.c) is a thin caller: it
 * feeds the same fields it already computes into these functions and reads back one decision.
 */
#ifndef NVMTL_NATIVE_COMPUTE_H
#define NVMTL_NATIVE_COMPUTE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "nvmtl_compute_backend.h"   /* nvmtl_backend, nvmtl_native_fallback, nvmtl_native_dispatch */

#ifdef __cplusplus
extern "C" {
#endif

/* The per-command-buffer state. */
typedef enum {
    NVMTL_NATIVE_CB_ELIGIBLE = 0,   /* every dispatch so far is native-encodable */
    NVMTL_NATIVE_CB_FALLBACK = 1    /* at least one op is not: the whole buffer goes to radv */
} nvmtl_native_cb_state;

typedef struct {
    nvmtl_backend      backend;         /* the process-level Stage 0 selection, snapshotted at begin() */
    nvmtl_native_cb_state     state;
    nvmtl_native_fallback why;          /* the FIRST reason the buffer fell back, or OK while eligible */
    uint32_t           native_dispatches;
    uint32_t           total_dispatches;

    /* A command buffer that recorded anything the native backend has no path for. Textures, samplers, indirect
     * dispatch and a render pass all set this; it is checked before any per-dispatch eligibility. */
    int                has_ineligible_op;
} nvmtl_native_cb;

/* Open a command buffer's decision. `backend` is the process-level Stage 0 answer. A process that is not on native
 * opens straight into FALLBACK with DISABLED, so a caller cannot accidentally accumulate native dispatches for a
 * process that never asked for them.
 *
 * The state machine is `static inline` rather than out-of-line so the driver's umbrella translation unit
 * (NVMTLDevice.m) can use it without the batch encoder's .c: Stage 2B's per-command-buffer recording runs in the
 * bundle, while the submit path stays offline. tests/test_native_compute_backend.c exercises these same bodies. */
static inline void nvmtl_native_cb_begin(nvmtl_native_cb *cb, nvmtl_backend backend)
{
    if (!cb) return;
    memset(cb, 0, sizeof *cb);
    cb->backend = backend;
    cb->state = NVMTL_NATIVE_CB_ELIGIBLE;
    cb->why = NVMTL_NATIVE_OK;
    cb->native_dispatches = 0;
    cb->total_dispatches = 0;
    cb->has_ineligible_op = 0;

    /* A process that never asked for native opens straight into FALLBACK, so nothing can accumulate native
     * dispatches for it. This mirrors Stage 0's rule that `native` is never a fallback target. */
    if (backend != NVMTL_BACKEND_NATIVE) {
        cb->state = NVMTL_NATIVE_CB_FALLBACK;
        cb->why = NVMTL_NATIVE_FALLBACK_DISABLED;
    }
}

/* Latch the first reason the buffer fell back. A later reason never overwrites the cause. */
static inline void nvmtl_native_cb_fall_back_(nvmtl_native_cb *cb, nvmtl_native_fallback reason)
{
    if (!cb) return;
    if (cb->state != NVMTL_NATIVE_CB_FALLBACK) {
        cb->state = NVMTL_NATIVE_CB_FALLBACK;
        cb->why = reason;
    }
}

/* Record one compute dispatch. Runs the per-dispatch gate (nvmtl_native_compute_can_handle) and folds the answer into
 * the buffer's sticky state. Returns the dispatch's own reason (NVMTL_NATIVE_OK when it is encodable) so a caller can
 * count per-dispatch outcomes; the buffer's state is updated regardless. */
static inline nvmtl_native_fallback nvmtl_native_cb_note_dispatch(nvmtl_native_cb *cb, const nvmtl_native_dispatch *d)
{
    if (!cb || !d) return NVMTL_NATIVE_FALLBACK_DISABLED;

    cb->total_dispatches++;

    /* A buffer that already has an ineligible op is radv, full stop: do not even ask the per-dispatch gate. */
    if (cb->has_ineligible_op || cb->state == NVMTL_NATIVE_CB_FALLBACK) {
        return cb->why == NVMTL_NATIVE_OK ? NVMTL_NATIVE_FALLBACK_DISABLED : cb->why;
    }

    const nvmtl_native_fallback r = nvmtl_native_compute_can_handle(cb->backend, d);
    if (r != NVMTL_NATIVE_OK) {
        nvmtl_native_cb_fall_back_(cb, r);
        return r;
    }
    cb->native_dispatches++;
    return NVMTL_NATIVE_OK;
}

/* Record an operation the native backend has no path for, at all. `reason` is one of the non-dispatch fallbacks
 * (TEXTURE, NON_BUFFER_BINDING, INDIRECT). The first one recorded wins. */
static inline void nvmtl_native_cb_note_ineligible(nvmtl_native_cb *cb, nvmtl_native_fallback reason)
{
    if (!cb) return;
    cb->has_ineligible_op = 1;
    nvmtl_native_cb_fall_back_(cb, reason);
}

/* Convenience recorders for the common ineligible ops, so a caller reads as prose. */
static inline void nvmtl_native_cb_note_texture(nvmtl_native_cb *cb)
{ nvmtl_native_cb_note_ineligible(cb, NVMTL_NATIVE_FALLBACK_TEXTURE); }
static inline void nvmtl_native_cb_note_indirect(nvmtl_native_cb *cb)
{ nvmtl_native_cb_note_ineligible(cb, NVMTL_NATIVE_FALLBACK_INDIRECT); }
static inline void nvmtl_native_cb_note_non_buffer_binding(nvmtl_native_cb *cb)
{ nvmtl_native_cb_note_ineligible(cb, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING); }

/* Close the command buffer's decision. Returns NVMTL_BACKEND_NATIVE only when the buffer is still ELIGIBLE and it
 * recorded at least one dispatch; anything else is NVMTL_BACKEND_RADV. `why` (when non-NULL) receives the reason the
 * buffer is radv (NVMTL_NATIVE_OK when it is native). */
static inline nvmtl_backend nvmtl_native_cb_finish(nvmtl_native_cb *cb, nvmtl_native_fallback *why)
{
    if (!cb) { if (why) *why = NVMTL_NATIVE_FALLBACK_DISABLED; return NVMTL_BACKEND_RADV; }

    /* Native only for a buffer that stayed eligible AND actually has work. An empty buffer is radv: there is nothing
     * to submit, and a zero-dispatch native IB is not a shape the gate accepts. */
    if (cb->state == NVMTL_NATIVE_CB_ELIGIBLE && cb->native_dispatches > 0 && cb->backend == NVMTL_BACKEND_NATIVE) {
        if (why) *why = NVMTL_NATIVE_OK;
        return NVMTL_BACKEND_NATIVE;
    }

    if (why) {
        if (cb->why != NVMTL_NATIVE_OK) *why = cb->why;
        else if (cb->backend != NVMTL_BACKEND_NATIVE) *why = NVMTL_NATIVE_FALLBACK_DISABLED;
        else *why = NVMTL_NATIVE_FALLBACK_DISABLED;   /* eligible but empty */
    }
    return NVMTL_BACKEND_RADV;
}

/* ---- the batch submit path, behind a transport -------------------------------------------------------------------
 *
 * When a command buffer is eligible, its dispatches are encoded into ONE IB by the Stage 2 batch engine
 * (nvmtl_pm4_batch_*) and submitted once through the transport. nvmtl_native_submit_batch() is that one call: it
 * validates that the batch's dispatches match the command buffer's decision, encodes, gates, submits and waits.
 *
 * It is defined in nvmtl_native_compute.c against the SAME transport vtable the mock and the real PhxBringup adapter
 * implement, so a test can run the whole native submit against the mock and assert the exact bytes and fence, with
 * no device. In Stage 2 Phase 1 the only transport a test supplies is the mock; nothing here opens a device. */

#include "nvmtl_pm4_compute.h"
#include "nvmtl_air_nir_loader.h"

/* Stage 3 Phase 5: emit one AIR -> NIR -> ACO dispatch into a Stage 1C PM4 IB. The layout helper in
 * nvmtl_air_nir_loader.c builds and validates the dispatch (direct <=16-word USER_DATA, overflow argument-table
 * BO pointer in USER_DATA[0:1], or GFX11 scratch), nvmtl_pm4_emit_compute_dispatch_bda() writes the proven
 * preamble/state/dispatch/tail bytes, and nvmtl_pm4_validate_ib() walks the whole stream with the CP's packet
 * rules. Returns NVMTL_PM4_OK and the emitted dword count, or the exact refusal; on refusal nothing is submitted
 * and `ib` is left as the encoder left it (callers must check the return status, never submit on error). */
nvmtl_pm4_status nvmtl_native_air_emit_ib(const nvmtl_air_nir_compiled *compiled,
                                          const nvmtl_air_nir_bindings *bindings,
                                          uint32_t *ib, size_t capacity_dwords,
                                          size_t *out_dwords, char *err, size_t err_len);

typedef struct {
    const nvmtl_pm4_bda_dispatch *dispatches;
    uint32_t                      n_dispatches;

    /* The barriers array, one entry per dispatch: barriers[i] != 0 emits EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM
     * before dispatch i. barriers[0] is ignored (there is nothing before it). May be NULL for "no barriers". */
    const int                    *barriers;

    /* same_pipeline[i] != 0 lets dispatch i skip the redundant state writes when its pipeline matches dispatch i-1's.
     * May be NULL for "always write the full state". */
    const int                    *same_pipeline;

    /* Caller-owned IB storage. The batch engine writes here and the transport is handed the dwords. */
    uint32_t                     *ib;
    size_t                        ib_capacity_dwords;
    uint64_t                      ib_gpu_va;    /* where `ib` is mapped; the transport submits this address */

    nvmtl_pm4_ip_type             ip;          /* the IP to submit on; COMPUTE for compute work */
    uint64_t                      timeout_ns;
} nvmtl_native_batch_request;

typedef struct {
    size_t   ib_dwords;      /* the encoded IB length, for a caller that wants to log or dump it */
    uint64_t seqno;          /* the fence sequence the transport returned */
    int      retired;        /* 1 when the fence retired within the timeout */
    uint32_t indirect_dispatches;  /* P1: how many of the batch's dispatches were DISPATCH_INDIRECT */
    uint32_t p2_lds_dispatches;    /* P2: dispatches carrying dynamic/patched LDS */
    uint32_t p2_atomic_dispatches; /* P2: dispatches gated for atomic buffer coherency */
    uint32_t p2_barriers_emitted;  /* P2: inter-dispatch CS_PARTIAL_FLUSH + ACQUIRE_MEM barriers emitted */
} nvmtl_native_batch_result;

/* ---- P2: dynamic threadgroup LDS, atomics coherency gate & batched indirect dispatch ----------------------------
 *
 * Strictly opt-in and fail-closed on top of the P0/P1 native compute path:
 *   - Default (NVMTL_COMPUTE_BACKEND unset or "radv") -> OFF, zero behavior change.
 *   - Kill switch (NVMTL_NO_NATIVE_COMPUTE=1)         -> OFF, overrides everything.
 *   - P2 gate (NVMTL_COMPUTE_P2=1)                    -> enables dynamic threadgroup LDS packing,
 *                                                        atomic-buffer coherency gating, and batched
 *                                                        indirect dispatch telemetry.
 *
 * GFX11 COMPUTE_PGM_RSRC2.LDS_SIZE (S_00B84C_LDS_SIZE, bits [22:15]):
 *   On GFX11 each register unit is 128 dwords = 512 bytes. The repo's existing nvmtl_pm4_build_rsrc()
 *   rounds static shader LDS to the 1024-byte GFX10.3+ allocation granule (2 units per 1 KiB); that
 *   helper and its unit tests stay unchanged. The P2 dynamic-LDS encoder helper below encodes exact
 *   512-byte blocks (ceil(bytes / 512), max 128 blocks = 65536 bytes) and returns
 *   NVMTL_NATIVE_FALLBACK_LDS_LIMIT on any overflow (> 65536 bytes).
 */

#define NVMTL_NATIVE_P2_LDS_MAX_INDICES    32u
#define NVMTL_NATIVE_P2_LDS_BLOCK_BYTES    512u   /* 128 dwords on GFX11 */
#define NVMTL_NATIVE_P2_LDS_MAX_BLOCKS     128u   /* 128 * 512B = 64 KiB */
#define NVMTL_NATIVE_P2_LDS_MAX_BYTES      NVMTL_NATIVE_LDS_MAX /* 65536u */
#define NVMTL_NATIVE_P2_LDS_DEFAULT_ALIGN  16u

/* Explicit P2 capability bits. */
#define NVMTL_NATIVE_P2_CAP_LDS_DYNAMIC    (1u << 0)
#define NVMTL_NATIVE_P2_CAP_ATOMICS_COH    (1u << 1)
#define NVMTL_NATIVE_P2_CAP_INDIRECT_BATCH (1u << 2)
#define NVMTL_NATIVE_P2_CAP_ALL            (NVMTL_NATIVE_P2_CAP_LDS_DYNAMIC | \
                                            NVMTL_NATIVE_P2_CAP_ATOMICS_COH | \
                                            NVMTL_NATIVE_P2_CAP_INDIRECT_BATCH)

/* Atomic operation classes admitted by the P2 gate. Any unknown/unsupported op fails closed to RADV. */
typedef enum {
    NVMTL_NATIVE_ATOMIC_NONE             = 0,
    NVMTL_NATIVE_ATOMIC_BUF_U32_ADD      = 1,
    NVMTL_NATIVE_ATOMIC_BUF_U32_MIN_MAX  = 2,
    NVMTL_NATIVE_ATOMIC_BUF_U32_BITWISE  = 3,
    NVMTL_NATIVE_ATOMIC_BUF_U32_XCHG_CAS = 4,
    NVMTL_NATIVE_ATOMIC_TG_U32           = 5,
    NVMTL_NATIVE_ATOMIC_UNSUPPORTED      = 0xFF
} nvmtl_native_atomic_op;

/* Reject reasons tracked independently so callers can distinguish every P2 fail-closed boundary. */
typedef enum {
    NVMTL_NATIVE_P2_REJECT_NONE = 0,
    NVMTL_NATIVE_P2_REJECT_DISABLED,
    NVMTL_NATIVE_P2_REJECT_KILL_SWITCH,
    NVMTL_NATIVE_P2_REJECT_LDS_INDEX,
    NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW,
    NVMTL_NATIVE_P2_REJECT_LDS_ALIGN,
    NVMTL_NATIVE_P2_REJECT_ATOMIC_OP,
    NVMTL_NATIVE_P2_REJECT_ATOMIC_UNCOHERENT,
    NVMTL_NATIVE_P2_REJECT_INDIRECT_ALIGN,
    NVMTL_NATIVE_P2_REJECT_INDIRECT_BOUNDS,
    NVMTL_NATIVE_P2_REJECT_REASON_COUNT
} nvmtl_native_p2_reject;

static inline const char *nvmtl_native_p2_reject_name(nvmtl_native_p2_reject r)
{
    switch (r) {
    case NVMTL_NATIVE_P2_REJECT_NONE:              return "ok";
    case NVMTL_NATIVE_P2_REJECT_DISABLED:          return "p2 disabled";
    case NVMTL_NATIVE_P2_REJECT_KILL_SWITCH:       return "kill switch active";
    case NVMTL_NATIVE_P2_REJECT_LDS_INDEX:         return "invalid threadgroup memory index";
    case NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW:      return "LDS size exceeds 64 KiB";
    case NVMTL_NATIVE_P2_REJECT_LDS_ALIGN:         return "invalid LDS alignment";
    case NVMTL_NATIVE_P2_REJECT_ATOMIC_OP:         return "unsupported atomic op";
    case NVMTL_NATIVE_P2_REJECT_ATOMIC_UNCOHERENT: return "atomic buffer missing coherency barrier";
    case NVMTL_NATIVE_P2_REJECT_INDIRECT_ALIGN:    return "indirect args VA/offset misaligned";
    case NVMTL_NATIVE_P2_REJECT_INDIRECT_BOUNDS:   return "indirect args buffer out of bounds";
    case NVMTL_NATIVE_P2_REJECT_REASON_COUNT:      break;
    }
    return "unknown";
}

/* Parse the P2 gate from environment values. Pure function for offline unit testing.
 * Returns 1 only when:
 *   - process is not excluded
 *   - NVMTL_NO_NATIVE_COMPUTE is NOT "1"
 *   - NVMTL_COMPUTE_BACKEND is exactly "native"
 *   - NVMTL_COMPUTE_P2 is exactly "1" */
static inline int nvmtl_native_p2_enabled_env(const char *progname,
                                              const char *backend_env,
                                              const char *p2_env,
                                              const char *kill_env,
                                              nvmtl_native_p2_reject *why)
{
    if (why) *why = NVMTL_NATIVE_P2_REJECT_NONE;
    if (kill_env && kill_env[0] == '1' && kill_env[1] == '\0') {
        if (why) *why = NVMTL_NATIVE_P2_REJECT_KILL_SWITCH;
        return 0;
    }
    if (nvmtl_compute_backend_excluded_process(progname)) {
        if (why) *why = NVMTL_NATIVE_P2_REJECT_DISABLED;
        return 0;
    }
    if (nvmtl_compute_backend_parse(backend_env) != NVMTL_BACKEND_NATIVE) {
        if (why) *why = NVMTL_NATIVE_P2_REJECT_DISABLED;
        return 0;
    }
    if (!p2_env || !(p2_env[0] == '1' && p2_env[1] == '\0')) {
        if (why) *why = NVMTL_NATIVE_P2_REJECT_DISABLED;
        return 0;
    }
    return 1;
}

/* GFX11 COMPUTE_PGM_RSRC2.LDS_SIZE block encoder (512-byte = 128-dword granularity, max 128 blocks = 64 KiB).
 * Returns 0 on success with *out_blocks in [0, 128]; returns -1 on overflow (> 65536 bytes) or NULL output. */
static inline int nvmtl_native_p2_lds_blocks_gfx11(uint32_t total_lds_bytes, uint32_t *out_blocks)
{
    if (!out_blocks) return -1;
    *out_blocks = 0u;
    if (total_lds_bytes > NVMTL_NATIVE_P2_LDS_MAX_BYTES) return -1;
    if (total_lds_bytes == 0u) return 0;
    const uint32_t blocks = (total_lds_bytes + (NVMTL_NATIVE_P2_LDS_BLOCK_BYTES - 1u)) /
                            NVMTL_NATIVE_P2_LDS_BLOCK_BYTES;
    if (blocks > NVMTL_NATIVE_P2_LDS_MAX_BLOCKS) return -1;
    *out_blocks = blocks;
    return 0;
}

/* Patch only the LDS_SIZE field (bits [22:15]) of a GFX11 COMPUTE_PGM_RSRC2 word. */
static inline int nvmtl_native_p2_rsrc2_set_lds(uint32_t rsrc2_in, uint32_t total_lds_bytes,
                                                uint32_t *rsrc2_out)
{
    if (!rsrc2_out) return -1;
    uint32_t blocks = 0u;
    if (nvmtl_native_p2_lds_blocks_gfx11(total_lds_bytes, &blocks) != 0) return -1;
    /* S_00B84C_LDS_SIZE lives at bits [22:15] (mask 0x007F8000u / NVMTL_RSRC2_LDS_SIZE_MASK). */
    const uint32_t cleared = rsrc2_in & ~(0x00FF8000u);
    *rsrc2_out = cleared | ((blocks << 15u) & 0x00FF8000u);
    return 0;
}

/* Per-encoder dynamic threadgroup memory table (setThreadgroupMemoryLength:atIndex:). */
typedef struct {
    uint32_t length[NVMTL_NATIVE_P2_LDS_MAX_INDICES];
    uint32_t align[NVMTL_NATIVE_P2_LDS_MAX_INDICES];
    uint32_t offset[NVMTL_NATIVE_P2_LDS_MAX_INDICES];
    uint32_t bound_mask;
    uint32_t static_lds_bytes;
    uint32_t dynamic_lds_bytes;
    uint32_t total_lds_bytes;
    uint32_t lds_blocks_gfx11;
    int      invalid;
    nvmtl_native_p2_reject reject;
} nvmtl_native_p2_lds_state;

static inline void nvmtl_native_p2_lds_reset(nvmtl_native_p2_lds_state *st)
{
    if (st) memset(st, 0, sizeof *st);
}

/* Record setThreadgroupMemoryLength:atIndex: with caller-supplied power-of-two alignment (0 -> 16B).
 * Validates index, rejects negative/corrupt lengths passed as uint64_t > 64 KiB, and recomputes packed
 * offsets on top of `static_lds_bytes` without ever overflowing uint32_t. */
static inline nvmtl_native_p2_reject nvmtl_native_p2_lds_set(nvmtl_native_p2_lds_state *st,
                                                             uint32_t index,
                                                             uint64_t length_bytes,
                                                             uint32_t align_bytes)
{
    if (!st) return NVMTL_NATIVE_P2_REJECT_DISABLED;
    if (index >= NVMTL_NATIVE_P2_LDS_MAX_INDICES) {
        st->invalid = 1;
        st->reject = NVMTL_NATIVE_P2_REJECT_LDS_INDEX;
        return st->reject;
    }
    const uint32_t al = align_bytes ? align_bytes : NVMTL_NATIVE_P2_LDS_DEFAULT_ALIGN;
    if ((al & (al - 1u)) != 0u || al > NVMTL_NATIVE_P2_LDS_MAX_BYTES) {
        st->invalid = 1;
        st->reject = NVMTL_NATIVE_P2_REJECT_LDS_ALIGN;
        return st->reject;
    }
    if (length_bytes > (uint64_t)NVMTL_NATIVE_P2_LDS_MAX_BYTES) {
        st->invalid = 1;
        st->reject = NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW;
        return st->reject;
    }
    if (length_bytes == 0u) {
        st->length[index] = 0u;
        st->align[index] = 0u;
        st->offset[index] = 0u;
        st->bound_mask &= ~(1u << index);
    } else {
        st->length[index] = (uint32_t)length_bytes;
        st->align[index] = al;
        st->bound_mask |= (1u << index);
    }
    return NVMTL_NATIVE_P2_REJECT_NONE;
}

/* Pack all bound dynamic LDS slots after `static_lds_bytes`, respecting each slot's alignment, and
 * compute the GFX11 512-byte LDS_SIZE block count. Fails closed on static + dynamic > 64 KiB. */
static inline nvmtl_native_p2_reject nvmtl_native_p2_lds_pack(nvmtl_native_p2_lds_state *st,
                                                              uint32_t static_lds_bytes)
{
    if (!st) return NVMTL_NATIVE_P2_REJECT_DISABLED;
    if (st->invalid) return st->reject;
    if (static_lds_bytes > NVMTL_NATIVE_P2_LDS_MAX_BYTES) {
        st->reject = NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW;
        return st->reject;
    }

    uint64_t cursor = (uint64_t)static_lds_bytes;
    for (uint32_t i = 0; i < NVMTL_NATIVE_P2_LDS_MAX_INDICES; i++) {
        st->offset[i] = 0u;
        if (!((st->bound_mask >> i) & 1u) || st->length[i] == 0u) continue;
        const uint64_t al = st->align[i] ? (uint64_t)st->align[i] : (uint64_t)NVMTL_NATIVE_P2_LDS_DEFAULT_ALIGN;
        const uint64_t aligned = (cursor + al - 1ull) & ~(al - 1ull);
        if (aligned > (uint64_t)NVMTL_NATIVE_P2_LDS_MAX_BYTES ||
            (uint64_t)st->length[i] > (uint64_t)NVMTL_NATIVE_P2_LDS_MAX_BYTES - aligned) {
            st->reject = NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW;
            return st->reject;
        }
        st->offset[i] = (uint32_t)aligned;
        cursor = aligned + (uint64_t)st->length[i];
    }

    uint32_t blocks = 0u;
    if (nvmtl_native_p2_lds_blocks_gfx11((uint32_t)cursor, &blocks) != 0) {
        st->reject = NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW;
        return st->reject;
    }

    st->static_lds_bytes = static_lds_bytes;
    st->dynamic_lds_bytes = (uint32_t)(cursor - (uint64_t)static_lds_bytes);
    st->total_lds_bytes = (uint32_t)cursor;
    st->lds_blocks_gfx11 = blocks;
    st->reject = NVMTL_NATIVE_P2_REJECT_NONE;
    return NVMTL_NATIVE_P2_REJECT_NONE;
}

/* Gate an atomic dispatch op. Returns NVMTL_NATIVE_P2_REJECT_NONE when supported and properly synchronized. */
static inline nvmtl_native_p2_reject nvmtl_native_p2_check_atomic(nvmtl_native_atomic_op op,
                                                                  int has_prior_atomic_hazard,
                                                                  int has_coherency_barrier)
{
    switch (op) {
    case NVMTL_NATIVE_ATOMIC_NONE:
        return NVMTL_NATIVE_P2_REJECT_NONE;
    case NVMTL_NATIVE_ATOMIC_BUF_U32_ADD:
    case NVMTL_NATIVE_ATOMIC_BUF_U32_MIN_MAX:
    case NVMTL_NATIVE_ATOMIC_BUF_U32_BITWISE:
    case NVMTL_NATIVE_ATOMIC_BUF_U32_XCHG_CAS:
        if (has_prior_atomic_hazard && !has_coherency_barrier)
            return NVMTL_NATIVE_P2_REJECT_ATOMIC_UNCOHERENT;
        return NVMTL_NATIVE_P2_REJECT_NONE;
    case NVMTL_NATIVE_ATOMIC_TG_U32:
        return NVMTL_NATIVE_P2_REJECT_NONE;
    case NVMTL_NATIVE_ATOMIC_UNSUPPORTED:
    default:
        return NVMTL_NATIVE_P2_REJECT_ATOMIC_OP;
    }
}

/* Optional per-dispatch P2 annotations for nvmtl_native_submit_batch_p2().
 * When NULL or all-zero, nvmtl_native_submit_batch_p2() behaves identically to nvmtl_native_submit_batch(). */
typedef struct {
    uint32_t                  static_lds_bytes;
    nvmtl_native_p2_lds_state lds;
    int                       has_dynamic_lds;
    nvmtl_native_atomic_op    atomic_op;
    int                       atomic_shared_buffer; /* 1 when buffer is shared with another dispatch in the batch */
} nvmtl_native_p2_dispatch_meta;

/* Validate and apply P2 dynamic LDS + atomics coherency gating across a batch, inserting mandatory
 * EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM (0xC381) barriers between consecutive dispatches that
 * touch shared atomic buffers or produce indirect args, then submit as ONE IB with a single fence wait.
 * On any P2 refusal, writes *out_reject (if non-NULL), submits NOTHING, and returns NVMTL_PM4_ERR_STATE
 * (or NVMTL_PM4_ERR_LDS for LDS overflow). */
nvmtl_pm4_status nvmtl_native_submit_batch_p2(const nvmtl_pm4_transport *t, uint32_t ctx_id,
                                              const nvmtl_native_batch_request *req,
                                              const nvmtl_native_p2_dispatch_meta *p2_meta,
                                              nvmtl_native_p2_reject *out_reject,
                                              nvmtl_native_batch_result *out);

/* Encode the batch, run the mandatory CP packet-walk gate, and submit it on `ctx_id` through `t`, then wait for the
 * fence. Returns NVMTL_PM4_OK on a retired submission, or the exact refusal:
 *   NVMTL_PM4_ERR_ARG         a null/empty request, or the IB buffer is too small
 *   NVMTL_PM4_ERR_STATE       a dispatch is not encodable, or the batch gate refused the encoded IB
 *   NVMTL_PM4_ERR_TRANSPORT   submit_ib or wait_seq failed, or the fence did not retire
 * On any encode refusal NOTHING is submitted, so a caller can fall back to radv with no cleanup. The IB buffer is left
 * holding whatever the last successful gate produced; a caller must not submit it directly (this function owns the
 * submit). */
nvmtl_pm4_status nvmtl_native_submit_batch(const nvmtl_pm4_transport *t, uint32_t ctx_id,
                                           const nvmtl_native_batch_request *req,
                                           nvmtl_native_batch_result *out);

/* ---- diagnostics ------------------------------------------------------------------------------------------------ */

typedef struct {
    uint64_t cb_native;                 /* command buffers routed to native */
    uint64_t cb_fallback;               /* command buffers routed to radv */
    uint64_t cb_fallback_reason[NVMTL_NATIVE_FALLBACK_REASON_COUNT];
    uint64_t dispatches_native;
    uint64_t dispatches_radv;
    uint64_t dispatches_native_indirect; /* P1: native PM4 DISPATCH_INDIRECT dispatches */
    uint64_t dispatches_p2_lds;          /* P2: dispatches using dynamic threadgroup LDS */
    uint64_t dispatches_p2_atomics;      /* P2: dispatches using gated buffer/threadgroup atomics */
    uint64_t dispatches_p2_indirect_batched; /* P2: batched indirect dispatches (2+ indirect per CB) */
    uint64_t p2_rejects[NVMTL_NATIVE_P2_REJECT_REASON_COUNT]; /* P2: per-reason fail-closed counts */
} nvmtl_native_stats;

static inline void nvmtl_native_stats_reset(nvmtl_native_stats *s)
{
    if (s) memset(s, 0, sizeof *s);
}

/* P1: fold the indirect-dispatch count of a submitted batch into the native telemetry. */
static inline void nvmtl_native_stats_note_indirect(nvmtl_native_stats *s, uint64_t n)
{
    if (s) s->dispatches_native_indirect += n;
}

static inline void nvmtl_native_stats_note_p2_lds(nvmtl_native_stats *s, uint64_t n)
{
    if (s) s->dispatches_p2_lds += n;
}

static inline void nvmtl_native_stats_note_p2_atomics(nvmtl_native_stats *s, uint64_t n)
{
    if (s) s->dispatches_p2_atomics += n;
}

static inline void nvmtl_native_stats_note_p2_indirect_batched(nvmtl_native_stats *s, uint64_t n)
{
    if (s) s->dispatches_p2_indirect_batched += n;
}

static inline void nvmtl_native_stats_note_p2_reject(nvmtl_native_stats *s, nvmtl_native_p2_reject r)
{
    if (s && r > NVMTL_NATIVE_P2_REJECT_NONE && r < NVMTL_NATIVE_P2_REJECT_REASON_COUNT)
        s->p2_rejects[r]++;
}

/* Fold one finished command buffer into the counters. Pure bookkeeping. */
static inline void nvmtl_native_stats_note_cb(nvmtl_native_stats *s, const nvmtl_native_cb *cb,
                                              nvmtl_native_fallback why)
{
    if (!s || !cb) return;
    if (why == NVMTL_NATIVE_OK) {
        s->cb_native++;
        s->dispatches_native += cb->native_dispatches;
    } else {
        s->cb_fallback++;
        if (why < NVMTL_NATIVE_FALLBACK_REASON_COUNT) s->cb_fallback_reason[why]++;
        s->dispatches_radv += cb->total_dispatches;
    }
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_COMPUTE_H */
