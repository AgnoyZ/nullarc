/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * nullarc_native_sync_g2.c - G2 commit/completion adapter for the 3G native
 * sync tracker. Pure C11, no driver/Vulkan/LLVM linkage; events are injected.
 */
#include "nullarc_native_sync_g2.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    atomic_int v;
} g2_lock;

static void g2_lock_acquire(g2_lock *l)
{
    int expected = 0;
    while (!atomic_compare_exchange_weak_explicit(&l->v, &expected, 1,
                                                  memory_order_acquire, memory_order_relaxed)) {
        expected = 0;
        sched_yield();
    }
}

static void g2_lock_release(g2_lock *l)
{
    atomic_store_explicit(&l->v, 0, memory_order_release);
}

typedef struct g2_adapter_ctx {
    struct nullarc_native_g2_adapter *adapter;
    nullarc_native_submission_id id;
    g2_lock lock;
    int committed;
    int refused;
    int has_buffered;
    uint64_t buffered_seqno;
    nvmtl_pm4_status buffered_status;
    int has_backend_status;
    nvmtl_pm4_status backend_status;
    atomic_int signaled;
    atomic_int legacy_done;
    void *signal_event;
    uint64_t signal_value;
    nvmtl_drv_complete_fn user_on_complete;
    void *user;
    struct g2_adapter_ctx *next;
} g2_adapter_ctx;

struct nullarc_native_g2_adapter {
    uint32_t magic;
    nullarc_native_sync *sync;
    nullarc_native_g2_adapter_config cfg;
    g2_lock lock;
    g2_adapter_ctx *ctxs;
};

#define G2_ADAPTER_MAGIC 0x47334733u /* "G3G3" */

void nullarc_native_g2_adapter_config_init(nullarc_native_g2_adapter_config *config)
{
    if (!config) return;
    memset(config, 0, sizeof(*config));
    config->abi_version = NULLARC_NATIVE_G2_ADAPTER_ABI_VERSION;
    config->struct_size = (uint32_t)sizeof(*config);
}

void nullarc_native_g2_submit_request_init(nullarc_native_g2_submit_request *request)
{
    if (!request) return;
    memset(request, 0, sizeof(*request));
    request->abi_version = NULLARC_NATIVE_G2_ADAPTER_ABI_VERSION;
    request->struct_size = (uint32_t)sizeof(*request);
}

const char *nullarc_native_g2_status_name(nullarc_native_g2_status status)
{
    switch (status) {
    case NULLARC_NATIVE_G2_OK: return "submitted";
    case NULLARC_NATIVE_G2_UNSUBMITTED: return "unsubmitted";
    case NULLARC_NATIVE_G2_ERR_ARG: return "invalid-argument";
    case NULLARC_NATIVE_G2_ERR_TRACKER: return "tracker-rejected";
    default: return "unknown-g2-status";
    }
}

nullarc_native_g2_adapter *nullarc_native_g2_adapter_create(
    const nullarc_native_g2_adapter_config *config)
{
    if (!config) return NULL;
    if (config->abi_version != NULLARC_NATIVE_G2_ADAPTER_ABI_VERSION ||
        config->struct_size != (uint32_t)sizeof(*config) ||
        !config->sync || !config->commit_ex2) {
        return NULL;
    }
    for (uint32_t i = 0; i < 4; i++) {
        if (config->reserved[i] != 0) return NULL;
    }
    nullarc_native_g2_adapter *adapter =
        (nullarc_native_g2_adapter *)calloc(1, sizeof(*adapter));
    if (!adapter) return NULL;
    atomic_init(&adapter->lock.v, 0);
    adapter->magic = G2_ADAPTER_MAGIC;
    adapter->sync = config->sync;
    adapter->cfg = *config;
    return adapter;
}

void nullarc_native_g2_adapter_destroy(nullarc_native_g2_adapter *adapter)
{
    if (!adapter) return;
    /* Resolve any still-tracked adapter submissions before freeing trampoline
     * contexts so the sync tracker can never callback into freed memory. */
    if (adapter->sync) {
        for (g2_adapter_ctx *c = adapter->ctxs; c; c = c->next) {
            if (c->id.queue_id != 0 && c->id.seq != 0) {
                (void)nullarc_native_sync_terminate_submission(
                    adapter->sync, c->id, NULLARC_NATIVE_REASON_ABORTED);
            }
        }
    }
    g2_adapter_ctx *c = adapter->ctxs;
    while (c) {
        g2_adapter_ctx *next = c->next;
        free(c);
        c = next;
    }
    adapter->magic = 0;
    free(adapter);
}

