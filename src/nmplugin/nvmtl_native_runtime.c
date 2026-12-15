/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_runtime.c - Stage 2B: the transport-agnostic native commit.
 *
 * Offline only in this phase: nothing here opens a device. The transport is whatever vtable the caller supplied
 * (the mock in every test, the live PhxNativeABI in the driver once Phase 2 wires it), so the exact dwords and the
 * exact fence behaviour are asserted by tests/test_native_compute_backend.c with zero device access.
 *
 * See nvmtl_native_runtime.h for the commit order and nvmtl_native_vmid.h for the isolation contract.
 */
#include "nvmtl_native_runtime.h"

/* ---- lifecycle --------------------------------------------------------------------------------------------------- */

static void rt_stats_reset(nvmtl_native_rt_stats *s)
{
    if (s) memset(s, 0, sizeof *s);
}

int nvmtl_native_rt_open(nvmtl_native_rt *rt, nvmtl_pm4_transport t, uint64_t va_low, uint64_t va_high,
                         uint64_t timeout_ns)
{
    if (!rt) return -1;
    memset(rt, 0, sizeof *rt);
    rt_stats_reset(&rt->stats);
    if (!t.bo_alloc || !t.bo_free || !t.ctx_create || !t.submit_ib || !t.wait_seq) return -1;

    rt->t = t;
    rt->timeout_ns = timeout_ns ? timeout_ns : 2000000000ull;
    nvmtl_native_arena_init(&rt->arena, va_low, va_high);
    nvmtl_native_poison_reset(&rt->poison);

    uint32_t ctx = 0;
    if (!t.ctx_create(t.ctx, &ctx)) return -1;
    rt->ctx_id = ctx;

    /* The IB BO: 64 KiB, 4 KiB aligned, GTT. The transport returns its GPU VA, which is inside the arena range by
     * construction. The CPU side of that BO is handed in by the caller through nvmtl_native_rt_set_ib: a test
     * passes its own array, the live adapter passes the IOConnectMapMemory64 pointer. Keeping the two separate is
     * what lets the mock capture by VA while a test still reads the exact bytes. */
    uint32_t handle = 0;
    uint64_t va = 0, size = 0;
    if (!t.bo_alloc(t.ctx, (uint64_t)NVMTL_NATIVE_RT_IB_DWORDS * 4u, 4096u, 0, &handle, &va, &size) ||
        !handle || !va || !size) {
        return -1;
    }
    rt->ib_handle = handle;
    rt->ib_gpu_va = va;
    rt->ib_capacity_dwords = (size_t)(size / 4u);
    if (rt->ib_capacity_dwords > NVMTL_NATIVE_RT_IB_DWORDS) rt->ib_capacity_dwords = NVMTL_NATIVE_RT_IB_DWORDS;
    if (!nvmtl_native_arena_add(&rt->arena, handle, va, size, NULL)) {
        (void)t.bo_free(t.ctx, handle);
        return -1;
    }
    rt->opened = 1;
    return 0;
}

void nvmtl_native_rt_close(nvmtl_native_rt *rt)
{
    if (!rt) return;
    if (rt->opened) {
        for (uint32_t i = 0; i < rt->arena.n; i++) {
            if (rt->arena.bo[i].live && rt->t.bo_free)
                (void)rt->t.bo_free(rt->t.ctx, rt->arena.bo[i].handle);
            rt->arena.bo[i].live = 0;
        }
        rt->opened = 0;
    }
    rt->ib = NULL;
    rt->ib_handle = 0;
    rt->ib_gpu_va = 0;
    rt->ib_capacity_dwords = 0;
    rt->n_stages = 0;
}

/* The IB's CPU storage is owned by the caller (a test's static array, or the driver's mapping of the IB BO). The
 * runtime writes the encoded dwords here; the transport is told the GPU VA, which is what actually reaches the
 * CP. Handing them in separately is what lets the mock capture by VA while a test still reads the bytes. */
