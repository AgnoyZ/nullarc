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
} nvmtl_native_batch_result;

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
