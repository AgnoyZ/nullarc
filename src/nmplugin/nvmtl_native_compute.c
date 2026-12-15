/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_compute.c - Stage 2 Phase 1: per-command-buffer eligibility and the batched native submit.
 *
 * Offline only. Nothing here opens a device, an IOKit service or a kext: the submit path runs against whatever
 * transport vtable the caller supplies, and every test supplies the in-memory mock. See nvmtl_native_compute.h for
 * the state machine and nvmtl_pm4_compute.h for the encoder's provenance.
 */
#include "nvmtl_native_compute.h"

/* ---- the per-command-buffer state machine ------------------------------------------------------------------------ */

void nvmtl_native_cb_begin(nvmtl_native_cb *cb, nvmtl_backend backend)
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
static void cb_fall_back(nvmtl_native_cb *cb, nvmtl_native_fallback reason)
{
    if (!cb) return;
    if (cb->state != NVMTL_NATIVE_CB_FALLBACK) {
        cb->state = NVMTL_NATIVE_CB_FALLBACK;
        cb->why = reason;
    }
}

nvmtl_native_fallback nvmtl_native_cb_note_dispatch(nvmtl_native_cb *cb, const nvmtl_native_dispatch *d)
{
    if (!cb || !d) return NVMTL_NATIVE_FALLBACK_DISABLED;

    cb->total_dispatches++;

    /* A buffer that already has an ineligible op is radv, full stop: do not even ask the per-dispatch gate. */
    if (cb->has_ineligible_op || cb->state == NVMTL_NATIVE_CB_FALLBACK) {
        return cb->why == NVMTL_NATIVE_OK ? NVMTL_NATIVE_FALLBACK_DISABLED : cb->why;
    }

    const nvmtl_native_fallback r = nvmtl_native_compute_can_handle(cb->backend, d);
    if (r != NVMTL_NATIVE_OK) {
        cb_fall_back(cb, r);
        return r;
    }
    cb->native_dispatches++;
    return NVMTL_NATIVE_OK;
}

void nvmtl_native_cb_note_ineligible(nvmtl_native_cb *cb, nvmtl_native_fallback reason)
{
    if (!cb) return;
    cb->has_ineligible_op = 1;
    cb_fall_back(cb, reason);
}

nvmtl_backend nvmtl_native_cb_finish(nvmtl_native_cb *cb, nvmtl_native_fallback *why)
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

/* ---- the batched submit ------------------------------------------------------------------------------------------ */

nvmtl_pm4_status nvmtl_native_submit_batch(const nvmtl_pm4_transport *t, uint32_t ctx_id,
                                           const nvmtl_native_batch_request *req,
                                           nvmtl_native_batch_result *out)
{
    if (out) { out->ib_dwords = 0; out->seqno = 0; out->retired = 0; }
    if (!t || !req || !req->ib || req->ib_capacity_dwords == 0) return NVMTL_PM4_ERR_ARG;
    if (!req->dispatches || req->n_dispatches == 0) return NVMTL_PM4_ERR_ARG;
    if (!t->submit_ib || !t->wait_seq) return NVMTL_PM4_ERR_ARG;
    /* The transport submits a GPU address, and the mock refuses an unaligned one. Refuse here, before encoding, so a
     * caller cannot hand a bad address to a real submit. */
    if (!req->ib_gpu_va || (req->ib_gpu_va & 3u)) return NVMTL_PM4_ERR_ARG;

    /* Every dispatch must be encodable before anything is written. The batch engine re-validates each one; this pass
     * exists so the refusal is reported as STATE (a caller-side eligibility mistake) rather than OVERFLOW. */
    for (uint32_t i = 0; i < req->n_dispatches; i++) {
        const nvmtl_pm4_status st = nvmtl_pm4_stage1c_validate(&req->dispatches[i].d);
        if (st != NVMTL_PM4_OK) return NVMTL_PM4_ERR_STATE;
    }

    nvmtl_pm4_batch b;
    nvmtl_pm4_status st = nvmtl_pm4_batch_begin(&b, req->ib, req->ib_capacity_dwords);
    if (st != NVMTL_PM4_OK) return st;

    for (uint32_t i = 0; i < req->n_dispatches; i++) {
        const int barrier = req->barriers ? req->barriers[i] : 0;
        /* Fold the caller's same_pipeline hint into the dispatch's own flag, so the batch engine's identity check is
         * the one authority on whether the state write is skippable. */
        nvmtl_pm4_bda_dispatch d = req->dispatches[i];
        if (req->same_pipeline) d.same_pipeline = req->same_pipeline[i];
        st = nvmtl_pm4_batch_append_dispatch_bda(&b, &d, barrier);
        if (st != NVMTL_PM4_OK) { nvmtl_pm4_batch_abort(&b); return st == NVMTL_PM4_ERR_OVERFLOW ? st : NVMTL_PM4_ERR_STATE; }
    }

    size_t ib_dwords = 0;
    st = nvmtl_pm4_batch_end(&b, &ib_dwords);
    if (st != NVMTL_PM4_OK) return st;   /* end() already rolled the buffer back */

    /* The IB lives in the caller's buffer, at the GPU address the caller says it is mapped at. The transport is told
     * that address and the dword count, the same contract nvmtl_pm4_transport::submit_ib already documents. */
    uint64_t seqno = 0;
    if (!t->submit_ib(t->ctx, ctx_id, req->ib_gpu_va, (uint32_t)ib_dwords, req->ip, &seqno)) {
        return NVMTL_PM4_ERR_TRANSPORT;
    }

    int retired = 0;
    if (!t->wait_seq(t->ctx, seqno, req->timeout_ns, &retired) || !retired) return NVMTL_PM4_ERR_TRANSPORT;

    if (out) { out->ib_dwords = ib_dwords; out->seqno = seqno; out->retired = retired; }
    return NVMTL_PM4_OK;
}