void nvmtl_native_rt_set_ib(nvmtl_native_rt *rt, uint32_t *storage, size_t capacity_dwords)
{
    if (!rt) return;
    rt->ib = storage;
    if (capacity_dwords && capacity_dwords < rt->ib_capacity_dwords) rt->ib_capacity_dwords = capacity_dwords;
}

/* ---- staging ----------------------------------------------------------------------------------------------------- */

uint64_t nvmtl_native_rt_bda(const nvmtl_native_rt *rt, const void *host)
{
    if (!rt || !host) return 0;
    for (uint32_t i = 0; i < rt->n_stages; i++)
        if (rt->stage[i].host == host && rt->stage_bo[i].live) return rt->stage_bo[i].gpu_va;
    return 0;
}

static nvmtl_native_stage *rt_find_stage(nvmtl_native_rt *rt, const void *host)
{
    if (!rt || !host) return NULL;
    for (uint32_t i = 0; i < rt->n_stages; i++)
        if (rt->stage[i].host == host) return &rt->stage[i];
    return NULL;
}

int nvmtl_native_rt_stage(nvmtl_native_rt *rt, const nvmtl_native_stage *s)
{
    if (!rt || !s || !s->host || !s->size) return -1;
    if (!rt->opened) return -1;

    /* Register the RADV address as poison FIRST, so it can never be admitted even if the arena range happens to
     * cover it. A host buffer with no RADV address (not yet placed) registers nothing. */
    if (s->vmid_a) {
        int overflow = 0;
        if (!nvmtl_native_poison_add(&rt->poison, s->vmid_a, (uint64_t)s->size, &overflow)) {
            if (overflow) return -1;   /* a full poison list must fall back, never run blind */
        }
    }

    /* Reuse an existing staging BO for the same host pointer and size. */
    nvmtl_native_stage *have = rt_find_stage(rt, s->host);
    if (have) {
        if (have->size != s->size) return -1;   /* a re-staged buffer of a different size is refused, not grown */
        have->input = s->input;
        have->output = s->output;
        if (s->vmid_a && !have->vmid_a) have->vmid_a = s->vmid_a;
        return 0;
    }

    if (rt->n_stages >= NVMTL_NATIVE_RT_MAX_STAGE) return -1;

    uint32_t handle = 0;
    uint64_t va = 0, size = 0;
    /* GTT + CPU accessible: the staging copy runs on the host, so the BO must be host-mapped. 256-byte aligned to
     * match the ISA rule and to keep the BDA pairs naturally aligned. */
    if (!rt->t.bo_alloc(rt->t.ctx, (uint64_t)s->size, 256u, 0, &handle, &va, &size) || !handle || !va || !size)
        return -2;
    if (!nvmtl_native_arena_add(&rt->arena, handle, va, size, NULL)) {
        (void)rt->t.bo_free(rt->t.ctx, handle);
        return -2;
    }

    nvmtl_native_bo *bo = nvmtl_native_arena_find(&rt->arena, handle);
    rt->stage[rt->n_stages] = *s;
    rt->stage_bo[rt->n_stages] = bo ? *bo : (nvmtl_native_bo){0};
    rt->stage_bo[rt->n_stages].handle = handle;
    rt->stage_bo[rt->n_stages].gpu_va = va;
    rt->stage_bo[rt->n_stages].size = size;
    rt->stage_bo[rt->n_stages].live = 1;
    rt->n_stages++;
    return 0;
}

/* The transport maps the BO's CPU pages; the mock does not model a map, so a test that wants to read the staged
 * bytes back sets the map through nvmtl_native_rt_set_stage_map. The runtime copies through it. */
