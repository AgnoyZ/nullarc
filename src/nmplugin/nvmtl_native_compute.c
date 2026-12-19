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

#include <stdio.h>

/* ---- the per-command-buffer state machine ------------------------------------------------------------------------
 *
 * The state machine itself (begin / note_dispatch / note_ineligible / finish) is `static inline` in
 * nvmtl_native_compute.h, so the driver's umbrella translation unit can record a command buffer without linking the
 * batch encoder. This file keeps only the batched submit, which is the part that needs the encoder. */


/* ---- the batched submit ------------------------------------------------------------------------------------------ */

nvmtl_pm4_status nvmtl_native_submit_batch(const nvmtl_pm4_transport *t, uint32_t ctx_id,
                                           const nvmtl_native_batch_request *req,
                                           nvmtl_native_batch_result *out)
{
    return nvmtl_native_submit_batch_p2(t, ctx_id, req, NULL, NULL, out);
}

nvmtl_pm4_status nvmtl_native_submit_batch_p2(const nvmtl_pm4_transport *t, uint32_t ctx_id,
                                              const nvmtl_native_batch_request *req,
                                              const nvmtl_native_p2_dispatch_meta *p2_meta,
                                              nvmtl_native_p2_reject *out_reject,
                                              nvmtl_native_batch_result *out)
{
    if (out_reject) *out_reject = NVMTL_NATIVE_P2_REJECT_NONE;
    if (out) {
        out->ib_dwords = 0;
        out->seqno = 0;
        out->retired = 0;
        out->indirect_dispatches = 0;
        out->p2_lds_dispatches = 0;
        out->p2_atomic_dispatches = 0;
        out->p2_barriers_emitted = 0;
    }
    if (!t || !req || !req->ib || req->ib_capacity_dwords == 0) return NVMTL_PM4_ERR_ARG;
    if (!req->dispatches || req->n_dispatches == 0) return NVMTL_PM4_ERR_ARG;
    if (!t->submit_ib || !t->wait_seq) return NVMTL_PM4_ERR_ARG;
    /* The transport submits a GPU address, and the mock refuses an unaligned one. Refuse here, before encoding, so a
     * caller cannot hand a bad address to a real submit. */
    if (!req->ib_gpu_va || (req->ib_gpu_va & 3u)) return NVMTL_PM4_ERR_ARG;

    /* Pre-validate every dispatch + optional P2 metadata before writing a single dword. */
    uint32_t indirect_dispatches = 0;
    uint32_t p2_lds_dispatches = 0;
    uint32_t p2_atomic_dispatches = 0;
    uint32_t p2_barriers_emitted = 0;
    int prior_atomic_shared = 0;
    for (uint32_t i = 0; i < req->n_dispatches; i++) {
        nvmtl_pm4_stage1c_dispatch probe = req->dispatches[i].d;
        if (p2_meta) {
            const nvmtl_native_p2_dispatch_meta *m = &p2_meta[i];
            if (m->has_dynamic_lds || m->lds.bound_mask != 0u || m->lds.invalid) {
                nvmtl_native_p2_lds_state lds_copy = m->lds;
                const nvmtl_native_p2_reject lr = nvmtl_native_p2_lds_pack(&lds_copy, m->static_lds_bytes);
                if (lr != NVMTL_NATIVE_P2_REJECT_NONE) {
                    if (out_reject) *out_reject = lr;
                    return (lr == NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW) ? NVMTL_PM4_ERR_LDS : NVMTL_PM4_ERR_STATE;
                }
                uint32_t patched_rsrc2 = probe.rsrc2;
                if (nvmtl_native_p2_rsrc2_set_lds(probe.rsrc2, lds_copy.total_lds_bytes, &patched_rsrc2) != 0) {
                    if (out_reject) *out_reject = NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW;
                    return NVMTL_PM4_ERR_LDS;
                }
                probe.rsrc2 = patched_rsrc2;
                p2_lds_dispatches++;
            }
            if (m->atomic_op != NVMTL_NATIVE_ATOMIC_NONE) {
                const int explicit_bar = (i > 0u) && ((req->barriers && req->barriers[i]) ||
                                                      req->dispatches[i].need_barrier);
                /* For shared atomic buffers we either accept an explicit caller barrier or emit one below. */
                const nvmtl_native_p2_reject ar = nvmtl_native_p2_check_atomic(
                    m->atomic_op, prior_atomic_shared && m->atomic_shared_buffer,
                    explicit_bar || (i > 0u && m->atomic_shared_buffer));
                if (ar != NVMTL_NATIVE_P2_REJECT_NONE) {
                    if (out_reject) *out_reject = ar;
                    return NVMTL_PM4_ERR_STATE;
                }
                p2_atomic_dispatches++;
                if (m->atomic_shared_buffer) prior_atomic_shared = 1;
            }
        }
        const nvmtl_pm4_status st = nvmtl_pm4_stage1c_validate(&probe);
        if (st != NVMTL_PM4_OK) {
            if (out_reject && probe.indirect) {
                *out_reject = (probe.indirect_va == 0u || (probe.indirect_va & 3u) ||
                               (probe.indirect_offset & 3u))
                    ? NVMTL_NATIVE_P2_REJECT_INDIRECT_ALIGN
                    : NVMTL_NATIVE_P2_REJECT_INDIRECT_BOUNDS;
            }
            return NVMTL_PM4_ERR_STATE;
        }
        if (probe.indirect) indirect_dispatches++;
    }

    nvmtl_pm4_batch b;
    nvmtl_pm4_status st = nvmtl_pm4_batch_begin(&b, req->ib, req->ib_capacity_dwords);
    if (st != NVMTL_PM4_OK) return st;

    prior_atomic_shared = 0;
    for (uint32_t i = 0; i < req->n_dispatches; i++) {
        int barrier = req->barriers ? req->barriers[i] : req->dispatches[i].need_barrier;
        nvmtl_pm4_bda_dispatch d = req->dispatches[i];
        if (req->same_pipeline) d.same_pipeline = req->same_pipeline[i];
        if (p2_meta) {
            const nvmtl_native_p2_dispatch_meta *m = &p2_meta[i];
            if (m->has_dynamic_lds || m->lds.bound_mask != 0u) {
                nvmtl_native_p2_lds_state lds_copy = m->lds;
                if (nvmtl_native_p2_lds_pack(&lds_copy, m->static_lds_bytes) != NVMTL_NATIVE_P2_REJECT_NONE ||
                    nvmtl_native_p2_rsrc2_set_lds(d.d.rsrc2, lds_copy.total_lds_bytes, &d.d.rsrc2) != 0) {
                    nvmtl_pm4_batch_abort(&b);
                    if (out_reject) *out_reject = NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW;
                    return NVMTL_PM4_ERR_LDS;
                }
            }
            /* Enforce L1/L2 coherency (CS_PARTIAL_FLUSH + ACQUIRE_MEM 0xC381) before any dispatch that
             * consumes or updates a shared atomic buffer after a prior atomic dispatch. */
            if (i > 0u && prior_atomic_shared && m->atomic_shared_buffer) {
                barrier = 1;
            }
            if (m->atomic_op != NVMTL_NATIVE_ATOMIC_NONE && m->atomic_shared_buffer) {
                prior_atomic_shared = 1;
            }
        }
        if (i > 0u && barrier) p2_barriers_emitted++;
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

    if (out) {
        out->ib_dwords = ib_dwords;
        out->seqno = seqno;
        out->retired = retired;
        out->indirect_dispatches = indirect_dispatches;
        out->p2_lds_dispatches = p2_lds_dispatches;
        out->p2_atomic_dispatches = p2_atomic_dispatches;
        out->p2_barriers_emitted = p2_barriers_emitted;
    }
    return NVMTL_PM4_OK;
}

/* ---- Stage 3 Phase 5: AIR-compiled dispatch into the native compute PM4 path -------------------------------- */

nvmtl_pm4_status nvmtl_native_air_emit_ib(const nvmtl_air_nir_compiled *compiled,
                                          const nvmtl_air_nir_bindings *bindings,
                                          uint32_t *ib, size_t capacity_dwords,
                                          size_t *out_dwords, char *err, size_t err_len)
{
    if (out_dwords) *out_dwords = 0;
    if (err && err_len) err[0] = 0;
    if (!compiled || !bindings || !out_dwords) return NVMTL_PM4_ERR_ARG;

    nvmtl_pm4_stage1c_dispatch d;
    nvmtl_pm4_status st = nvmtl_air_nir_prepare_dispatch(compiled, bindings, &d, err, err_len);
    if (st != NVMTL_PM4_OK) return st;

    nvmtl_pm4_cmd cmd;
    st = nvmtl_pm4_begin(&cmd, ib, capacity_dwords);
    if (st != NVMTL_PM4_OK) return st;
    st = nvmtl_pm4_emit_compute_dispatch_bda(&cmd, &d);
    if (st != NVMTL_PM4_OK) return st;

    size_t bad_at = 0;
    st = nvmtl_pm4_validate_ib(ib, cmd.count_dwords, &bad_at);
    if (st != NVMTL_PM4_OK) {
        if (err && err_len) {
            char buf[128];
            snprintf(buf, sizeof buf, "CP packet-walk gate refused at dword %zu: %s", bad_at,
                     nvmtl_pm4_status_name(st));
            size_t n = strlen(buf);
            if (n >= err_len) n = err_len - 1u;
            memcpy(err, buf, n);
            err[n] = 0;
        }
        return st;
    }
    *out_dwords = cmd.count_dwords;
    return NVMTL_PM4_OK;
}
