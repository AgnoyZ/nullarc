/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_sync.c - Cross-queue native Metal synchronization foundation:
 * MTLEvent / MTLSharedEvent timeline state machine, MTLFence tracking, and
 * GFX11 PM4 packet emitters. Pure C11; strictly offline.
 */
#include "nvmtl_native_sync.h"

#include <string.h>

/* ---- Names / domain helpers ----------------------------------------------------------------------------------- */

const char *nvmtl_sync_status_name(nvmtl_sync_status s) {
    switch (s) {
    case NVMTL_SYNC_OK:              return "OK";
    case NVMTL_SYNC_ERR_ARG:         return "ERR_ARG";
    case NVMTL_SYNC_ERR_DOMAIN:      return "ERR_DOMAIN";
    case NVMTL_SYNC_ERR_ALIGN:       return "ERR_ALIGN";
    case NVMTL_SYNC_ERR_OVERFLOW:    return "ERR_OVERFLOW";
    case NVMTL_SYNC_ERR_MONOTONIC:   return "ERR_MONOTONIC";
    case NVMTL_SYNC_ERR_DEADLOCK:    return "ERR_DEADLOCK";
    case NVMTL_SYNC_ERR_NOT_FOUND:   return "ERR_NOT_FOUND";
    case NVMTL_SYNC_ERR_ORDER:       return "ERR_ORDER";
    case NVMTL_SYNC_ERR_FENCE_SCOPE: return "ERR_FENCE_SCOPE";
    case NVMTL_SYNC_ERR_CAPACITY:    return "ERR_CAPACITY";
    default:                         return "UNKNOWN";
    }
}

const char *nvmtl_sync_domain_name(uint32_t domain) {
    switch (domain) {
    case (uint32_t)NVMTL_SYNC_DOMAIN_GFX:     return "gfx";
    case (uint32_t)NVMTL_SYNC_DOMAIN_COMPUTE: return "compute";
    case (uint32_t)NVMTL_SYNC_DOMAIN_SDMA:    return "sdma";
    case (uint32_t)NVMTL_SYNC_DOMAIN_VCN:     return "vcn";
    default:                                  return "unknown";
    }
}

int nvmtl_sync_domain_supports_pm4(uint32_t domain) {
    return domain == (uint32_t)NVMTL_SYNC_DOMAIN_GFX ||
           domain == (uint32_t)NVMTL_SYNC_DOMAIN_COMPUTE;
}

static int valid_domain(uint32_t domain) {
    return domain <= (uint32_t)NVMTL_SYNC_DOMAIN_VCN;
}

static int valid_gpu_va(uint64_t va) {
    return va != 0u && (va & 7u) == 0u;
}

/* ---- Pure GFX11 PM4 emitters ---------------------------------------------------------------------------------- */