void nvmtl_native_rt_set_stage_map(nvmtl_native_rt *rt, const void *host, void *map)
{
    if (!rt || !host) return;
    for (uint32_t i = 0; i < rt->n_stages; i++) {
        if (rt->stage[i].host != host) continue;
        rt->stage_bo[i].host = map;
        /* Mirror into the arena entry so nvmtl_native_arena_owner sees the same mapping. */
        nvmtl_native_bo *b = nvmtl_native_arena_find(&rt->arena, rt->stage_bo[i].handle);
        if (b) b->host = map;
        return;
    }
}

static void rt_stage_in(nvmtl_native_rt *rt)
{
    for (uint32_t i = 0; i < rt->n_stages; i++) {
        const nvmtl_native_stage *s = &rt->stage[i];
        if (!s->input || !s->host) continue;
        void *dst = rt->stage_bo[i].host;
        if (!dst) continue;   /* no map: the mock models the copy as a no-op, the live adapter always maps */
        size_t n = s->size < rt->stage_bo[i].size ? s->size : (size_t)rt->stage_bo[i].size;
        memcpy(dst, s->host, n);
        rt->stats.bytes_staged_in += n;
    }
}

static void rt_stage_out(nvmtl_native_rt *rt)
{
    for (uint32_t i = 0; i < rt->n_stages; i++) {
        const nvmtl_native_stage *s = &rt->stage[i];
        if (!s->output || !s->host) continue;
        const void *src = rt->stage_bo[i].host;
        if (!src) continue;
        size_t n = s->size < rt->stage_bo[i].size ? s->size : (size_t)rt->stage_bo[i].size;
        memcpy((void *)s->host, src, n);
        rt->stats.bytes_staged_out += n;
    }
}

/* ---- the address gate over one dispatch's BDA words --------------------------------------------------------------- */

static nvmtl_native_fallback rt_check_dispatch_addresses(const nvmtl_native_rt *rt,
                                                         const nvmtl_native_dispatch_rec *r)
{
    /* Only the leading 64-bit BDA pairs are addresses the encoder split from pointers. The rest of user_data is
     * scalars (a count, a stride), which the whole-IB poison scan covers without mistaking them for addresses. */
    if (!r->n_bda_user_data) return NVMTL_NATIVE_OK;
    if (r->n_bda_user_data > r->d.n_user_data) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
    if (r->n_bda_user_data & 1u) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
    for (uint32_t i = 0; i + 1 < r->n_bda_user_data; i += 2) {
        const uint64_t va = (uint64_t)r->d.user_data[i] | ((uint64_t)r->d.user_data[i + 1] << 32);
        /* A zero BDA is legal only where the caller meant "no buffer"; the encoder already refused a null it
         * needed. allow_zero = 1 keeps a legitimately absent optional binding encodable. */
        const nvmtl_native_addr_verdict v = nvmtl_native_check_address(&rt->arena, &rt->poison, va, 1);
        if (v != NVMTL_NATIVE_ADDR_OK) return NVMTL_NATIVE_FALLBACK_VMID_LEAK;
    }
    return NVMTL_NATIVE_OK;
}

/* ---- commit ------------------------------------------------------------------------------------------------------ */

void nvmtl_native_rt_note_fallback(nvmtl_native_rt *rt, nvmtl_native_fallback why)
{
    if (!rt) return;
    rt->stats.radv_fallbacks++;
    if (why < NVMTL_NATIVE_FALLBACK_REASON_COUNT) rt->stats.fallback_reason[why]++;
    if (why == NVMTL_NATIVE_FALLBACK_VMID_LEAK) rt->stats.vmid_refusals++;
}