static void g2_adapter_complete_cb(void *user, const nullarc_native_completion_event *ev)
{
    g2_adapter_ctx *c = (g2_adapter_ctx *)user;
    if (!c || !ev || !c->adapter) return;
    /* Legacy G2 contract: no completion callback or event signal on fallback. */
    if (ev->state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED) return;

    if (ev->state == NULLARC_NATIVE_SUBMISSION_SUCCESS) {
        if (c->signal_event && c->adapter->cfg.signal_completion_event) {
            const int was = atomic_exchange(&c->signaled, 1);
            if (was == 0) {
                c->adapter->cfg.signal_completion_event(c->adapter->cfg.event_ctx,
                                                        c->signal_event, c->signal_value);
            }
        }
    }

    nvmtl_pm4_status status = NVMTL_PM4_OK;
    if (ev->state != NULLARC_NATIVE_SUBMISSION_SUCCESS) {
        g2_lock_acquire(&c->lock);
        status = c->has_backend_status ? c->backend_status : NVMTL_PM4_ERR_TRANSPORT;
        g2_lock_release(&c->lock);
        if (status == NVMTL_PM4_OK) status = NVMTL_PM4_ERR_TRANSPORT;
    }

    if (atomic_exchange(&c->legacy_done, 1) == 0) {
        if (c->user_on_complete)
            c->user_on_complete(c->user, ev->backend_seqno, status);
    }
}

static void g2_adapter_deliver_result(g2_adapter_ctx *c, uint64_t backend_seqno,
                                      nvmtl_pm4_status status)
{
    if (!c || !c->adapter) return;
    g2_lock_acquire(&c->lock);
    c->has_backend_status = 1;
    c->backend_status = status;
    g2_lock_release(&c->lock);

    if (status == NVMTL_PM4_OK) {
        (void)nullarc_native_sync_event_success(c->adapter->sync, c->id, backend_seqno);
    } else {
        (void)nullarc_native_sync_event_failure(c->adapter->sync, c->id, backend_seqno,
                                                NULLARC_NATIVE_REASON_GPU_ERROR);
    }
}

/* nvmtl_drv_complete_fn trampoline handed to the injected G2 commit hook. May be
 * invoked synchronously from inside commit_ex2() (before it returns) or later on
 * a backend retirement thread. */
static void g2_backend_complete_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    g2_adapter_ctx *c = (g2_adapter_ctx *)user;
    if (!c || !c->adapter) return;
    int deliver = 0;
    g2_lock_acquire(&c->lock);
    if (!c->committed) {
        if (!c->has_buffered) {
            c->has_buffered = 1;
            c->buffered_seqno = seqno;
            c->buffered_status = status;
        }
        c->has_backend_status = 1;
        c->backend_status = status;
        g2_lock_release(&c->lock);
        return;
    }
    deliver = 1;
    g2_lock_release(&c->lock);
    if (deliver) g2_adapter_deliver_result(c, seqno, status);
}

nullarc_native_g2_status nullarc_native_g2_adapter_submit(
    nullarc_native_g2_adapter *adapter,
    const nullarc_native_g2_submit_request *request,
    nullarc_native_submission_id *out_id)
{
    if (out_id) {
        out_id->queue_id = 0;
        out_id->seq = 0;
    }
    if (!adapter || adapter->magic != G2_ADAPTER_MAGIC || !request) {
        return NULLARC_NATIVE_G2_ERR_ARG;
    }
    if (request->abi_version != NULLARC_NATIVE_G2_ADAPTER_ABI_VERSION ||
        request->struct_size != (uint32_t)sizeof(*request) ||
        request->flags != 0 || request->queue_id == 0) {
        return NULLARC_NATIVE_G2_ERR_ARG;
    }

    g2_adapter_ctx *c = (g2_adapter_ctx *)calloc(1, sizeof(*c));
    if (!c) return NULLARC_NATIVE_G2_ERR_TRACKER;
    atomic_init(&c->lock.v, 0);
    atomic_init(&c->signaled, 0);
    atomic_init(&c->legacy_done, 0);
    c->adapter = adapter;
    c->signal_event = request->signal_event;
    c->signal_value = request->signal_value;
    c->user_on_complete = request->on_complete;
    c->user = request->complete_user;
    c->backend_status = NVMTL_PM4_ERR_TRANSPORT;

    nullarc_native_submit_desc desc;
    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = request->queue_id;
    desc.plan_handle = request->plan_handle;
    desc.resources = request->resources;
    desc.resource_count = request->resource_count;
    desc.on_complete = g2_adapter_complete_cb;
    desc.complete_user = c;
    desc.on_fence = request->on_fence;
    desc.fence_user = request->fence_user;

    nullarc_native_submission_id id;
    id.queue_id = 0;
    id.seq = 0;
    const nullarc_native_sync_status st =
        nullarc_native_sync_submit_begin(adapter->sync, &desc, &id);
    if (st != NULLARC_NATIVE_SYNC_OK) {
        free(c);
        return NULLARC_NATIVE_G2_ERR_TRACKER;
    }
    c->id = id;

    g2_lock_acquire(&adapter->lock);
    c->next = adapter->ctxs;
    adapter->ctxs = c;
    g2_lock_release(&adapter->lock);

    const int rc = adapter->cfg.commit_ex2(
        request->capture,
        request->wait_event, request->wait_value, request->wait_satisfied,
        request->signal_event, request->signal_value,
        request->planes, request->n_planes,
        g2_backend_complete_cb, c);

    if (rc != 0) {
        g2_lock_acquire(&c->lock);
        c->committed = 1;
        c->refused = 1;
        c->has_buffered = 0;
        g2_lock_release(&c->lock);
        (void)nullarc_native_sync_submit_refuse(adapter->sync, id);
        if (out_id) *out_id = id;
        return NULLARC_NATIVE_G2_UNSUBMITTED;
    }

    uint64_t commit_seqno = 0;
    g2_lock_acquire(&c->lock);
    if (c->has_buffered) commit_seqno = c->buffered_seqno;
    g2_lock_release(&c->lock);

    const nullarc_native_sync_status cst =
        nullarc_native_sync_submit_commit(adapter->sync, id, commit_seqno);
    if (cst != NULLARC_NATIVE_SYNC_OK) {
        /* Defensive: the record must still be PENDING here. Terminate it so it
         * cannot linger, and report the tracker failure. */
        g2_lock_acquire(&c->lock);
        c->committed = 1;
        c->has_buffered = 0;
        g2_lock_release(&c->lock);
        (void)nullarc_native_sync_terminate_submission(adapter->sync, id,
                                                       NULLARC_NATIVE_REASON_ABORTED);
        if (out_id) *out_id = id;
        return NULLARC_NATIVE_G2_ERR_TRACKER;
    }

    int take_buffered = 0;
    uint64_t bseq = 0;
    nvmtl_pm4_status bst = NVMTL_PM4_OK;
    g2_lock_acquire(&c->lock);
    c->committed = 1;
    if (c->has_buffered) {
        take_buffered = 1;
        bseq = c->buffered_seqno;
        bst = c->buffered_status;
        c->has_buffered = 0;
    }
    g2_lock_release(&c->lock);
    if (take_buffered) g2_adapter_deliver_result(c, bseq, bst);

    if (out_id) *out_id = id;
    return NULLARC_NATIVE_G2_OK;
}