nvmtl_sync_status nvmtl_sync_emit_signal_pm4(nvmtl_sync_domain domain,
                                             nvmtl_sync_signal_type type,
                                             uint64_t timeline_va,
                                             uint64_t value,
                                             uint32_t *out_dwords,
                                             size_t cap_dwords,
                                             size_t *out_count) {
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (out_dwords == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (!nvmtl_sync_domain_supports_pm4((uint32_t)domain)) {
        return NVMTL_SYNC_ERR_DOMAIN;
    }
    uint32_t w1 = 0u;
    switch (type) {
    case NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS:
        w1 = NVMTL_SYNC_W1_BOTTOM_OF_PIPE_TS;
        break;
    case NVMTL_SYNC_SIGNAL_CS_DONE:
        w1 = NVMTL_SYNC_W1_CS_DONE;
        break;
    case NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH:
        w1 = (domain == NVMTL_SYNC_DOMAIN_GFX) ? NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX
                                               : NVMTL_SYNC_W1_EOP_CACHE_FLUSH_COMPUTE;
        break;
    default:
        return NVMTL_SYNC_ERR_ARG;
    }
    if (!valid_gpu_va(timeline_va)) {
        return NVMTL_SYNC_ERR_ALIGN;
    }
    if (cap_dwords < NVMTL_SYNC_SIGNAL_DWORDS) {
        return NVMTL_SYNC_ERR_OVERFLOW;
    }

    out_dwords[0] = NVMTL_SYNC_PKT3_RELEASE_MEM_N7;
    out_dwords[1] = w1;
    out_dwords[2] = NVMTL_SYNC_RELEASE_DATA_SEL_64;
    out_dwords[3] = (uint32_t)(timeline_va & 0xFFFFFFFFu);
    out_dwords[4] = (uint32_t)(timeline_va >> 32);
    out_dwords[5] = (uint32_t)(value & 0xFFFFFFFFu);
    out_dwords[6] = (uint32_t)(value >> 32);
    out_dwords[7] = 0u;
    if (out_count != NULL) {
        *out_count = NVMTL_SYNC_SIGNAL_DWORDS;
    }
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_emit_wait_pm4(nvmtl_sync_domain domain,
                                           uint64_t timeline_va,
                                           uint64_t ref_value,
                                           uint64_t mask64,
                                           uint32_t poll_interval,
                                           uint32_t *out_dwords,
                                           size_t cap_dwords,
                                           size_t *out_count) {
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (out_dwords == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (!nvmtl_sync_domain_supports_pm4((uint32_t)domain)) {
        return NVMTL_SYNC_ERR_DOMAIN;
    }
    if (!valid_gpu_va(timeline_va)) {
        return NVMTL_SYNC_ERR_ALIGN;
    }
    if (poll_interval < NVMTL_SYNC_WAIT_POLL_MIN ||
        poll_interval > NVMTL_SYNC_WAIT_POLL_MAX) {
        return NVMTL_SYNC_ERR_ARG;
    }

    const int is64 = (ref_value > 0xFFFFFFFFull) || ((mask64 >> 32) != 0ull);
    const size_t need = is64 ? NVMTL_SYNC_WAIT_REG_MEM64_DWORDS
                             : NVMTL_SYNC_WAIT_REG_MEM_DWORDS;
    if (cap_dwords < need) {
        return NVMTL_SYNC_ERR_OVERFLOW;
    }

    if (!is64) {
        out_dwords[0] = NVMTL_SYNC_PKT3_WAIT_REG_MEM_N6;
        out_dwords[1] = NVMTL_SYNC_WAIT_CTRL_GE_MEMORY; /* 0x15: GE, memory space */
        out_dwords[2] = (uint32_t)(timeline_va & 0xFFFFFFFFu);
        out_dwords[3] = (uint32_t)(timeline_va >> 32);
        out_dwords[4] = (uint32_t)ref_value;
        out_dwords[5] = (uint32_t)mask64;
        out_dwords[6] = poll_interval & 0xFFFFu;
    } else {
        out_dwords[0] = NVMTL_SYNC_PKT3_WAIT_REG_MEM64_N8;
        out_dwords[1] = NVMTL_SYNC_WAIT_CTRL_GE_MEMORY; /* 0x15: GE, memory space */
        out_dwords[2] = (uint32_t)(timeline_va & 0xFFFFFFF8u);
        out_dwords[3] = (uint32_t)(timeline_va >> 32);
        out_dwords[4] = (uint32_t)(ref_value & 0xFFFFFFFFu);
        out_dwords[5] = (uint32_t)(ref_value >> 32);
        out_dwords[6] = (uint32_t)(mask64 & 0xFFFFFFFFu);
        out_dwords[7] = (uint32_t)(mask64 >> 32);
        out_dwords[8] = poll_interval & 0xFFFFu;
    }
    if (out_count != NULL) {
        *out_count = need;
    }
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_emit_fence_pm4(nvmtl_sync_domain domain,
                                            uint32_t *out_dwords,
                                            size_t cap_dwords,
                                            size_t *out_count) {
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (out_dwords == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (domain == NVMTL_SYNC_DOMAIN_GFX) {
        if (cap_dwords < NVMTL_SYNC_FENCE_DWORDS_GFX) {
            return NVMTL_SYNC_ERR_OVERFLOW;
        }
        /* PWS RELEASE_MEM: flush/inv CB data, GLM WB/INV, GLV/GL1/GL2 INV,
         * GL2 WB, SEQ forward, PWS enabled; no address/data write. */
        out_dwords[0] = NVMTL_SYNC_PKT3_RELEASE_MEM_N7;
        out_dwords[1] = NVMTL_SYNC_PWS_RELEASE_W1_GFX;
        out_dwords[2] = 0u;
        out_dwords[3] = 0u;
        out_dwords[4] = 0u;
        out_dwords[5] = 0u;
        out_dwords[6] = 0u;
        out_dwords[7] = 0u;
        /* PWS ACQUIRE_MEM in CP_ME waiting for the TS/PWS counter. */
        out_dwords[8] = NVMTL_SYNC_PKT3_ACQUIRE_MEM_N7;
        out_dwords[9] = NVMTL_SYNC_PWS_ACQUIRE_W1_GFX;
        out_dwords[10] = 0xFFFFFFFFu;
        out_dwords[11] = 0x01FFFFFFu;
        out_dwords[12] = 0u;
        out_dwords[13] = 0u;
        out_dwords[14] = NVMTL_SYNC_PWS_ACQUIRE_W6_GFX;
        out_dwords[15] = 0u;
        if (out_count != NULL) {
            *out_count = NVMTL_SYNC_FENCE_DWORDS_GFX;
        }
        return NVMTL_SYNC_OK;
    }
    if (domain == NVMTL_SYNC_DOMAIN_COMPUTE) {
        if (cap_dwords < NVMTL_SYNC_FENCE_DWORDS_COMPUTE) {
            return NVMTL_SYNC_ERR_OVERFLOW;
        }
        /* EVENT_WRITE(CS_PARTIAL_FLUSH) then ACQUIRE_MEM (GL1/GL2 INV, GL2 WB). */
        out_dwords[0] = NVMTL_SYNC_PKT3_EVENT_WRITE_N1;
        out_dwords[1] = NVMTL_SYNC_EVENT_WRITE_CS_PARTIAL_FLUSH_WORD;
        out_dwords[2] = NVMTL_SYNC_PKT3_ACQUIRE_MEM_N7;
        out_dwords[3] = 0u;
        out_dwords[4] = 0xFFFFFFFFu;
        out_dwords[5] = 0x00FFFFFFu;
        out_dwords[6] = 0u;
        out_dwords[7] = 0u;
        out_dwords[8] = NVMTL_SYNC_ACQUIRE_POLL_INTERVAL;
        out_dwords[9] = NVMTL_SYNC_ACQUIRE_GCR_CNTL_DEFAULT;
        if (out_count != NULL) {
            *out_count = NVMTL_SYNC_FENCE_DWORDS_COMPUTE;
        }
        return NVMTL_SYNC_OK;
    }
    return NVMTL_SYNC_ERR_DOMAIN;
}

/* ---- Timeline engine helpers ---------------------------------------------------------------------------------- */

void nvmtl_sync_engine_init(nvmtl_sync_engine *e) {
    if (e == NULL) {
        return;
    }
    memset(e, 0, sizeof(*e));
    for (uint32_t i = 0; i < NVMTL_SYNC_MAX_EVENTS; i++) {
        e->events[i].signaling_queue = UINT32_MAX;
    }
}

nvmtl_sync_status nvmtl_sync_add_queue(nvmtl_sync_engine *e, nvmtl_sync_domain domain,
                                       uint32_t *queue_idx_out) {
    if (e == NULL || queue_idx_out == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    *queue_idx_out = 0u;
    if (!valid_domain((uint32_t)domain)) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (e->queue_count >= NVMTL_SYNC_MAX_QUEUES) {
        return NVMTL_SYNC_ERR_CAPACITY;
    }
    uint32_t idx = e->queue_count;
    memset(&e->queues[idx], 0, sizeof(e->queues[idx]));
    e->queues[idx].domain = (uint32_t)domain;
    e->queue_count++;
    *queue_idx_out = idx;
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_add_event(nvmtl_sync_engine *e, uint64_t gpu_va,
                                       uint32_t *event_id_out) {
    if (e == NULL || event_id_out == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    *event_id_out = 0u;
    if (!valid_gpu_va(gpu_va)) {
        return NVMTL_SYNC_ERR_ALIGN;
    }
    for (uint32_t i = 0; i < NVMTL_SYNC_MAX_EVENTS; i++) {
        if (!e->events[i].used) {
            nvmtl_sync_event *ev = &e->events[i];
            memset(ev, 0, sizeof(*ev));
            ev->used = 1;
            ev->gpu_va = gpu_va;
            ev->signaling_queue = UINT32_MAX;
            *event_id_out = i;
            return NVMTL_SYNC_OK;
        }
    }
    return NVMTL_SYNC_ERR_CAPACITY;
}

nvmtl_sync_status nvmtl_sync_add_fence(nvmtl_sync_engine *e, uint64_t gpu_va,
                                       uint32_t *fence_id_out) {
    if (e == NULL || fence_id_out == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    *fence_id_out = 0u;
    if (!valid_gpu_va(gpu_va)) {
        return NVMTL_SYNC_ERR_ALIGN;
    }
    for (uint32_t i = 0; i < NVMTL_SYNC_MAX_FENCES; i++) {
        if (!e->fences[i].used) {
            nvmtl_sync_fence *f = &e->fences[i];
            memset(f, 0, sizeof(*f));
            f->used = 1;
            f->gpu_va = gpu_va;
            *fence_id_out = i;
            return NVMTL_SYNC_OK;
        }
    }
    return NVMTL_SYNC_ERR_CAPACITY;
}

static int dfs_cycle(uint32_t u,
                     const uint8_t adj[NVMTL_SYNC_MAX_QUEUES][NVMTL_SYNC_MAX_QUEUES],
                     uint8_t color[NVMTL_SYNC_MAX_QUEUES],
                     uint32_t n) {
    color[u] = 1u;
    for (uint32_t v = 0; v < n; v++) {
        if (!adj[u][v]) {
            continue;
        }
        if (color[v] == 1u) {
            return 1;
        }
        if (color[v] == 0u && dfs_cycle(v, adj, color, n)) {
            return 1;
        }
    }
    color[u] = 2u;
    return 0;
}

/* Build the wait-for graph: edge (waiting queue -> producer queue) for every
 * pending wait whose earliest uncompleted signal record has value >= required.
 * Returns 1 if any cycle exists (including a self-loop). */
static int graph_has_cycle(const nvmtl_sync_engine *e) {
    uint8_t adj[NVMTL_SYNC_MAX_QUEUES][NVMTL_SYNC_MAX_QUEUES];
    memset(adj, 0, sizeof(adj));
    for (uint32_t q = 0; q < e->queue_count; q++) {
        const nvmtl_sync_queue *qu = &e->queues[q];
        for (uint32_t w = 0; w < qu->pending_wait_count; w++) {
            const nvmtl_sync_wait_entry *we = &qu->pending[w];
            if (!we->used || we->event_id >= NVMTL_SYNC_MAX_EVENTS) {
                continue;
            }
            const nvmtl_sync_event *ev = &e->events[we->event_id];
            if (!ev->used || ev->completed_value >= we->required_value) {
                continue;
            }
            int producer = -1;
            for (uint32_t r = 0; r < ev->record_count; r++) {
                if (ev->records[r].used && ev->records[r].value >= we->required_value) {
                    producer = (int)ev->records[r].queue_idx;
                    break;
                }
            }
            if (producer >= 0 && (uint32_t)producer < e->queue_count) {
                adj[q][(uint32_t)producer] = 1u;
            }
        }
    }
    uint8_t color[NVMTL_SYNC_MAX_QUEUES];
    memset(color, 0, sizeof(color));
    for (uint32_t start = 0; start < e->queue_count; start++) {
        if (color[start] == 0u && dfs_cycle(start, adj, color, e->queue_count)) {
            return 1;
        }
    }
    return 0;
}

static void prune_completed_records(nvmtl_sync_event *ev) {
    uint32_t keep = 0u;
    for (uint32_t i = 0; i < ev->record_count; i++) {
        if (ev->records[i].value > ev->completed_value) {
            if (keep != i) {
                ev->records[keep] = ev->records[i];
            }
            keep++;
        }
    }
    for (uint32_t i = keep; i < ev->record_count; i++) {
        memset(&ev->records[i], 0, sizeof(ev->records[i]));
    }
    ev->record_count = keep;
}

/* Remove every pending wait for `event_id` whose required value is now
 * satisfied by ev->completed_value; update per-event and engine counters. */
static void satisfy_pending_waits(nvmtl_sync_engine *e, nvmtl_sync_event *ev,
                                  uint32_t event_id) {
    for (uint32_t q = 0; q < e->queue_count; q++) {
        nvmtl_sync_queue *qu = &e->queues[q];
        uint32_t keep = 0u;
        for (uint32_t w = 0; w < qu->pending_wait_count; w++) {
            nvmtl_sync_wait_entry *we = &qu->pending[w];
            if (we->used && we->event_id == event_id &&
                we->required_value <= ev->completed_value) {
                ev->satisfied_count++;
                e->waits_satisfied++;
                memset(we, 0, sizeof(*we));
                continue;
            }
            if (keep != w) {
                qu->pending[keep] = qu->pending[w];
            }
            keep++;
        }
        for (uint32_t w = keep; w < qu->pending_wait_count; w++) {
            memset(&qu->pending[w], 0, sizeof(qu->pending[w]));
        }
        qu->pending_wait_count = keep;
    }
}

static int queue_has_pending_wait_on_event(const nvmtl_sync_queue *qu, uint32_t event_id) {
    for (uint32_t w = 0; w < qu->pending_wait_count; w++) {
        if (qu->pending[w].used && qu->pending[w].event_id == event_id) {
            return 1;
        }
    }
    return 0;
}

nvmtl_sync_status nvmtl_sync_signal(nvmtl_sync_engine *e, uint32_t queue_idx,
                                    uint32_t event_id, uint64_t value) {
    if (e == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (queue_idx >= e->queue_count) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (event_id >= NVMTL_SYNC_MAX_EVENTS || !e->events[event_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    nvmtl_sync_event *ev = &e->events[event_id];
    if (value <= ev->signaled_value) {
        e->monotonic_rejections++;
        return NVMTL_SYNC_ERR_MONOTONIC;
    }
    nvmtl_sync_queue *qu = &e->queues[queue_idx];
    if (queue_has_pending_wait_on_event(qu, event_id)) {
        e->deadlock_rejections++;
        return NVMTL_SYNC_ERR_DEADLOCK;
    }
    if (ev->record_count >= NVMTL_SYNC_MAX_SIGNAL_RECORDS) {
        return NVMTL_SYNC_ERR_CAPACITY;
    }

    uint64_t prev_signaled = ev->signaled_value;
    uint64_t prev_last_q = ev->last_signal_by_queue[queue_idx];
    uint32_t prev_signaling_queue = ev->signaling_queue;

    nvmtl_sync_signal_record *rec = &ev->records[ev->record_count];
    memset(rec, 0, sizeof(*rec));
    rec->used = 1;
    rec->queue_idx = queue_idx;
    rec->value = value;
    ev->record_count++;
    ev->signaled_value = value;
    if (value > ev->last_signal_by_queue[queue_idx]) {
        ev->last_signal_by_queue[queue_idx] = value;
    }
    ev->signaling_queue = queue_idx;

    if (graph_has_cycle(e)) {
        ev->record_count--;
        memset(rec, 0, sizeof(*rec));
        ev->signaled_value = prev_signaled;
        ev->last_signal_by_queue[queue_idx] = prev_last_q;
        ev->signaling_queue = prev_signaling_queue;
        e->deadlock_rejections++;
        return NVMTL_SYNC_ERR_DEADLOCK;
    }

    ev->signal_count++;
    e->signals_total++;
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_wait(nvmtl_sync_engine *e, uint32_t queue_idx,
                                  uint32_t event_id, uint64_t value) {
    if (e == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (queue_idx >= e->queue_count) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (event_id >= NVMTL_SYNC_MAX_EVENTS || !e->events[event_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (value == 0u) {
        return NVMTL_SYNC_ERR_ARG;
    }
    nvmtl_sync_event *ev = &e->events[event_id];

    if (ev->completed_value >= value) {
        ev->wait_count++;
        ev->satisfied_count++;
        e->waits_total++;
        e->waits_satisfied++;
        return NVMTL_SYNC_OK;
    }
    /* A signal issued earlier by this same queue in program order precedes the
     * wait on the queue and therefore satisfies it without a cross-queue edge. */
    if (ev->last_signal_by_queue[queue_idx] >= value) {
        ev->wait_count++;
        ev->satisfied_count++;
        e->waits_total++;
        e->waits_satisfied++;
        return NVMTL_SYNC_OK;
    }

    nvmtl_sync_queue *qu = &e->queues[queue_idx];
    if (qu->pending_wait_count >= NVMTL_SYNC_MAX_PENDING_WAITS) {
        return NVMTL_SYNC_ERR_CAPACITY;
    }
    uint32_t slot = qu->pending_wait_count;
    qu->pending[slot].used = 1;
    qu->pending[slot].event_id = event_id;
    qu->pending[slot].required_value = value;
    qu->pending_wait_count++;

    if (graph_has_cycle(e)) {
        qu->pending_wait_count--;
        memset(&qu->pending[slot], 0, sizeof(qu->pending[slot]));
        e->deadlock_rejections++;
        return NVMTL_SYNC_ERR_DEADLOCK;
    }

    ev->wait_count++;
    e->waits_total++;
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_retire_signal(nvmtl_sync_engine *e, uint32_t event_id,
                                           uint64_t value) {
    if (e == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (event_id >= NVMTL_SYNC_MAX_EVENTS || !e->events[event_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    nvmtl_sync_event *ev = &e->events[event_id];
    if (ev->record_count == 0u || ev->records[0].value != value) {
        return NVMTL_SYNC_ERR_ORDER;
    }
    if (value <= ev->completed_value) {
        return NVMTL_SYNC_ERR_ORDER;
    }
    ev->completed_value = value;
    prune_completed_records(ev);
    satisfy_pending_waits(e, ev, event_id);
    e->retires_total++;
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_host_signal(nvmtl_sync_engine *e, uint32_t event_id,
                                         uint64_t value) {
    if (e == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (event_id >= NVMTL_SYNC_MAX_EVENTS || !e->events[event_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    nvmtl_sync_event *ev = &e->events[event_id];
    if (value <= ev->signaled_value) {
        e->monotonic_rejections++;
        return NVMTL_SYNC_ERR_MONOTONIC;
    }
    ev->signaled_value = value;
    ev->completed_value = value;
    prune_completed_records(ev);
    satisfy_pending_waits(e, ev, event_id);
    e->host_signals_total++;
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_host_complete_or_signal(nvmtl_sync_engine *e, uint32_t event_id,
                                                     uint64_t value, int *out_advanced) {
    if (out_advanced != NULL) {
        *out_advanced = 0;
    }
    if (e == NULL || value == 0ull) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (event_id >= NVMTL_SYNC_MAX_EVENTS || !e->events[event_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    nvmtl_sync_event *ev = &e->events[event_id];
    if (value > ev->signaled_value) {
        ev->signaled_value = value;
        ev->completed_value = value;
        prune_completed_records(ev);
        satisfy_pending_waits(e, ev, event_id);
        e->host_signals_total++;
        if (out_advanced != NULL) {
            *out_advanced = 1;
        }
        return NVMTL_SYNC_OK;
    }
    if (value > ev->completed_value) {
        ev->completed_value = value;
        prune_completed_records(ev);
        satisfy_pending_waits(e, ev, event_id);
        e->host_signals_total++;
        if (out_advanced != NULL) {
            *out_advanced = 1;
        }
        return NVMTL_SYNC_OK;
    }
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_fence_update(nvmtl_sync_engine *e, uint32_t queue_idx,
                                          uint32_t fence_id) {
    if (e == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (queue_idx >= e->queue_count) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (fence_id >= NVMTL_SYNC_MAX_FENCES || !e->fences[fence_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    nvmtl_sync_fence *f = &e->fences[fence_id];
    if (f->owner_assigned && f->owner_queue != queue_idx) {
        return NVMTL_SYNC_ERR_FENCE_SCOPE;
    }
    f->owner_assigned = 1;
    f->owner_queue = queue_idx;
    f->update_count++;
    e->fence_updates_total++;
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_fence_wait(nvmtl_sync_engine *e, uint32_t queue_idx,
                                        uint32_t fence_id) {
    if (e == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (queue_idx >= e->queue_count) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (fence_id >= NVMTL_SYNC_MAX_FENCES || !e->fences[fence_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    nvmtl_sync_fence *f = &e->fences[fence_id];
    if (f->owner_assigned && f->owner_queue != queue_idx) {
        return NVMTL_SYNC_ERR_FENCE_SCOPE;
    }
    if (f->update_count == 0u) {
        return NVMTL_SYNC_ERR_ORDER;
    }
    f->wait_count++;
    e->fence_waits_total++;
    return NVMTL_SYNC_OK;
}

/* ---- Atomic queue-bound wrappers ------------------------------------------------------------------------------ */

nvmtl_sync_status nvmtl_sync_queue_signal(nvmtl_sync_engine *e, uint32_t queue_idx,
                                          uint32_t event_id, uint64_t value,
                                          nvmtl_sync_signal_type type,
                                          uint32_t *out_dwords, size_t cap_dwords,
                                          size_t *out_count) {
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (e == NULL || out_dwords == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (queue_idx >= e->queue_count) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (event_id >= NVMTL_SYNC_MAX_EVENTS || !e->events[event_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    uint32_t tmp[NVMTL_SYNC_SIGNAL_DWORDS];
    size_t n = 0u;
    nvmtl_sync_status st = nvmtl_sync_emit_signal_pm4(
        (nvmtl_sync_domain)e->queues[queue_idx].domain, type,
        e->events[event_id].gpu_va, value, tmp, NVMTL_SYNC_SIGNAL_DWORDS, &n);
    if (st != NVMTL_SYNC_OK) {
        return st;
    }
    if (cap_dwords < n) {
        return NVMTL_SYNC_ERR_OVERFLOW;
    }
    st = nvmtl_sync_signal(e, queue_idx, event_id, value);
    if (st != NVMTL_SYNC_OK) {
        return st;
    }
    memcpy(out_dwords, tmp, n * sizeof(uint32_t));
    if (out_count != NULL) {
        *out_count = n;
    }
    e->pm4_dwords_emitted += (uint64_t)n;
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_queue_wait(nvmtl_sync_engine *e, uint32_t queue_idx,
                                        uint32_t event_id, uint64_t value,
                                        uint64_t mask64, uint32_t poll_interval,
                                        uint32_t *out_dwords, size_t cap_dwords,
                                        size_t *out_count) {
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (e == NULL || out_dwords == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (queue_idx >= e->queue_count) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (event_id >= NVMTL_SYNC_MAX_EVENTS || !e->events[event_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    uint32_t tmp[NVMTL_SYNC_WAIT_REG_MEM64_DWORDS];
    size_t n = 0u;
    nvmtl_sync_status st = nvmtl_sync_emit_wait_pm4(
        (nvmtl_sync_domain)e->queues[queue_idx].domain,
        e->events[event_id].gpu_va, value, mask64, poll_interval,
        tmp, NVMTL_SYNC_WAIT_REG_MEM64_DWORDS, &n);
    if (st != NVMTL_SYNC_OK) {
        return st;
    }
    if (cap_dwords < n) {
        return NVMTL_SYNC_ERR_OVERFLOW;
    }
    st = nvmtl_sync_wait(e, queue_idx, event_id, value);
    if (st != NVMTL_SYNC_OK) {
        return st;
    }
    memcpy(out_dwords, tmp, n * sizeof(uint32_t));
    if (out_count != NULL) {
        *out_count = n;
    }
    e->pm4_dwords_emitted += (uint64_t)n;
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_queue_fence(nvmtl_sync_engine *e, uint32_t queue_idx,
                                         uint32_t fence_id, int is_update,
                                         uint32_t *out_dwords, size_t cap_dwords,
                                         size_t *out_count) {
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (e == NULL || out_dwords == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (is_update != 0 && is_update != 1) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (queue_idx >= e->queue_count) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (fence_id >= NVMTL_SYNC_MAX_FENCES || !e->fences[fence_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    uint32_t tmp[NVMTL_SYNC_FENCE_DWORDS_GFX];
    size_t n = 0u;
    nvmtl_sync_status st = nvmtl_sync_emit_fence_pm4(
        (nvmtl_sync_domain)e->queues[queue_idx].domain, tmp,
        NVMTL_SYNC_FENCE_DWORDS_GFX, &n);
    if (st != NVMTL_SYNC_OK) {
        return st;
    }
    if (cap_dwords < n) {
        return NVMTL_SYNC_ERR_OVERFLOW;
    }
    st = is_update ? nvmtl_sync_fence_update(e, queue_idx, fence_id)
                   : nvmtl_sync_fence_wait(e, queue_idx, fence_id);
    if (st != NVMTL_SYNC_OK) {
        return st;
    }
    memcpy(out_dwords, tmp, n * sizeof(uint32_t));
    if (out_count != NULL) {
        *out_count = n;
    }
    e->pm4_dwords_emitted += (uint64_t)n;
    return NVMTL_SYNC_OK;
}

/* ---- Read-only helpers ---------------------------------------------------------------------------------------- */

uint32_t nvmtl_sync_pending_wait_count(const nvmtl_sync_engine *e, uint32_t queue_idx) {
    if (e == NULL || queue_idx >= e->queue_count) {
        return 0u;
    }
    return e->queues[queue_idx].pending_wait_count;
}

nvmtl_sync_status nvmtl_sync_get_event_state(const nvmtl_sync_engine *e, uint32_t event_id,
                                             uint64_t *signaled_out, uint64_t *completed_out) {
    if (e == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (event_id >= NVMTL_SYNC_MAX_EVENTS || !e->events[event_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (signaled_out != NULL) {
        *signaled_out = e->events[event_id].signaled_value;
    }
    if (completed_out != NULL) {
        *completed_out = e->events[event_id].completed_value;
    }
    return NVMTL_SYNC_OK;
}

nvmtl_sync_status nvmtl_sync_get_fence_state(const nvmtl_sync_engine *e, uint32_t fence_id,
                                             uint64_t *updates_out, uint64_t *waits_out) {
    if (e == NULL) {
        return NVMTL_SYNC_ERR_ARG;
    }
    if (fence_id >= NVMTL_SYNC_MAX_FENCES || !e->fences[fence_id].used) {
        return NVMTL_SYNC_ERR_NOT_FOUND;
    }
    if (updates_out != NULL) {
        *updates_out = e->fences[fence_id].update_count;
    }
    if (waits_out != NULL) {
        *waits_out = e->fences[fence_id].wait_count;
    }
    return NVMTL_SYNC_OK;
}

void nvmtl_sync_get_stats(const nvmtl_sync_engine *e, nvmtl_sync_stats *out) {
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (e == NULL) {
        return;
    }
    out->queue_count = e->queue_count;
    for (uint32_t i = 0; i < NVMTL_SYNC_MAX_EVENTS; i++) {
        if (e->events[i].used) {
            out->event_count++;
        }
    }
    for (uint32_t i = 0; i < NVMTL_SYNC_MAX_FENCES; i++) {
        if (e->fences[i].used) {
            out->fence_count++;
        }
    }
    out->signals_total = e->signals_total;
    out->waits_total = e->waits_total;
    out->waits_satisfied = e->waits_satisfied;
    out->host_signals_total = e->host_signals_total;
    out->retires_total = e->retires_total;
    out->deadlock_rejections = e->deadlock_rejections;
    out->monotonic_rejections = e->monotonic_rejections;
    out->fence_updates_total = e->fence_updates_total;
    out->fence_waits_total = e->fence_waits_total;
    out->pm4_dwords_emitted = e->pm4_dwords_emitted;
}