nvmtl_pm4_status nvmtl_native_rt_commit(nvmtl_native_rt *rt, const nvmtl_native_dispatch_rec *dispatches,
                                        uint32_t n_dispatches, size_t *out_ib_dwords)
{
    if (out_ib_dwords) *out_ib_dwords = 0;
    if (!rt || !rt->opened) return NVMTL_PM4_ERR_STATE;
    if (!dispatches || n_dispatches == 0) return NVMTL_PM4_ERR_ARG;
    if (n_dispatches > NVMTL_NATIVE_RT_MAX_DISPATCH) return NVMTL_PM4_ERR_ARG;
    if (!rt->ib || rt->ib_capacity_dwords < 2) return NVMTL_PM4_ERR_STATE;

    rt->stats.commits++;

    /* 1. Every dispatch must be encodable before anything is written or copied. */
    for (uint32_t i = 0; i < n_dispatches; i++) {
        if (nvmtl_pm4_stage1c_validate(&dispatches[i].d) != NVMTL_PM4_OK) {
            nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return NVMTL_PM4_ERR_STATE;
        }
    }

    /* 2. The address gate over every BDA word the encoder will write. */
    for (uint32_t i = 0; i < n_dispatches; i++) {
        const nvmtl_native_fallback why = rt_check_dispatch_addresses(rt, &dispatches[i]);
        if (why != NVMTL_NATIVE_OK) {
            nvmtl_native_rt_note_fallback(rt, why);
            return NVMTL_PM4_ERR_STATE;
        }
    }

    /* 3. Inputs host -> VMID B. */
    rt_stage_in(rt);

    /* 4. Encode the batch into the IB. */
    nvmtl_pm4_batch b;
    nvmtl_pm4_status st = nvmtl_pm4_batch_begin(&b, rt->ib, rt->ib_capacity_dwords);
    if (st != NVMTL_PM4_OK) { nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING); return st; }

    for (uint32_t i = 0; i < n_dispatches; i++) {
        nvmtl_pm4_bda_dispatch d;
        memset(&d, 0, sizeof d);
        d.d = dispatches[i].d;
        d.need_barrier = dispatches[i].need_barrier;
        d.same_pipeline = dispatches[i].same_pipeline;
        st = nvmtl_pm4_batch_append_dispatch_bda(&b, &d, d.need_barrier);
        if (st != NVMTL_PM4_OK) {
            nvmtl_pm4_batch_abort(&b);
            nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
            return st == NVMTL_PM4_ERR_OVERFLOW ? st : NVMTL_PM4_ERR_STATE;
        }
    }

    size_t ib_dwords = 0;
    st = nvmtl_pm4_batch_end(&b, &ib_dwords);   /* runs the CP packet-walk gate over the whole IB */
    if (st != NVMTL_PM4_OK) {
        nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        return st;
    }

    /* 5. The whole-IB poison scan: the last line of defence. It does not trust step 2; it reads the dwords the
     *    encoder actually emitted and refuses if a VMID A address survived into the stream. */
    {
        size_t bad_at = 0;
        if (nvmtl_native_ib_scan_poison(rt->ib, ib_dwords, &rt->poison, &bad_at)) {
            nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_VMID_LEAK);
            return NVMTL_PM4_ERR_STATE;
        }
    }

    /* 6. ONE submit, one fence. */
    uint64_t seqno = 0;
    if (!rt->t.submit_ib(rt->t.ctx, rt->ctx_id, rt->ib_gpu_va, (uint32_t)ib_dwords, NVMTL_PM4_IP_COMPUTE, &seqno)) {
        nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);
        return NVMTL_PM4_ERR_TRANSPORT;
    }
    int retired = 0;
    if (!rt->t.wait_seq(rt->t.ctx, seqno, rt->timeout_ns, &retired) || !retired) {
        nvmtl_native_rt_note_fallback(rt, NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);
        return NVMTL_PM4_ERR_TRANSPORT;
    }

    /* 7. Outputs VMID B -> host, so the CPU map and any later RADV pass see the same bytes. */
    rt_stage_out(rt);

    rt->stats.native_submits++;
    rt->stats.dispatches_native += n_dispatches;
    if (out_ib_dwords) *out_ib_dwords = ib_dwords;
    return NVMTL_PM4_OK;
}
