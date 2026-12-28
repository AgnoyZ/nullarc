/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_cmdsched.c - Pure C11 standalone GFX + Compute multi-queue command scheduler.
 *
 * Owns two independent rings (GFX / COMPUTE), 64-bit timeline sequences, per-queue fence BOs,
 * PM4 Type-3 IB validation, trailing 64-bit EOP RELEASE_MEM emission, BO pinning/deferred release,
 * bounded FIFO retirement queues, and fail-closed hang diagnostics / quarantine.
 */
#include "nvmtl_native_cmdsched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal types -------------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t in_use;
    uint64_t assigned_seq;
    uint64_t ib_va;
    uint32_t ib_dwords;
} nvmtl_sched_slot;

typedef struct {
    uint64_t seq;
    uint64_t ib_va;
    uint64_t submit_id;
    uint32_t ib_dwords;
    uint32_t slot_index;
    uint32_t n_pinned;
    uint32_t _pad;
    uint64_t pinned[NVMTL_NATIVE_SCHED_MAX_PINNED_BOS];
    nvmtl_native_submit_cb callback;
    void *user_ctx;
} nvmtl_sched_retire;

typedef struct {
    nvmtl_native_queue_kind kind;
    uint64_t fence_bo_handle;
    uint64_t fence_va;
    uint64_t ring_bo_handle;
    uint64_t ring_va;
    void *ring_cpu;
    uint64_t ring_bytes;
    uint32_t slot_count;
    uint32_t stride_bytes;
    uint32_t max_ib_dwords;

    uint64_t last_submitted_seq;
    uint64_t completed_seq;
    uint32_t consecutive_timeouts;
    uint32_t next_slot;
    uint64_t ring_wraps;

    nvmtl_sched_slot *slots;
    nvmtl_sched_retire *retire;
    uint32_t retire_depth;
    uint32_t retire_head;
    uint32_t retire_count;
} nvmtl_sched_queue;

struct nvmtl_native_cmdsched {
    nvmtl_native_device *device;
    nvmtl_native_cmdsched_config cfg; /* resolved values */
    nvmtl_native_cmdsched_stats stats;
    nvmtl_sched_queue queues[NVMTL_NATIVE_QUEUE_COUNT];
    int quarantined;
    int diag_valid;
    nvmtl_native_hang_diag diag;
    nvmtl_native_gfx11_guardrail_policy guardrail_policy;
};

static int sched_validate_pm4_ib(const uint32_t *ib, uint32_t dwords);
static int sched_ib_has_coherency_packet(const uint32_t *ib,uint32_t dwords){uint32_t p=0;while(p<dwords){uint32_t h=ib[p],op=(h>>8)&0xFFu,c=(h>>16)&0x3FFFu;if(op==NVMTL_NATIVE_PM4_OP_ACQUIRE_MEM||op==NVMTL_NATIVE_PM4_OP_RELEASE_MEM)return 1;p+=c+2u;}return 0;}