nullarc_native_sync_status nullarc_native_g2_adapter_note_fault(
    nullarc_native_g2_adapter *adapter,
    nullarc_native_submission_id id,
    uint64_t backend_seqno,
    nvmtl_cb_fault fault)
{
    if (!adapter || adapter->magic != G2_ADAPTER_MAGIC || !adapter->sync)
        return NULLARC_NATIVE_SYNC_ERR_ARG;
    switch (fault) {
    case NVMTL_CB_FAULT_NONE:
        return nullarc_native_sync_event_success(adapter->sync, id, backend_seqno);
    case NVMTL_CB_FAULT_TIMEOUT:
        return nullarc_native_sync_event_timeout(adapter->sync, id);
    case NVMTL_CB_FAULT_LOST:
        return nullarc_native_sync_event_failure(adapter->sync, id, backend_seqno,
                                                 NULLARC_NATIVE_REASON_DEVICE_LOST);
    case NVMTL_CB_FAULT_ENCODING:
    case NVMTL_CB_FAULT_SUBMIT:
    case NVMTL_CB_FAULT_WAIT:
    case NVMTL_CB_FAULT_PUBLISH:
    case NVMTL_CB_FAULT_EVENT:
    case NVMTL_CB_FAULT_PAGE_FAULT:
        return nullarc_native_sync_event_failure(adapter->sync, id, backend_seqno,
                                                 NULLARC_NATIVE_REASON_GPU_ERROR);
    default:
        return NULLARC_NATIVE_SYNC_ERR_ARG;
    }
}

nullarc_native_sync_status nullarc_native_g2_adapter_note_metal_error(
    nullarc_native_g2_adapter *adapter,
    nullarc_native_submission_id id,
    uint64_t backend_seqno,
    int metal_error_code)
{
    if (!adapter || adapter->magic != G2_ADAPTER_MAGIC || !adapter->sync)
        return NULLARC_NATIVE_SYNC_ERR_ARG;
    if (metal_error_code == NVMTL_CB_METAL_NONE)
        return nullarc_native_sync_event_success(adapter->sync, id, backend_seqno);
    const nvmtl_cb_fault fault = nvmtl_cb_fault_from_metal_error(metal_error_code);
    return nullarc_native_g2_adapter_note_fault(adapter, id, backend_seqno, fault);
}

nullarc_native_sync_status nullarc_native_g2_adapter_note_device_lost(
    nullarc_native_g2_adapter *adapter)
{
    if (!adapter || adapter->magic != G2_ADAPTER_MAGIC || !adapter->sync)
        return NULLARC_NATIVE_SYNC_ERR_ARG;
    return nullarc_native_sync_event_device_lost(adapter->sync);
}