nvmtl_native_status nvmtl_native_cmdsched_validate_guardrails(
    const nvmtl_native_gfx11_guardrail_policy *policy,
    const nvmtl_native_guardrail_submission *sub, const uint32_t *ib, uint32_t ib_dwords)
{
    if (!policy || !sub || !ib || ib_dwords == 0u) return NVMTL_NATIVE_ERR_INVALID;
    if (!sched_validate_pm4_ib(ib, ib_dwords)) return (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_PM4;
    if (sub->is_compute) {
        if ((sub->wave_size != 32u && sub->wave_size != 64u) || (policy->enforce_wave32_interlock && sub->wave_size != 32u)) return (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_WAVE32;
        uint32_t max_threads = policy->max_threads_per_group ? policy->max_threads_per_group : 1024u;
        if (sub->threads_per_group == 0u || sub->threads_per_group > max_threads ||
            sub->grid_x == 0u || sub->grid_y == 0u || sub->grid_z == 0u) return (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_DISPATCH;
        uint32_t waves = (sub->threads_per_group + sub->wave_size - 1u) / sub->wave_size;
        if (policy->max_waves > 0u && waves > policy->max_waves) return (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_DISPATCH;
    }
    if (!sched_validate_pm4_ib(ib, ib_dwords)) return (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_PM4;
    if (policy->enforce_uma_coherency) {
        if (sub->n_bo_gpuvas > 0u && !sub->bo_gpuvas) return NVMTL_NATIVE_ERR_INVALID;
        for (uint32_t i = 0u; i < sub->n_bo_gpuvas; i++)
            if (sub->bo_gpuvas[i] >= 0x100000000ull && (!sub->has_coherency_packet || !sched_ib_has_coherency_packet(ib, ib_dwords))) return (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_UMA_COH;
    }
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_cmdsched_set_guardrails(
    nvmtl_native_cmdsched *sched, const nvmtl_native_gfx11_guardrail_policy *policy)
{
    if (!sched || !policy || policy->max_threads_per_group > 1024u) return NVMTL_NATIVE_ERR_INVALID;
    sched->guardrail_policy = *policy;
    return NVMTL_NATIVE_OK;
}

/* ---- Small helpers --------------------------------------------------------------------------------------------- */

static int sched_fence_va_ok(uint64_t va)
{
    if (va == 0ull || (va & (NVMTL_NATIVE_FENCE_ALIGN - 1ull)) != 0ull) return 0;
    if (!nvmtl_native_va_is_canonical_48(va)) return 0;
    if (va > UINT64_MAX - NVMTL_NATIVE_FENCE_ALIGN) return 0;
    uint64_t end = va + NVMTL_NATIVE_FENCE_ALIGN;
    if ((va >> 47) == 0ull && end > NVMTL_NATIVE_VA_LOW_LIMIT) return 0;
    return 1;
}

/* Generic GFX11 PM4 Type-3 framing sanity walk over the user IB (trailing EOP fence appended separately). */
static int sched_validate_pm4_ib(const uint32_t *ib, uint32_t dwords)
{
    if (!ib || dwords == 0u) return 0;
    uint32_t pos = 0u;
    while (pos < dwords) {
        uint32_t h = ib[pos];
        uint32_t type = (h >> 30) & 0x3u;
        if (type != NVMTL_NATIVE_PM4_TYPE3) return 0;
        uint32_t op = (h >> 8) & 0xFFu;
        uint32_t count = (h >> 16) & 0x3FFFu;
        if (op == 0u) return 0; /* reserved opcode */
        /* Max-count NOP terminator consumes to the end of the buffer and would swallow the trailing fence. */
        if (op == NVMTL_NATIVE_PM4_OP_NOP && count == 0x3FFFu) return 0;
        uint32_t payload = count + 1u; /* field encodes payload dwords minus one */
        size_t next = (size_t)pos + 1u + (size_t)payload;
        if (next > (size_t)dwords) return 0;
        pos = (uint32_t)next;
    }
    return 1;
}

const char *nvmtl_native_hang_reason_name(nvmtl_native_hang_reason reason)
{
    switch (reason) {
    case NVMTL_NATIVE_HANG_REASON_NONE:            return "NONE";
    case NVMTL_NATIVE_HANG_REASON_WAIT_TIMEOUT:    return "WAIT_TIMEOUT";
    case NVMTL_NATIVE_HANG_REASON_TRANSPORT_ERROR: return "TRANSPORT_ERROR";
    case NVMTL_NATIVE_HANG_REASON_DEVICE_LOST:     return "DEVICE_LOST";
    case NVMTL_NATIVE_HANG_REASON_EXPLICIT:        return "EXPLICIT";
    default:                                       return "UNKNOWN";
    }
}

static const char *sched_hang_text(nvmtl_native_hang_reason reason)
{
    switch (reason) {
    case NVMTL_NATIVE_HANG_REASON_WAIT_TIMEOUT:
        return "consecutive wait_seq timeouts exceeded threshold";
    case NVMTL_NATIVE_HANG_REASON_TRANSPORT_ERROR:
        return "fatal transport error observing queue";
    case NVMTL_NATIVE_HANG_REASON_DEVICE_LOST:
        return "device already quarantined";
    case NVMTL_NATIVE_HANG_REASON_EXPLICIT:
        return "explicit scheduler quarantine request";
    case NVMTL_NATIVE_HANG_REASON_NONE:
    default:
        return "no fault";
    }
}

static void sched_fill_diag(nvmtl_native_cmdsched *s, nvmtl_sched_queue *q,
                            uint64_t target_seq, uint64_t timeout_ns,
                            nvmtl_native_hang_reason reason, nvmtl_native_status fail_status)
{
    nvmtl_native_hang_diag d;
    memset(&d, 0, sizeof(d));
    d.queue_kind = q->kind;
    d.wait_target_seq = target_seq;
    d.last_submitted_seq = q->last_submitted_seq;
    d.last_completed_seq = q->completed_seq;
    d.consecutive_timeouts = q->consecutive_timeouts;
    d.timeout_threshold = s->cfg.hang_timeout_threshold;
    d.timeout_ns = timeout_ns;
    d.failure_status = fail_status;
    d.failure_reason = reason;
    snprintf(d.failure_reason_text, sizeof(d.failure_reason_text), "%s", sched_hang_text(reason));

    /* Choose the stuck submission: exact target if pending, otherwise the oldest pending retirement. */
    uint32_t pending_pins = 0u;
    const nvmtl_sched_retire *stuck = NULL;
    if (q->retire && q->retire_depth > 0u) {
        for (uint32_t i = 0; i < q->retire_count; i++) {
            uint32_t idx = (q->retire_head + i) % q->retire_depth;
            const nvmtl_sched_retire *e = &q->retire[idx];
            if (pending_pins <= UINT32_MAX - e->n_pinned) pending_pins += e->n_pinned;
            if (!stuck) stuck = e;
            if (target_seq != 0ull && e->seq == target_seq) stuck = e;
        }
    }
    d.pending_pinned_total = pending_pins;
    if (stuck) {
        d.stuck_submit_seq = stuck->seq;
        d.stuck_ib_va = stuck->ib_va;
        d.stuck_ib_dwords = stuck->ib_dwords;
        d.stuck_ib_slot = stuck->slot_index;
        d.pinned_bo_count = stuck->n_pinned;
    } else if (q->slots && q->slot_count > 0u) {
        /* Fallback: scan live slots for the oldest unfinished sequence. */
        uint64_t best_seq = UINT64_MAX;
        uint32_t best_idx = 0u;
        for (uint32_t i = 0u; i < q->slot_count; i++) {
            if (q->slots[i].in_use && q->slots[i].assigned_seq < best_seq) {
                best_seq = q->slots[i].assigned_seq;
                best_idx = i;
            }
        }
        if (best_seq != UINT64_MAX) {
            d.stuck_submit_seq = best_seq;
            d.stuck_ib_va = q->slots[best_idx].ib_va;
            d.stuck_ib_dwords = q->slots[best_idx].ib_dwords;
            d.stuck_ib_slot = best_idx;
        } else {
            d.stuck_submit_seq = target_seq;
        }
    } else {
        d.stuck_submit_seq = target_seq;
    }
    if (!s->diag_valid) {
        s->diag = d;
        s->diag_valid = 1;
    }
}

static void sched_latch_quarantine(nvmtl_native_cmdsched *s, nvmtl_sched_queue *q,
                                   uint64_t target_seq, uint64_t timeout_ns,
                                   nvmtl_native_hang_reason reason, nvmtl_native_status fail_status,
                                   uint32_t device_reason_code, int notify_device)
{
    sched_fill_diag(s, q, target_seq, timeout_ns, reason, fail_status);
    if (!s->quarantined) {
        s->quarantined = 1;
        s->stats.hang_quarantines++;
    }
    if (notify_device && !nvmtl_native_device_is_quarantined(s->device)) {
        (void)nvmtl_native_device_quarantine(s->device, q->kind, device_reason_code);
    }
}

static nvmtl_native_status sched_check_blocked(nvmtl_native_cmdsched *s, nvmtl_sched_queue *q,
                                               uint64_t target_seq)
{
    if (!s->quarantined && nvmtl_native_device_is_quarantined(s->device)) {
        sched_latch_quarantine(s, q, target_seq, 0ull, NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                               NVMTL_NATIVE_ERR_DEVICE_LOST, NVMTL_NATIVE_FAULT_REASON_NONE, 0);
    }
    if (s->quarantined || nvmtl_native_device_is_quarantined(s->device)) {
        s->stats.post_quarantine_rejects++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    return NVMTL_NATIVE_OK;
}

/* ---- EOP fence packet emitter ---------------------------------------------------------------------------------- */

nvmtl_native_status nvmtl_native_emit_eop_fence(nvmtl_native_queue_kind queue_kind,
                                                uint32_t out_dw[NVMTL_NATIVE_EOP_FENCE_DWORDS],
                                                uint64_t fence_va, uint64_t fence_seq)
{
    if (!out_dw) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    if (fence_seq == 0ull || !sched_fence_va_ok(fence_va)) return NVMTL_NATIVE_ERR_INVALID;

    out_dw[0] = NVMTL_NATIVE_RELEASE_MEM_HEADER;
    out_dw[1] = (queue_kind == NVMTL_NATIVE_QUEUE_GFX) ? NVMTL_NATIVE_GFX_EOP_W1 : NVMTL_NATIVE_MEC_EOP_W1;
    out_dw[2] = NVMTL_NATIVE_EOP_W2;
    out_dw[3] = (uint32_t)(fence_va & 0xFFFFFFFFull);
    out_dw[4] = (uint32_t)(fence_va >> 32);
    out_dw[5] = (uint32_t)(fence_seq & 0xFFFFFFFFull);
    out_dw[6] = (uint32_t)(fence_seq >> 32);
    out_dw[7] = 0u;
    return NVMTL_NATIVE_OK;
}

/* ---- Retirement & polling -------------------------------------------------------------------------------------- */

static void sched_retire_completed(nvmtl_native_cmdsched *s, nvmtl_sched_queue *q,
                                   uint32_t *out_retired, uint32_t *out_callbacks)
{
    while (q->retire_count > 0u) {
        uint32_t head_idx = q->retire_head;
        if (q->retire[head_idx].seq > q->completed_seq) break;

        nvmtl_sched_retire ent = q->retire[head_idx];
        memset(&q->retire[head_idx], 0, sizeof(q->retire[head_idx]));
        q->retire_head = (q->retire_head + 1u) % q->retire_depth;
        q->retire_count--;

        if (ent.slot_index < q->slot_count && q->slots) {
            nvmtl_sched_slot *slot = &q->slots[ent.slot_index];
            if (!slot->in_use || slot->assigned_seq != ent.seq) {
                s->stats.retire_slot_errors++;
            } else {
                slot->in_use = 0u;
                slot->assigned_seq = 0ull;
                slot->ib_va = 0ull;
                slot->ib_dwords = 0u;
            }
        } else {
            s->stats.retire_slot_errors++;
        }

        uint32_t npin = ent.n_pinned;
        if (npin > NVMTL_NATIVE_SCHED_MAX_PINNED_BOS) npin = NVMTL_NATIVE_SCHED_MAX_PINNED_BOS;
        for (uint32_t i = 0u; i < npin; i++) {
            nvmtl_native_status urc = nvmtl_native_device_bo_unpin(s->device, ent.pinned[i]);
            if (urc == NVMTL_NATIVE_OK) s->stats.pins_released++;
            else s->stats.retire_unpin_errors++;
        }

        s->stats.completed_submissions++;
        if (out_retired) (*out_retired)++;

        nvmtl_native_submit_cb cb = ent.callback;
        if (cb) {
            s->stats.callbacks_invoked++;
            if (out_callbacks) (*out_callbacks)++;
            cb(ent.user_ctx, q->kind, ent.seq, NVMTL_NATIVE_OK);
        }
    }
}

static nvmtl_native_status sched_poll_queue(nvmtl_native_cmdsched *s, nvmtl_sched_queue *q,
                                            uint32_t *out_retired, uint32_t *out_callbacks)
{
    uint64_t observed = 0ull;
    nvmtl_native_status rc = nvmtl_native_device_query_fence(s->device, q->kind, q->fence_va, &observed);
    if (rc != NVMTL_NATIVE_OK) {
        if (rc == NVMTL_NATIVE_ERR_DEVICE_LOST || nvmtl_native_device_is_quarantined(s->device)) {
            sched_latch_quarantine(s, q, 0ull, 0ull, NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                                   NVMTL_NATIVE_ERR_DEVICE_LOST, NVMTL_NATIVE_FAULT_REASON_TRANSPORT, 0);
            return NVMTL_NATIVE_ERR_DEVICE_LOST;
        }
        return rc;
    }
    if (observed > q->last_submitted_seq) observed = q->last_submitted_seq;
    if (observed > q->completed_seq) {
        q->completed_seq = observed;
        q->consecutive_timeouts = 0u;
    }
    sched_retire_completed(s, q, out_retired, out_callbacks);
    return NVMTL_NATIVE_OK;
}

/* ---- Scheduler lifecycle --------------------------------------------------------------------------------------- */

nvmtl_native_status nvmtl_native_cmdsched_create(const nvmtl_native_cmdsched_config *cfg,
                                                 nvmtl_native_cmdsched **out_sched)
{
    if (out_sched) *out_sched = NULL;
    if (!cfg || !out_sched || !cfg->device) return NVMTL_NATIVE_ERR_INVALID;
    if (cfg->flags != 0u) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_native_device *dev = cfg->device;
    if (nvmtl_native_device_is_quarantined(dev)) return NVMTL_NATIVE_ERR_DEVICE_LOST;

    nvmtl_native_device_caps caps;
    nvmtl_native_status rc = nvmtl_native_device_query_caps(dev, &caps);
    if (rc != NVMTL_NATIVE_OK) return rc;

    uint32_t slots = cfg->ring_slot_count ? cfg->ring_slot_count : NVMTL_NATIVE_SCHED_DEFAULT_RING_SLOTS;
    if (slots == 0u || slots > NVMTL_NATIVE_SCHED_MAX_RING_SLOTS) return NVMTL_NATIVE_ERR_INVALID;

    uint32_t max_ib = cfg->max_ib_dwords;
    if (max_ib == 0u) {
        max_ib = NVMTL_NATIVE_SCHED_DEFAULT_MAX_IB_DWORDS;
        if (max_ib > caps.max_ib_dwords) max_ib = caps.max_ib_dwords;
    }
    if (max_ib < 16u || max_ib > caps.max_ib_dwords ||
        max_ib > NVMTL_NATIVE_MAX_IB_DWORDS_CAP) {
        return NVMTL_NATIVE_ERR_INVALID;
    }

    uint32_t max_pinned = cfg->max_pinned_bos ? cfg->max_pinned_bos : NVMTL_NATIVE_SCHED_DEFAULT_PINNED_BOS;
    if (max_pinned == 0u || max_pinned > NVMTL_NATIVE_SCHED_MAX_PINNED_BOS) return NVMTL_NATIVE_ERR_INVALID;

    uint32_t depth = cfg->retire_depth ? cfg->retire_depth : slots;
    if (depth == 0u || depth > NVMTL_NATIVE_SCHED_MAX_RETIRE_DEPTH || depth < slots)
        return NVMTL_NATIVE_ERR_INVALID;

    uint32_t threshold = cfg->hang_timeout_threshold ? cfg->hang_timeout_threshold
                                                     : NVMTL_NATIVE_SCHED_DEFAULT_HANG_THRESHOLD;
    if (threshold == 0u || threshold > 1024u) return NVMTL_NATIVE_ERR_INVALID;

    uint64_t timeout_ns = cfg->default_timeout_ns ? cfg->default_timeout_ns
                                                  : NVMTL_NATIVE_SCHED_DEFAULT_TIMEOUT_NS;

    uint64_t stride = ((uint64_t)max_ib * 4ull + (NVMTL_NATIVE_IB_SLOT_ALIGN_DWORDS * 4ull - 1ull)) &
                      ~(uint64_t)(NVMTL_NATIVE_IB_SLOT_ALIGN_DWORDS * 4ull - 1ull);
    if (stride == 0ull || stride > UINT32_MAX) return NVMTL_NATIVE_ERR_OVERFLOW;
    uint64_t ring_bytes = (uint64_t)slots * stride;
    if (ring_bytes == 0ull) return NVMTL_NATIVE_ERR_OVERFLOW;
    /* Match the device BO size (aligned up to page granularity) so queue info reports the real reservation. */
    uint64_t page = caps.page_size_bytes ? (uint64_t)caps.page_size_bytes : NVMTL_NATIVE_PAGE_SIZE;
    if (page < NVMTL_NATIVE_PAGE_SIZE) page = NVMTL_NATIVE_PAGE_SIZE;
    if (ring_bytes > UINT64_MAX - (page - 1ull)) return NVMTL_NATIVE_ERR_OVERFLOW;
    ring_bytes = (ring_bytes + page - 1ull) & ~(page - 1ull);

    nvmtl_native_cmdsched *s = (nvmtl_native_cmdsched *)calloc(1, sizeof(*s));
    if (!s) return NVMTL_NATIVE_ERR_NOMEM;

    s->device = dev;
    s->cfg = *cfg;
    s->cfg.ring_slot_count = slots;
    s->cfg.max_ib_dwords = max_ib;
    s->cfg.max_pinned_bos = max_pinned;
    s->cfg.retire_depth = depth;
    s->cfg.hang_timeout_threshold = threshold;
    s->cfg.default_timeout_ns = timeout_ns;

    for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
        nvmtl_sched_queue *q = &s->queues[qi];
        q->kind = (nvmtl_native_queue_kind)qi;
        q->slot_count = slots;
        q->stride_bytes = (uint32_t)stride;
        q->max_ib_dwords = max_ib;
        q->ring_bytes = ring_bytes;
        q->retire_depth = depth;

        q->slots = (nvmtl_sched_slot *)calloc(slots, sizeof(*q->slots));
        q->retire = (nvmtl_sched_retire *)calloc(depth, sizeof(*q->retire));
        if (!q->slots || !q->retire) {
            rc = NVMTL_NATIVE_ERR_NOMEM;
            goto fail;
        }

        nvmtl_native_bo_info finfo;
        rc = nvmtl_native_device_bo_alloc(dev, NVMTL_NATIVE_PAGE_SIZE, NVMTL_NATIVE_PAGE_SIZE,
                                          NVMTL_NATIVE_BO_RING, &q->fence_bo_handle, &finfo);
        if (rc != NVMTL_NATIVE_OK) goto fail;
        q->fence_va = finfo.gpu_va;

        nvmtl_native_bo_info rinfo;
        rc = nvmtl_native_device_bo_alloc(dev, ring_bytes, NVMTL_NATIVE_PAGE_SIZE,
                                          NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_RING,
                                          &q->ring_bo_handle, &rinfo);
        if (rc != NVMTL_NATIVE_OK) goto fail;
        q->ring_va = rinfo.gpu_va;
        q->ring_cpu = rinfo.cpu_ptr;
        if (!q->ring_cpu ||
            (q->ring_va & (uint64_t)(NVMTL_NATIVE_IB_SLOT_ALIGN_DWORDS * 4u - 1u)) != 0ull ||
            (q->stride_bytes % (NVMTL_NATIVE_IB_SLOT_ALIGN_DWORDS * 4u)) != 0u) {
            rc = NVMTL_NATIVE_ERR_TRANSPORT;
            goto fail;
        }
        if (!sched_fence_va_ok(q->fence_va)) {
            rc = NVMTL_NATIVE_ERR_TRANSPORT;
            goto fail;
        }
    }

    *out_sched = s;
    return NVMTL_NATIVE_OK;

fail:
    for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
        nvmtl_sched_queue *q = &s->queues[qi];
        if (q->ring_bo_handle) {
            (void)nvmtl_native_device_bo_unref(dev, q->ring_bo_handle);
            q->ring_bo_handle = 0ull;
        }
        if (q->fence_bo_handle) {
            (void)nvmtl_native_device_bo_unref(dev, q->fence_bo_handle);
            q->fence_bo_handle = 0ull;
        }
        free(q->slots);
        free(q->retire);
    }
    free(s);
    *out_sched = NULL;
    return rc;
}

void nvmtl_native_cmdsched_destroy(nvmtl_native_cmdsched *sched)
{
    if (!sched) return;
    nvmtl_native_device *dev = sched->device;
    for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
        nvmtl_sched_queue *q = &sched->queues[qi];
        if (dev && q->retire && q->retire_depth > 0u) {
            /* Release every pending pin exactly once; pending callbacks are cancelled. */
            for (uint32_t i = 0u; i < q->retire_count; i++) {
                uint32_t idx = (q->retire_head + i) % q->retire_depth;
                nvmtl_sched_retire *ent = &q->retire[idx];
                uint32_t npin = ent->n_pinned;
                if (npin > NVMTL_NATIVE_SCHED_MAX_PINNED_BOS) npin = NVMTL_NATIVE_SCHED_MAX_PINNED_BOS;
                for (uint32_t j = 0u; j < npin; j++) {
                    nvmtl_native_status urc = nvmtl_native_device_bo_unpin(dev, ent->pinned[j]);
                    if (urc == NVMTL_NATIVE_OK) sched->stats.pins_released++;
                    else sched->stats.retire_unpin_errors++;
                }
                ent->n_pinned = 0u;
            }
            q->retire_count = 0u;
            q->retire_head = 0u;
        }
        if (dev) {
            if (q->ring_bo_handle) {
                (void)nvmtl_native_device_bo_unref(dev, q->ring_bo_handle);
                q->ring_bo_handle = 0ull;
            }
            if (q->fence_bo_handle) {
                (void)nvmtl_native_device_bo_unref(dev, q->fence_bo_handle);
                q->fence_bo_handle = 0ull;
            }
        }
        free(q->slots);
        q->slots = NULL;
        free(q->retire);
        q->retire = NULL;
    }
    memset(sched, 0, sizeof(*sched));
    free(sched);
}

/* ---- Submission ------------------------------------------------------------------------------------------------ */

nvmtl_native_status nvmtl_native_cmdsched_submit(nvmtl_native_cmdsched *sched,
                                                 const nvmtl_native_submit_desc *desc,
                                                 uint64_t *out_seq)
{
    if (out_seq) *out_seq = 0ull;
    if (!sched || !desc || !out_seq) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)desc->queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;

    nvmtl_sched_queue *q = &sched->queues[(uint32_t)desc->queue_kind];
    nvmtl_native_status brc = sched_check_blocked(sched, q, 0ull);
    if (brc != NVMTL_NATIVE_OK) {
        sched->stats.reject_quarantined++;
        sched->stats.submits_rejected++;
        return brc;
    }

    /* 1. IB presence, size and GFX11 PM4 Type-3 framing. */
    if (!desc->ib || desc->ib_dwords == 0u) {
        sched->stats.reject_empty_ib++;
        sched->stats.submits_rejected++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (q->max_ib_dwords < NVMTL_NATIVE_EOP_FENCE_DWORDS ||
        desc->ib_dwords > q->max_ib_dwords - NVMTL_NATIVE_EOP_FENCE_DWORDS) {
        sched->stats.reject_oversized_ib++;
        sched->stats.submits_rejected++;
        return NVMTL_NATIVE_ERR_OVERFLOW;
    }
    if (!sched_validate_pm4_ib(desc->ib, desc->ib_dwords)) {
        sched->stats.reject_malformed_ib++;
        sched->stats.submits_rejected++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    int policy_active = sched->guardrail_policy.enforce_wave32_interlock ||
                        sched->guardrail_policy.enforce_uma_coherency ||
                        sched->guardrail_policy.max_threads_per_group ||
                        sched->guardrail_policy.max_waves;
    if (desc->guardrails || policy_active) {
        nvmtl_native_status gr = desc->guardrails ?
            nvmtl_native_cmdsched_validate_guardrails(&sched->guardrail_policy, desc->guardrails, desc->ib, desc->ib_dwords) :
            (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_PM4;
        if (gr != NVMTL_NATIVE_OK) {
            sched->stats.guardrail_rejections++;
            sched->stats.last_guardrail_rejection = (nvmtl_native_guardrail_error)gr;
            sched->stats.submits_rejected++;
            return gr;
        }
    }

    /* 2. Referenced BO list validation (before pinning). */
    uint32_t nbo = desc->n_bo_handles;
    if (nbo > 0u && !desc->bo_handles) {
        sched->stats.reject_invalid_bo++;
        sched->stats.submits_rejected++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (nbo > sched->cfg.max_pinned_bos || nbo > NVMTL_NATIVE_SCHED_MAX_PINNED_BOS) {
        sched->stats.reject_invalid_bo++;
        sched->stats.submits_rejected++;
        return NVMTL_NATIVE_ERR_OVERFLOW;
    }
    for (uint32_t i = 0u; i < nbo; i++) {
        nvmtl_native_bo_info bi;
        nvmtl_native_status grc = nvmtl_native_device_bo_get(sched->device, desc->bo_handles[i], &bi);
        if (grc != NVMTL_NATIVE_OK) {
            if (grc == NVMTL_NATIVE_ERR_DEVICE_LOST ||
                nvmtl_native_device_is_quarantined(sched->device)) {
                sched_fill_diag(sched, q, 0ull, 0ull, NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                                NVMTL_NATIVE_ERR_DEVICE_LOST);
                if (!sched->quarantined) {
                    sched->quarantined = 1;
                    sched->stats.hang_quarantines++;
                }
                sched->stats.reject_quarantined++;
            }
            sched->stats.reject_invalid_bo++;
            sched->stats.submits_rejected++;
            return grc;
        }
    }

    /* 3. Optional cross-queue dependency wait. */
    if (desc->has_dependency) {
        if ((unsigned)desc->dep_queue >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT ||
            desc->dep_queue == desc->queue_kind || desc->dep_seq == 0ull) {
            sched->stats.reject_dependency++;
            sched->stats.submits_rejected++;
            return NVMTL_NATIVE_ERR_INVALID;
        }
        nvmtl_sched_queue *dq = &sched->queues[(uint32_t)desc->dep_queue];
        if (desc->dep_seq > dq->last_submitted_seq) {
            sched->stats.reject_dependency++;
            sched->stats.submits_rejected++;
            return NVMTL_NATIVE_ERR_INVALID;
        }
        nvmtl_native_status wrc;
        if (desc->dep_seq <= dq->completed_seq) {
            wrc = NVMTL_NATIVE_OK;
        } else {
            uint64_t dtimeout = desc->dep_timeout_ns ? desc->dep_timeout_ns
                                                     : sched->cfg.default_timeout_ns;
            wrc = nvmtl_native_cmdsched_wait_seq(sched, desc->dep_queue, desc->dep_seq, dtimeout);
        }
        if (wrc != NVMTL_NATIVE_OK) {
            sched->stats.reject_dependency++;
            sched->stats.submits_rejected++;
            if (wrc == NVMTL_NATIVE_ERR_DEVICE_LOST ||
                sched->quarantined || nvmtl_native_device_is_quarantined(sched->device)) {
                sched->stats.reject_quarantined++;
            }
            return wrc;
        }
        sched->stats.dependencies_waited++;
    }

    /* 4. Ring slot allocation with in-flight protection (never overwrite a slot until retired). */
    if (q->retire_count >= q->retire_depth) {
        sched->stats.reject_ring_full++;
        sched->stats.submits_rejected++;
        return NVMTL_NATIVE_ERR_BUSY;
    }
    uint32_t chosen = 0u;
    int found = 0;
    for (uint32_t off = 0u; off < q->slot_count; off++) {
        uint32_t idx = (q->next_slot + off) % q->slot_count;
        const nvmtl_sched_slot *slot = &q->slots[idx];
        if (!slot->in_use && slot->assigned_seq <= q->completed_seq) {
            chosen = idx;
            found = 1;
            break;
        }
    }
    if (!found) {
        sched->stats.reject_ring_full++;
        sched->stats.submits_rejected++;
        return NVMTL_NATIVE_ERR_BUSY;
    }

    /* 5. Pin referenced BOs. Roll back on any pin failure. */
    uint32_t pinned = 0u;
    for (; pinned < nbo; pinned++) {
        nvmtl_native_status prc = nvmtl_native_device_bo_pin(sched->device, desc->bo_handles[pinned]);
        if (prc != NVMTL_NATIVE_OK) {
            for (uint32_t j = 0u; j < pinned; j++)
                (void)nvmtl_native_device_bo_unpin(sched->device, desc->bo_handles[j]);
            if (prc == NVMTL_NATIVE_ERR_DEVICE_LOST ||
                nvmtl_native_device_is_quarantined(sched->device)) {
                sched_latch_quarantine(sched, q, 0ull, 0ull, NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                                       NVMTL_NATIVE_ERR_DEVICE_LOST, NVMTL_NATIVE_FAULT_REASON_TRANSPORT, 0);
                sched->stats.reject_quarantined++;
            }
            sched->stats.reject_invalid_bo++;
            sched->stats.submits_rejected++;
            return prc;
        }
    }

    /* 6. Emit IB + trailing 64-bit EOP fence into the chosen slot, then submit. */
    if (q->last_submitted_seq == UINT64_MAX) {
        for (uint32_t j = 0u; j < pinned; j++)
            (void)nvmtl_native_device_bo_unpin(sched->device, desc->bo_handles[j]);
        sched->stats.submits_rejected++;
        return NVMTL_NATIVE_ERR_OVERFLOW;
    }
    uint64_t seq = q->last_submitted_seq + 1ull;
    uint64_t slot_va = q->ring_va + (uint64_t)chosen * (uint64_t)q->stride_bytes;
    uint32_t total_dwords = desc->ib_dwords + NVMTL_NATIVE_EOP_FENCE_DWORDS;
    uint32_t *slot_dw = (uint32_t *)((uint8_t *)q->ring_cpu +
                                     (size_t)chosen * (size_t)q->stride_bytes);
    memcpy(slot_dw, desc->ib, (size_t)desc->ib_dwords * sizeof(uint32_t));
    nvmtl_native_status erc = nvmtl_native_emit_eop_fence(q->kind, slot_dw + desc->ib_dwords,
                                                          q->fence_va, seq);
    if (erc != NVMTL_NATIVE_OK) {
        for (uint32_t j = 0u; j < pinned; j++)
            (void)nvmtl_native_device_bo_unpin(sched->device, desc->bo_handles[j]);
        sched->stats.submits_rejected++;
        return erc;
    }

    uint64_t submit_id = 0ull;
    nvmtl_native_status src = nvmtl_native_device_submit_ib(sched->device, q->kind, slot_va,
                                                            total_dwords, q->fence_va, seq,
                                                            &submit_id);
    if (src != NVMTL_NATIVE_OK) {
        for (uint32_t j = 0u; j < pinned; j++)
            (void)nvmtl_native_device_bo_unpin(sched->device, desc->bo_handles[j]);
        sched->stats.submits_fail_transport++;
        sched->stats.submits_rejected++;
        if (src == NVMTL_NATIVE_ERR_DEVICE_LOST ||
            nvmtl_native_device_is_quarantined(sched->device)) {
            sched_latch_quarantine(sched, q, 0ull, 0ull, NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                                   src, NVMTL_NATIVE_FAULT_REASON_TRANSPORT, 0);
            sched->stats.reject_quarantined++;
            return NVMTL_NATIVE_ERR_DEVICE_LOST;
        }
        return src;
    }

    /* 7. Commit slot, sequence cursor, retirement entry and telemetry. */
    q->last_submitted_seq = seq;
    nvmtl_sched_slot *slot = &q->slots[chosen];
    slot->in_use = 1u;
    slot->assigned_seq = seq;
    slot->ib_va = slot_va;
    slot->ib_dwords = total_dwords;

    if (chosen < q->next_slot || chosen + 1u == q->slot_count) {
        q->ring_wraps++;
        sched->stats.ring_wraps++;
    }
    q->next_slot = (chosen + 1u) % q->slot_count;

    uint32_t tail = (q->retire_head + q->retire_count) % q->retire_depth;
    nvmtl_sched_retire *ent = &q->retire[tail];
    memset(ent, 0, sizeof(*ent));
    ent->seq = seq;
    ent->ib_va = slot_va;
    ent->submit_id = submit_id;
    ent->ib_dwords = total_dwords;
    ent->slot_index = chosen;
    ent->n_pinned = nbo;
    for (uint32_t i = 0u; i < nbo; i++) ent->pinned[i] = desc->bo_handles[i];
    ent->callback = desc->callback;
    ent->user_ctx = desc->user_ctx;
    q->retire_count++;

    sched->stats.pins_acquired += nbo;
    sched->stats.submits_ok++;
    *out_seq = seq;
    return NVMTL_NATIVE_OK;
}

/* ---- Polling, waiting and hang quarantine ---------------------------------------------------------------------- */

nvmtl_native_status nvmtl_native_cmdsched_poll_completions(nvmtl_native_cmdsched *sched,
                                                           nvmtl_native_poll_result *out_result)
{
    if (out_result) memset(out_result, 0, sizeof(*out_result));
    if (!sched) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_native_status brc = sched_check_blocked(sched, &sched->queues[0], 0ull);
    if (brc != NVMTL_NATIVE_OK) return brc;

    for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
        nvmtl_sched_queue *q = &sched->queues[qi];
        uint32_t retired = 0u;
        uint32_t cbs = 0u;
        nvmtl_native_status rc = sched_poll_queue(sched, q, &retired, &cbs);
        if (out_result) {
            if (qi == (uint32_t)NVMTL_NATIVE_QUEUE_GFX) {
                out_result->gfx_completed_seq = q->completed_seq;
                out_result->gfx_retired = retired;
            } else {
                out_result->compute_completed_seq = q->completed_seq;
                out_result->compute_retired = retired;
            }
            out_result->callbacks_invoked += cbs;
        }
        if (rc != NVMTL_NATIVE_OK) return rc;
    }
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_native_cmdsched_wait_seq(nvmtl_native_cmdsched *sched,
                                                   nvmtl_native_queue_kind queue_kind,
                                                   uint64_t target_seq, uint64_t timeout_ns)
{
    if (!sched) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_sched_queue *q = &sched->queues[(uint32_t)queue_kind];

    nvmtl_native_status brc = sched_check_blocked(sched, q, target_seq);
    if (brc != NVMTL_NATIVE_OK) return brc;

    if (target_seq == 0ull || target_seq > q->last_submitted_seq) {
        sched->stats.wait_errors++;
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (target_seq <= q->completed_seq) {
        q->consecutive_timeouts = 0u;
        sched_retire_completed(sched, q, NULL, NULL);
        sched->stats.wait_ok++;
        return NVMTL_NATIVE_OK;
    }

    uint64_t eff_timeout = timeout_ns ? timeout_ns : sched->cfg.default_timeout_ns;
    nvmtl_native_status wrc = nvmtl_native_device_wait_fence(sched->device, queue_kind,
                                                             q->fence_va, target_seq, eff_timeout);
    if (wrc == NVMTL_NATIVE_OK) {
        uint64_t observed = target_seq;
        nvmtl_native_status qrc = nvmtl_native_device_query_fence(sched->device, queue_kind,
                                                                  q->fence_va, &observed);
        if (qrc != NVMTL_NATIVE_OK) {
            if (qrc == NVMTL_NATIVE_ERR_DEVICE_LOST ||
                nvmtl_native_device_is_quarantined(sched->device)) {
                sched->stats.wait_errors++;
                sched_latch_quarantine(sched, q, target_seq, eff_timeout,
                                       NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                                       NVMTL_NATIVE_ERR_DEVICE_LOST,
                                       NVMTL_NATIVE_FAULT_REASON_TRANSPORT, 0);
                return NVMTL_NATIVE_ERR_DEVICE_LOST;
            }
            sched->stats.wait_errors++;
            return qrc;
        }
        if (observed > q->last_submitted_seq) observed = q->last_submitted_seq;
        if (observed < target_seq) observed = target_seq;
        if (observed > q->completed_seq) q->completed_seq = observed;
        q->consecutive_timeouts = 0u;
        sched_retire_completed(sched, q, NULL, NULL);
        sched->stats.wait_ok++;
        return NVMTL_NATIVE_OK;
    }

    if (wrc == NVMTL_NATIVE_ERR_TIMEOUT) {
        /* Race check: the fence may have advanced to target right at the timeout boundary. */
        uint64_t observed = q->completed_seq;
        nvmtl_native_status qrc = nvmtl_native_device_query_fence(sched->device, queue_kind,
                                                                  q->fence_va, &observed);
        if (qrc == NVMTL_NATIVE_OK) {
            if (observed > q->last_submitted_seq) observed = q->last_submitted_seq;
            if (observed > q->completed_seq) {
                q->completed_seq = observed;
                sched_retire_completed(sched, q, NULL, NULL);
            }
            if (q->completed_seq >= target_seq) {
                q->consecutive_timeouts = 0u;
                sched->stats.wait_ok++;
                return NVMTL_NATIVE_OK;
            }
        } else if (qrc == NVMTL_NATIVE_ERR_DEVICE_LOST ||
                   nvmtl_native_device_is_quarantined(sched->device)) {
            sched->stats.wait_errors++;
            sched_latch_quarantine(sched, q, target_seq, eff_timeout,
                                   NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                                   NVMTL_NATIVE_ERR_DEVICE_LOST,
                                   NVMTL_NATIVE_FAULT_REASON_TRANSPORT, 0);
            return NVMTL_NATIVE_ERR_DEVICE_LOST;
        }

        if (q->consecutive_timeouts < UINT32_MAX) q->consecutive_timeouts++;
        sched->stats.wait_timeouts++;
        if (q->consecutive_timeouts >= sched->cfg.hang_timeout_threshold) {
            sched_latch_quarantine(sched, q, target_seq, eff_timeout,
                                   NVMTL_NATIVE_HANG_REASON_WAIT_TIMEOUT,
                                   NVMTL_NATIVE_ERR_TIMEOUT,
                                   NVMTL_NATIVE_FAULT_REASON_WAIT_TIMEOUT, 1);
            return NVMTL_NATIVE_ERR_DEVICE_LOST;
        }
        return NVMTL_NATIVE_ERR_TIMEOUT;
    }

    sched->stats.wait_errors++;
    if (wrc == NVMTL_NATIVE_ERR_DEVICE_LOST ||
        nvmtl_native_device_is_quarantined(sched->device)) {
        sched_latch_quarantine(sched, q, target_seq, eff_timeout,
                               NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                               wrc, NVMTL_NATIVE_FAULT_REASON_TRANSPORT, 0);
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    return wrc;
}

nvmtl_native_status nvmtl_native_cmdsched_quarantine(nvmtl_native_cmdsched *sched,
                                                     nvmtl_native_queue_kind queue_kind,
                                                     uint32_t reason_code)
{
    if (!sched) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_sched_queue *q = &sched->queues[(uint32_t)queue_kind];
    if (sched->quarantined) {
        sched->stats.post_quarantine_rejects++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (nvmtl_native_device_is_quarantined(sched->device)) {
        sched_latch_quarantine(sched, q, 0ull, 0ull, NVMTL_NATIVE_HANG_REASON_DEVICE_LOST,
                               NVMTL_NATIVE_ERR_DEVICE_LOST, NVMTL_NATIVE_FAULT_REASON_NONE, 0);
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    sched_latch_quarantine(sched, q, 0ull, 0ull, NVMTL_NATIVE_HANG_REASON_EXPLICIT,
                           NVMTL_NATIVE_ERR_DEVICE_LOST, reason_code, 1);
    return NVMTL_NATIVE_OK;
}

/* ---- Queries --------------------------------------------------------------------------------------------------- */

int nvmtl_native_cmdsched_is_quarantined(const nvmtl_native_cmdsched *sched)
{
    if (!sched) return 0;
    return sched->quarantined || nvmtl_native_device_is_quarantined(sched->device);
}

int nvmtl_native_cmdsched_get_hang_diag(const nvmtl_native_cmdsched *sched,
                                        nvmtl_native_hang_diag *out_diag)
{
    if (!out_diag) return 0;
    memset(out_diag, 0, sizeof(*out_diag));
    if (!sched || !sched->diag_valid) return 0;
    *out_diag = sched->diag;
    return 1;
}

void nvmtl_native_cmdsched_get_stats(const nvmtl_native_cmdsched *sched,
                                     nvmtl_native_cmdsched_stats *out_stats)
{
    if (!out_stats) return;
    if (!sched) {
        memset(out_stats, 0, sizeof(*out_stats));
        return;
    }
    *out_stats = sched->stats;
}

nvmtl_native_status nvmtl_native_cmdsched_get_queue_info(const nvmtl_native_cmdsched *sched,
                                                         nvmtl_native_queue_kind queue_kind,
                                                         nvmtl_native_queue_info *out_info)
{
    if (!sched || !out_info) return NVMTL_NATIVE_ERR_INVALID;
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return NVMTL_NATIVE_ERR_INVALID;
    const nvmtl_sched_queue *q = &sched->queues[(uint32_t)queue_kind];
    memset(out_info, 0, sizeof(*out_info));
    out_info->queue_kind = q->kind;
    out_info->fence_bo_handle = q->fence_bo_handle;
    out_info->fence_va = q->fence_va;
    out_info->ring_bo_handle = q->ring_bo_handle;
    out_info->ring_va = q->ring_va;
    out_info->ring_bytes = q->ring_bytes;
    out_info->ring_slot_count = q->slot_count;
    out_info->slot_stride_bytes = q->stride_bytes;
    out_info->max_ib_dwords = q->max_ib_dwords;
    uint32_t active = 0u;
    if (q->slots) {
        for (uint32_t i = 0u; i < q->slot_count; i++) {
            if (q->slots[i].in_use) active++;
        }
    }
    out_info->active_slot_count = active;
    out_info->pending_retirements = q->retire_count;
    out_info->last_submitted_seq = q->last_submitted_seq;
    out_info->completed_seq = q->completed_seq;
    out_info->consecutive_timeouts = q->consecutive_timeouts;
    out_info->ring_wraps = q->ring_wraps;
    return NVMTL_NATIVE_OK;
}

uint64_t nvmtl_native_cmdsched_completed_seq(const nvmtl_native_cmdsched *sched,
                                             nvmtl_native_queue_kind queue_kind)
{
    if (!sched || (unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return 0ull;
    return sched->queues[(uint32_t)queue_kind].completed_seq;
}

uint64_t nvmtl_native_cmdsched_last_submitted_seq(const nvmtl_native_cmdsched *sched,
                                                  nvmtl_native_queue_kind queue_kind)
{
    if (!sched || (unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT) return 0ull;
    return sched->queues[(uint32_t)queue_kind].last_submitted_seq;
}
