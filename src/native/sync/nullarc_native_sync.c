/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * nullarc_native_sync.c - 3G submission completion, fence and resource
 * retirement notification engine. Pure C11, standard library only; all
 * events are host-injected, there is no ioctl, GPU command or device I/O.
 */
#include "nullarc_native_sync.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    atomic_int v;
} nls_lock;

static void nls_lock_acquire(nls_lock *l)
{
    int expected = 0;
    while (!atomic_compare_exchange_weak_explicit(&l->v, &expected, 1,
                                                  memory_order_acquire, memory_order_relaxed)) {
        expected = 0;
        sched_yield();
    }
}

static void nls_lock_release(nls_lock *l)
{
    atomic_store_explicit(&l->v, 0, memory_order_release);
}

typedef struct {
    uint32_t used;
    uint32_t queue_index;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_handle;
    uint32_t resource_offset;
    uint32_t resource_count;
    nullarc_native_submission_state state;
    nullarc_native_reason reason;
    uint32_t ever_timed_out;
    uint32_t notified;
    nullarc_native_completion_fn on_complete;
    void *complete_user;
    nullarc_native_fence_fn on_fence;
    void *fence_user;
} nls_record;

typedef struct {
    uint32_t used;
    uint32_t pad0;
    uint64_t queue_id;
    uint64_t next_seq;
    uint64_t resolved_watermark;
    uint64_t active_count;
    uint64_t created_total;
    uint64_t submitted_total;
    uint64_t resolved_total;
    uint32_t watermark_all_success;
    uint32_t pad1;
} nls_queue;

struct nullarc_native_sync {
    uint32_t max_submissions;
    uint32_t max_resources;
    uint32_t max_queues;
    uint32_t pad0;
    nls_lock lock;
    nullarc_native_sync_ops ops;
    nls_record *records;
    nullarc_native_resource_handle *resources;
    nls_queue *queues;
    nullarc_native_sync_stats stats;
};

static int state_is_terminal(nullarc_native_submission_state s)
{
    return s == NULLARC_NATIVE_SUBMISSION_SUCCESS ||
           s == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED ||
           s == NULLARC_NATIVE_SUBMISSION_TERMINATED;
}

static int reason_is_terminal_failure(nullarc_native_reason r)
{
    return r == NULLARC_NATIVE_REASON_GPU_ERROR ||
           r == NULLARC_NATIVE_REASON_DEVICE_LOST ||
           r == NULLARC_NATIVE_REASON_ABORTED ||
           r == NULLARC_NATIVE_REASON_QUEUE_DESTROYED ||
           r == NULLARC_NATIVE_REASON_SHUTDOWN;
}

static nullarc_native_fence_state fence_state_of(nullarc_native_submission_state s)
{
    switch (s) {
    case NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN:
        return NULLARC_NATIVE_FENCE_IN_FLIGHT_UNKNOWN;
    case NULLARC_NATIVE_SUBMISSION_SUCCESS:
        return NULLARC_NATIVE_FENCE_SIGNALED;
    case NULLARC_NATIVE_SUBMISSION_UNSUBMITTED:
        return NULLARC_NATIVE_FENCE_UNSUBMITTED;
    case NULLARC_NATIVE_SUBMISSION_TERMINATED:
        return NULLARC_NATIVE_FENCE_ERROR;
    case NULLARC_NATIVE_SUBMISSION_PENDING:
    case NULLARC_NATIVE_SUBMISSION_IN_FLIGHT:
    default:
        return NULLARC_NATIVE_FENCE_PENDING;
    }
}

#define NLS_SET_HEADER(obj) do { \
    (obj).abi_version = NULLARC_NATIVE_SYNC_ABI_VERSION; \
    (obj).struct_size = (uint32_t)sizeof(obj); \
} while (0)

/* ---- handle helpers ----------------------------------------------------------- */

int nullarc_native_resource_handle_is_valid(nullarc_native_resource_handle handle)
{
    return handle != 0 && (uint32_t)(handle >> 32) != 0;
}

nullarc_native_resource_handle nullarc_native_resource_handle_make(uint32_t index, uint32_t generation)
{
    if (generation == 0) return 0;
    return ((uint64_t)generation << 32) | (uint64_t)index;
}

uint32_t nullarc_native_resource_handle_index(nullarc_native_resource_handle handle)
{
    return (uint32_t)(handle & 0xFFFFFFFFu);
}

uint32_t nullarc_native_resource_handle_generation(nullarc_native_resource_handle handle)
{
    return (uint32_t)(handle >> 32);
}

/* ---- lookup helpers (caller holds engine lock) -------------------------------- */

static int queue_find_locked(const nullarc_native_sync *sync, uint64_t queue_id)
{
    for (uint32_t i = 0; i < sync->max_queues; i++) {
        if (sync->queues[i].used && sync->queues[i].queue_id == queue_id)
            return (int)i;
    }
    return -1;
}

static int queue_slot_free_locked(const nullarc_native_sync *sync)
{
    for (uint32_t i = 0; i < sync->max_queues; i++) {
        if (!sync->queues[i].used) return (int)i;
    }
    return -1;
}

static int record_find_locked(const nullarc_native_sync *sync, uint64_t queue_id, uint64_t seq)
{
    if (seq == 0) return -1;
    for (uint32_t i = 0; i < sync->max_submissions; i++) {
        if (sync->records[i].used &&
            sync->records[i].queue_id == queue_id &&
            sync->records[i].seq == seq)
            return (int)i;
    }
    return -1;
}

static int record_slot_free_locked(const nullarc_native_sync *sync)
{
    for (uint32_t i = 0; i < sync->max_submissions; i++) {
        if (!sync->records[i].used) return (int)i;
    }
    return -1;
}

/* Fill and possibly emit queue progress when the contiguous terminal watermark advances. */
static int queue_advance_locked(nullarc_native_sync *sync, uint32_t queue_index,
                                nullarc_native_queue_progress *out)
{
    nls_queue *q = &sync->queues[queue_index];
    uint64_t wm = q->resolved_watermark;
    int all_success = q->watermark_all_success != 0;

    for (;;) {
        if (wm == UINT64_MAX) break;
        const uint64_t next = wm + 1;
        int found = -1;
        for (uint32_t i = 0; i < sync->max_submissions; i++) {
            const nls_record *r = &sync->records[i];
            if (r->used && r->queue_index == queue_index && r->seq == next) {
                found = (int)i;
                break;
            }
        }
        if (found < 0) break;
        const nls_record *r = &sync->records[found];
        if (!state_is_terminal(r->state)) break;
        if (r->state != NULLARC_NATIVE_SUBMISSION_SUCCESS) all_success = 0;
        wm = next;
    }

    if (wm == q->resolved_watermark) return 0;
    q->resolved_watermark = wm;
    q->watermark_all_success = all_success ? 1u : 0u;
    if (out) {
        memset(out, 0, sizeof(*out));
        NLS_SET_HEADER(*out);
        out->queue_id = q->queue_id;
        out->resolved_through_seq = wm;
        out->active_count = q->active_count;
        out->all_success = all_success ? 1u : 0u;
    }
    if (sync->ops.queue_progress) sync->stats.queue_progress_notifications++;
    return 1;
}

/* Transition a non-terminal record to its terminal state. Caller holds lock. */
static void terminal_transition_locked(nullarc_native_sync *sync, uint32_t index,
                                       nullarc_native_submission_state new_state,
                                       nullarc_native_reason new_reason)
{
    nls_record *r = &sync->records[index];
    nls_queue *q = &sync->queues[r->queue_index];

    switch (r->state) {
    case NULLARC_NATIVE_SUBMISSION_PENDING:
        if (sync->stats.pending_submissions > 0) sync->stats.pending_submissions--;
        break;
    case NULLARC_NATIVE_SUBMISSION_IN_FLIGHT:
        if (sync->stats.in_flight_submissions > 0) sync->stats.in_flight_submissions--;
        break;
    case NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN:
        if (sync->stats.in_flight_unknown_submissions > 0)
            sync->stats.in_flight_unknown_submissions--;
        break;
    default:
        break;
    }
    if (q->active_count > 0) q->active_count--;

    r->state = new_state;
    r->reason = new_reason;
    r->notified = 1;
    q->resolved_total++;

    switch (new_state) {
    case NULLARC_NATIVE_SUBMISSION_SUCCESS:
        sync->stats.submissions_success++;
        break;
    case NULLARC_NATIVE_SUBMISSION_UNSUBMITTED:
        sync->stats.submissions_unsubmitted++;
        break;
    case NULLARC_NATIVE_SUBMISSION_TERMINATED:
        sync->stats.submissions_terminated++;
        break;
    default:
        break;
    }

    if (r->resource_count > 0 && sync->ops.resource_retire)
        sync->stats.resource_retire_notifications += r->resource_count;
    if (r->plan_handle != 0 && sync->ops.plan_retire)
        sync->stats.plan_retire_notifications++;
    if (r->on_fence) sync->stats.fence_notifications++;
    if (r->on_complete) sync->stats.completion_notifications++;
}

/* ---- payload builders / dispatch (called without lock) ------------------------ */

static void fill_retirement(const nls_record *r, nullarc_native_resource_handle resource,
                            nullarc_native_retirement *out)
{
    memset(out, 0, sizeof(*out));
    NLS_SET_HEADER(*out);
    out->queue_id = r->queue_id;
    out->seq = r->seq;
    out->backend_seqno = r->backend_seqno;
    out->plan_handle = r->plan_handle;
    out->resource = resource;
    out->timed_out_before_resolution = r->ever_timed_out ? 1u : 0u;
    out->state = r->state;
    out->reason = r->reason;
}

static void fill_completion(const nls_record *r, nullarc_native_completion_event *out)
{
    memset(out, 0, sizeof(*out));
    NLS_SET_HEADER(*out);
    out->queue_id = r->queue_id;
    out->seq = r->seq;
    out->backend_seqno = r->backend_seqno;
    out->plan_handle = r->plan_handle;
    out->resource_count = r->resource_count;
    out->timed_out_before_resolution = r->ever_timed_out ? 1u : 0u;
    out->state = r->state;
    out->reason = r->reason;
}

static void fill_fence(const nls_record *r, nullarc_native_fence_info *out)
{
    memset(out, 0, sizeof(*out));
    NLS_SET_HEADER(*out);
    out->queue_id = r->queue_id;
    out->seq = r->seq;
    out->backend_seqno = r->backend_seqno;
    out->plan_handle = r->plan_handle;
    out->timed_out_before_resolution = r->ever_timed_out ? 1u : 0u;
    out->state = fence_state_of(r->state);
    out->submission_state = r->state;
    out->reason = r->reason;
}

static void dispatch_record(nullarc_native_sync *sync, uint32_t index)
{
    const nls_record *r = &sync->records[index];
    if (!r->used || !state_is_terminal(r->state) || !r->notified) return;

    if (r->resource_count > 0 && sync->ops.resource_retire) {
        for (uint32_t i = 0; i < r->resource_count; i++) {
            const nullarc_native_resource_handle h =
                sync->resources[(size_t)r->resource_offset + i];
            nullarc_native_retirement info;
            fill_retirement(r, h, &info);
            sync->ops.resource_retire(sync->ops.ctx, h, &info);
        }
    }
    if (r->plan_handle != 0 && sync->ops.plan_retire) {
        nullarc_native_retirement info;
        fill_retirement(r, 0, &info);
        sync->ops.plan_retire(sync->ops.ctx, r->plan_handle, &info);
    }
    if (r->on_fence) {
        nullarc_native_fence_info info;
        fill_fence(r, &info);
        r->on_fence(r->fence_user, &info);
    }
    if (r->on_complete) {
        nullarc_native_completion_event ev;
        fill_completion(r, &ev);
        r->on_complete(r->complete_user, &ev);
    }
}

static void dispatch_queue_progress(nullarc_native_sync *sync,
                                    const nullarc_native_queue_progress *progress)
{
    if (sync->ops.queue_progress && progress)
        sync->ops.queue_progress(sync->ops.ctx, progress);
}

/* ---- strings / names ---------------------------------------------------------- */

uint32_t nullarc_native_sync_abi_version(void)
{
    return NULLARC_NATIVE_SYNC_ABI_VERSION;
}

int nullarc_native_sync_state_is_terminal(nullarc_native_submission_state state)
{
    return state_is_terminal(state);
}

const char *nullarc_native_sync_status_name(nullarc_native_sync_status status)
{
    switch (status) {
    case NULLARC_NATIVE_SYNC_OK: return "ok";
    case NULLARC_NATIVE_SYNC_DUPLICATE: return "duplicate";
    case NULLARC_NATIVE_SYNC_ERR_ARG: return "invalid-argument";
    case NULLARC_NATIVE_SYNC_ERR_STATE: return "invalid-state";
    case NULLARC_NATIVE_SYNC_ERR_NOT_FOUND: return "not-found";
    case NULLARC_NATIVE_SYNC_ERR_CAPACITY: return "capacity";
    case NULLARC_NATIVE_SYNC_ERR_RESOURCE: return "resource-rejected";
    case NULLARC_NATIVE_SYNC_ERR_PLAN: return "plan-rejected";
    case NULLARC_NATIVE_SYNC_ERR_SEQ: return "seq-mismatch";
    case NULLARC_NATIVE_SYNC_ERR_MEMORY: return "out-of-memory";
    default: return "unknown-status";
    }
}

const char *nullarc_native_sync_state_name(nullarc_native_submission_state state)
{
    switch (state) {
    case NULLARC_NATIVE_SUBMISSION_PENDING: return "pending";
    case NULLARC_NATIVE_SUBMISSION_IN_FLIGHT: return "in-flight";
    case NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN: return "in-flight-unknown";
    case NULLARC_NATIVE_SUBMISSION_SUCCESS: return "success";
    case NULLARC_NATIVE_SUBMISSION_UNSUBMITTED: return "unsubmitted";
    case NULLARC_NATIVE_SUBMISSION_TERMINATED: return "terminated";
    default: return "unknown-state";
    }
}

const char *nullarc_native_sync_reason_name(nullarc_native_reason reason)
{
    switch (reason) {
    case NULLARC_NATIVE_REASON_NONE: return "none";
    case NULLARC_NATIVE_REASON_SUBMIT_REFUSED: return "submit-refused";
    case NULLARC_NATIVE_REASON_TIMEOUT: return "timeout";
    case NULLARC_NATIVE_REASON_GPU_ERROR: return "gpu-error";
    case NULLARC_NATIVE_REASON_DEVICE_LOST: return "device-lost";
    case NULLARC_NATIVE_REASON_ABORTED: return "aborted";
    case NULLARC_NATIVE_REASON_QUEUE_DESTROYED: return "queue-destroyed";
    case NULLARC_NATIVE_REASON_SHUTDOWN: return "shutdown";
    default: return "unknown-reason";
    }
}

const char *nullarc_native_sync_fence_state_name(nullarc_native_fence_state state)
{
    switch (state) {
    case NULLARC_NATIVE_FENCE_PENDING: return "pending";
    case NULLARC_NATIVE_FENCE_IN_FLIGHT_UNKNOWN: return "in-flight-unknown";
    case NULLARC_NATIVE_FENCE_SIGNALED: return "signaled";
    case NULLARC_NATIVE_FENCE_UNSUBMITTED: return "unsubmitted";
    case NULLARC_NATIVE_FENCE_ERROR: return "error";
    default: return "unknown-fence-state";
    }
}

/* ---- config / lifecycle ------------------------------------------------------- */

void nullarc_native_sync_config_init(nullarc_native_sync_config *config)
{
    if (!config) return;
    memset(config, 0, sizeof(*config));
    config->abi_version = NULLARC_NATIVE_SYNC_ABI_VERSION;
    config->struct_size = (uint32_t)sizeof(*config);
    config->max_submissions = NULLARC_NATIVE_SYNC_DEFAULT_MAX_SUBMISSIONS;
    config->max_resources_per_submission = NULLARC_NATIVE_SYNC_DEFAULT_MAX_RESOURCES;
    config->max_queues = NULLARC_NATIVE_SYNC_DEFAULT_MAX_QUEUES;
}

void nullarc_native_submit_desc_init(nullarc_native_submit_desc *desc)
{
    if (!desc) return;
    memset(desc, 0, sizeof(*desc));
    desc->abi_version = NULLARC_NATIVE_SYNC_ABI_VERSION;
    desc->struct_size = (uint32_t)sizeof(*desc);
}

nullarc_native_sync *nullarc_native_sync_create(const nullarc_native_sync_config *config)
{
    uint32_t max_sub = NULLARC_NATIVE_SYNC_DEFAULT_MAX_SUBMISSIONS;
    uint32_t max_res = NULLARC_NATIVE_SYNC_DEFAULT_MAX_RESOURCES;
    uint32_t max_q = NULLARC_NATIVE_SYNC_DEFAULT_MAX_QUEUES;
    nullarc_native_sync_ops ops;
    memset(&ops, 0, sizeof(ops));

    if (config) {
        if (config->abi_version != NULLARC_NATIVE_SYNC_ABI_VERSION ||
            config->struct_size != (uint32_t)sizeof(*config) ||
            config->flags != 0) {
            return NULL;
        }
        for (uint32_t i = 0; i < 4; i++) {
            if (config->ops.reserved[i] != 0) return NULL;
        }
        max_sub = config->max_submissions ? config->max_submissions
                                          : NULLARC_NATIVE_SYNC_DEFAULT_MAX_SUBMISSIONS;
        max_res = config->max_resources_per_submission
                      ? config->max_resources_per_submission
                      : NULLARC_NATIVE_SYNC_DEFAULT_MAX_RESOURCES;
        max_q = config->max_queues ? config->max_queues
                                   : NULLARC_NATIVE_SYNC_DEFAULT_MAX_QUEUES;
        if (max_sub > NULLARC_NATIVE_SYNC_MAX_SUBMISSIONS ||
            max_res > NULLARC_NATIVE_SYNC_MAX_RESOURCES ||
            max_q > NULLARC_NATIVE_SYNC_MAX_QUEUES) {
            return NULL;
        }
        ops = config->ops;
    }

    nullarc_native_sync *sync = (nullarc_native_sync *)calloc(1, sizeof(*sync));
    if (!sync) return NULL;
    atomic_init(&sync->lock.v, 0);
    sync->max_submissions = max_sub;
    sync->max_resources = max_res;
    sync->max_queues = max_q;
    sync->ops = ops;
    sync->records = (nls_record *)calloc((size_t)max_sub, sizeof(nls_record));
    sync->resources = (nullarc_native_resource_handle *)calloc(
        (size_t)max_sub * (size_t)max_res, sizeof(nullarc_native_resource_handle));
    sync->queues = (nls_queue *)calloc((size_t)max_q, sizeof(nls_queue));
    if (!sync->records || !sync->resources || !sync->queues) {
        free(sync->records);
        free(sync->resources);
        free(sync->queues);
        free(sync);
        return NULL;
    }
    sync->stats.abi_version = NULLARC_NATIVE_SYNC_ABI_VERSION;
    sync->stats.struct_size = (uint32_t)sizeof(sync->stats);
    return sync;
}

static nullarc_native_sync_status terminate_many(nullarc_native_sync *sync,
                                                 int has_queue_filter, uint64_t queue_id,
                                                 nullarc_native_reason reason,
                                                 int is_device_lost)
{
    if (!sync) return NULLARC_NATIVE_SYNC_ERR_ARG;
    if (reason == NULLARC_NATIVE_REASON_NONE) reason = NULLARC_NATIVE_REASON_ABORTED;
    if (!reason_is_terminal_failure(reason)) return NULLARC_NATIVE_SYNC_ERR_ARG;

    uint32_t *indices = (uint32_t *)calloc((size_t)sync->max_submissions, sizeof(uint32_t));
    nullarc_native_queue_progress *qps =
        (nullarc_native_queue_progress *)calloc((size_t)sync->max_queues,
                                                sizeof(nullarc_native_queue_progress));
    if (!indices || !qps) {
        free(indices);
        free(qps);
        return NULLARC_NATIVE_SYNC_ERR_MEMORY;
    }

    uint32_t count = 0;
    uint32_t qp_count = 0;

    nls_lock_acquire(&sync->lock);
    int filter_index = -1;
    if (has_queue_filter) {
        filter_index = queue_find_locked(sync, queue_id);
        if (filter_index < 0) {
            nls_lock_release(&sync->lock);
            free(indices);
            free(qps);
            return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
        }
    }
    if (is_device_lost) sync->stats.device_lost_events++;

    for (uint32_t i = 0; i < sync->max_submissions; i++) {
        nls_record *r = &sync->records[i];
        if (!r->used || state_is_terminal(r->state)) continue;
        if (has_queue_filter && (int)r->queue_index != filter_index) continue;
        if (r->state == NULLARC_NATIVE_SUBMISSION_PENDING) {
            terminal_transition_locked(sync, i, NULLARC_NATIVE_SUBMISSION_UNSUBMITTED,
                                       NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
        } else {
            terminal_transition_locked(sync, i, NULLARC_NATIVE_SUBMISSION_TERMINATED, reason);
        }
        indices[count++] = i;
    }

    for (uint32_t qi = 0; qi < sync->max_queues; qi++) {
        if (!sync->queues[qi].used) continue;
        if (queue_advance_locked(sync, qi, &qps[qp_count])) qp_count++;
    }
    nls_lock_release(&sync->lock);

    for (uint32_t i = 0; i < count; i++) dispatch_record(sync, indices[i]);
    for (uint32_t i = 0; i < qp_count; i++) dispatch_queue_progress(sync, &qps[i]);

    free(indices);
    free(qps);
    return NULLARC_NATIVE_SYNC_OK;
}

int nullarc_native_sync_destroy(nullarc_native_sync *sync)
{
    if (!sync) return 0;
    (void)terminate_many(sync, 0, 0, NULLARC_NATIVE_REASON_SHUTDOWN, 0);
    free(sync->records);
    free(sync->resources);
    free(sync->queues);
    free(sync);
    return 0;
}

/* ---- submission lifecycle ----------------------------------------------------- */

nullarc_native_sync_status nullarc_native_sync_submit_begin(nullarc_native_sync *sync,
                                                            const nullarc_native_submit_desc *desc,
                                                            nullarc_native_submission_id *out_id)
{
    if (!sync || !desc || !out_id) return NULLARC_NATIVE_SYNC_ERR_ARG;
    if (desc->abi_version != NULLARC_NATIVE_SYNC_ABI_VERSION ||
        desc->struct_size != (uint32_t)sizeof(*desc) ||
        desc->flags != 0) {
        return NULLARC_NATIVE_SYNC_ERR_ARG;
    }
    if (desc->queue_id == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    if (desc->resource_count > sync->max_resources) return NULLARC_NATIVE_SYNC_ERR_CAPACITY;
    if (desc->resource_count > 0 && !desc->resources) return NULLARC_NATIVE_SYNC_ERR_ARG;
    if (desc->resource_count > 0 && !sync->ops.resource_retire) return NULLARC_NATIVE_SYNC_ERR_ARG;

    nullarc_native_resource_handle local[NULLARC_NATIVE_SYNC_MAX_RESOURCES];
    memset(local, 0, sizeof(local));
    for (uint32_t i = 0; i < desc->resource_count; i++) {
        const nullarc_native_resource_handle h = desc->resources[i];
        if (!nullarc_native_resource_handle_is_valid(h)) return NULLARC_NATIVE_SYNC_ERR_RESOURCE;
        for (uint32_t j = 0; j < i; j++) {
            if (local[j] == h) return NULLARC_NATIVE_SYNC_ERR_RESOURCE;
        }
        local[i] = h;
    }
    if (desc->resource_count > 0 && sync->ops.validate_resource) {
        for (uint32_t i = 0; i < desc->resource_count; i++) {
            if (sync->ops.validate_resource(sync->ops.ctx, local[i]) != 0)
                return NULLARC_NATIVE_SYNC_ERR_RESOURCE;
        }
    }
    if (desc->plan_handle != 0 && sync->ops.validate_plan) {
        if (sync->ops.validate_plan(sync->ops.ctx, desc->plan_handle) != 0)
            return NULLARC_NATIVE_SYNC_ERR_PLAN;
    }

    nls_lock_acquire(&sync->lock);
    const int rec_idx = record_slot_free_locked(sync);
    if (rec_idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_CAPACITY;
    }
    int q_idx = queue_find_locked(sync, desc->queue_id);
    if (q_idx < 0) {
        q_idx = queue_slot_free_locked(sync);
        if (q_idx < 0) {
            nls_lock_release(&sync->lock);
            return NULLARC_NATIVE_SYNC_ERR_CAPACITY;
        }
        nls_queue *nq = &sync->queues[q_idx];
        memset(nq, 0, sizeof(*nq));
        nq->used = 1;
        nq->queue_id = desc->queue_id;
        nq->next_seq = 1;
        nq->watermark_all_success = 1;
    }
    nls_queue *q = &sync->queues[q_idx];
    if (q->next_seq == 0 || q->next_seq == UINT64_MAX) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_CAPACITY;
    }
    const uint64_t seq = q->next_seq;
    q->next_seq = seq + 1;

    nls_record *r = &sync->records[rec_idx];
    memset(r, 0, sizeof(*r));
    r->used = 1;
    r->queue_index = (uint32_t)q_idx;
    r->queue_id = desc->queue_id;
    r->seq = seq;
    r->backend_seqno = 0;
    r->plan_handle = desc->plan_handle;
    r->resource_offset = (uint32_t)rec_idx * sync->max_resources;
    r->resource_count = desc->resource_count;
    for (uint32_t i = 0; i < desc->resource_count; i++)
        sync->resources[(size_t)r->resource_offset + i] = local[i];
    r->state = NULLARC_NATIVE_SUBMISSION_PENDING;
    r->reason = NULLARC_NATIVE_REASON_NONE;
    r->on_complete = desc->on_complete;
    r->complete_user = desc->complete_user;
    r->on_fence = desc->on_fence;
    r->fence_user = desc->fence_user;

    q->active_count++;
    q->created_total++;
    sync->stats.submissions_created++;
    sync->stats.pending_submissions++;
    nls_lock_release(&sync->lock);

    out_id->queue_id = desc->queue_id;
    out_id->seq = seq;
    return NULLARC_NATIVE_SYNC_OK;
}

nullarc_native_sync_status nullarc_native_sync_submit_commit(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id,
                                                             uint64_t backend_seqno)
{
    if (!sync || id.queue_id == 0 || id.seq == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    nls_lock_acquire(&sync->lock);
    const int idx = record_find_locked(sync, id.queue_id, id.seq);
    if (idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
    }
    nls_record *r = &sync->records[idx];
    if (r->state != NULLARC_NATIVE_SUBMISSION_PENDING) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_STATE;
    }
    nls_queue *q = &sync->queues[r->queue_index];
    r->backend_seqno = backend_seqno;
    r->state = NULLARC_NATIVE_SUBMISSION_IN_FLIGHT;
    r->reason = NULLARC_NATIVE_REASON_NONE;
    q->submitted_total++;
    if (sync->stats.pending_submissions > 0) sync->stats.pending_submissions--;
    sync->stats.in_flight_submissions++;
    sync->stats.submissions_submitted++;
    nls_lock_release(&sync->lock);
    return NULLARC_NATIVE_SYNC_OK;
}

nullarc_native_sync_status nullarc_native_sync_submit_refuse(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id)
{
    if (!sync || id.queue_id == 0 || id.seq == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    nullarc_native_queue_progress qp;
    int have_qp = 0;

    nls_lock_acquire(&sync->lock);
    const int idx = record_find_locked(sync, id.queue_id, id.seq);
    if (idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
    }
    nls_record *r = &sync->records[idx];
    if (state_is_terminal(r->state)) {
        sync->stats.duplicate_completions++;
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_DUPLICATE;
    }
    if (r->state != NULLARC_NATIVE_SUBMISSION_PENDING) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_STATE;
    }
    terminal_transition_locked(sync, (uint32_t)idx, NULLARC_NATIVE_SUBMISSION_UNSUBMITTED,
                               NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    have_qp = queue_advance_locked(sync, r->queue_index, &qp);
    nls_lock_release(&sync->lock);

    dispatch_record(sync, (uint32_t)idx);
    if (have_qp) dispatch_queue_progress(sync, &qp);
    return NULLARC_NATIVE_SYNC_OK;
}

/* ---- completion / timeout / termination events -------------------------------- */

static nullarc_native_sync_status complete_event(nullarc_native_sync *sync,
                                                 nullarc_native_submission_id id,
                                                 uint64_t backend_seqno,
                                                 int success,
                                                 nullarc_native_reason reason)
{
    if (!sync || id.queue_id == 0 || id.seq == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    if (!success) {
        if (reason == NULLARC_NATIVE_REASON_NONE) reason = NULLARC_NATIVE_REASON_GPU_ERROR;
        if (!reason_is_terminal_failure(reason)) return NULLARC_NATIVE_SYNC_ERR_ARG;
    } else {
        reason = NULLARC_NATIVE_REASON_NONE;
    }

    nullarc_native_queue_progress qp;
    int have_qp = 0;

    nls_lock_acquire(&sync->lock);
    const int idx = record_find_locked(sync, id.queue_id, id.seq);
    if (idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
    }
    nls_record *r = &sync->records[idx];
    if (state_is_terminal(r->state)) {
        sync->stats.duplicate_completions++;
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_DUPLICATE;
    }
    if (r->state != NULLARC_NATIVE_SUBMISSION_IN_FLIGHT &&
        r->state != NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_STATE;
    }
    if (backend_seqno != 0 && r->backend_seqno != 0 && backend_seqno != r->backend_seqno) {
        sync->stats.seq_mismatch_rejections++;
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_SEQ;
    }
    if (r->backend_seqno == 0 && backend_seqno != 0) r->backend_seqno = backend_seqno;

    if (success) {
        terminal_transition_locked(sync, (uint32_t)idx, NULLARC_NATIVE_SUBMISSION_SUCCESS,
                                   NULLARC_NATIVE_REASON_NONE);
    } else {
        terminal_transition_locked(sync, (uint32_t)idx, NULLARC_NATIVE_SUBMISSION_TERMINATED,
                                   reason);
    }
    have_qp = queue_advance_locked(sync, r->queue_index, &qp);
    nls_lock_release(&sync->lock);

    dispatch_record(sync, (uint32_t)idx);
    if (have_qp) dispatch_queue_progress(sync, &qp);
    return NULLARC_NATIVE_SYNC_OK;
}

nullarc_native_sync_status nullarc_native_sync_event_success(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id,
                                                             uint64_t backend_seqno)
{
    return complete_event(sync, id, backend_seqno, 1, NULLARC_NATIVE_REASON_NONE);
}

nullarc_native_sync_status nullarc_native_sync_event_failure(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id,
                                                             uint64_t backend_seqno,
                                                             nullarc_native_reason reason)
{
    return complete_event(sync, id, backend_seqno, 0, reason);
}

nullarc_native_sync_status nullarc_native_sync_event_timeout(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id)
{
    if (!sync || id.queue_id == 0 || id.seq == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    nls_lock_acquire(&sync->lock);
    const int idx = record_find_locked(sync, id.queue_id, id.seq);
    if (idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
    }
    nls_record *r = &sync->records[idx];
    if (state_is_terminal(r->state)) {
        sync->stats.duplicate_completions++;
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_DUPLICATE;
    }
    if (r->state == NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN) {
        sync->stats.repeated_timeouts++;
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_DUPLICATE;
    }
    if (r->state != NULLARC_NATIVE_SUBMISSION_IN_FLIGHT) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_STATE;
    }
    r->state = NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN;
    r->reason = NULLARC_NATIVE_REASON_TIMEOUT;
    r->ever_timed_out = 1;
    if (sync->stats.in_flight_submissions > 0) sync->stats.in_flight_submissions--;
    sync->stats.in_flight_unknown_submissions++;
    sync->stats.timeouts++;
    nls_lock_release(&sync->lock);
    return NULLARC_NATIVE_SYNC_OK;
}

nullarc_native_sync_status nullarc_native_sync_event_device_lost(nullarc_native_sync *sync)
{
    return terminate_many(sync, 0, 0, NULLARC_NATIVE_REASON_DEVICE_LOST, 1);
}

nullarc_native_sync_status nullarc_native_sync_terminate_submission(nullarc_native_sync *sync,
                                                                    nullarc_native_submission_id id,
                                                                    nullarc_native_reason reason)
{
    if (!sync || id.queue_id == 0 || id.seq == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    if (reason == NULLARC_NATIVE_REASON_NONE) reason = NULLARC_NATIVE_REASON_ABORTED;
    if (!reason_is_terminal_failure(reason)) return NULLARC_NATIVE_SYNC_ERR_ARG;

    nullarc_native_queue_progress qp;
    int have_qp = 0;

    nls_lock_acquire(&sync->lock);
    const int idx = record_find_locked(sync, id.queue_id, id.seq);
    if (idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
    }
    nls_record *r = &sync->records[idx];
    if (state_is_terminal(r->state)) {
        sync->stats.duplicate_completions++;
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_DUPLICATE;
    }
    if (r->state == NULLARC_NATIVE_SUBMISSION_PENDING) {
        terminal_transition_locked(sync, (uint32_t)idx, NULLARC_NATIVE_SUBMISSION_UNSUBMITTED,
                                   NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    } else {
        terminal_transition_locked(sync, (uint32_t)idx, NULLARC_NATIVE_SUBMISSION_TERMINATED,
                                   reason);
    }
    have_qp = queue_advance_locked(sync, r->queue_index, &qp);
    nls_lock_release(&sync->lock);

    dispatch_record(sync, (uint32_t)idx);
    if (have_qp) dispatch_queue_progress(sync, &qp);
    return NULLARC_NATIVE_SYNC_OK;
}

nullarc_native_sync_status nullarc_native_sync_terminate_queue(nullarc_native_sync *sync,
                                                               nullarc_native_queue_id queue_id,
                                                               nullarc_native_reason reason)
{
    if (!sync || queue_id == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    return terminate_many(sync, 1, queue_id, reason, 0);
}

nullarc_native_sync_status nullarc_native_sync_terminate_all(nullarc_native_sync *sync,
                                                             nullarc_native_reason reason)
{
    if (!sync) return NULLARC_NATIVE_SYNC_ERR_ARG;
    return terminate_many(sync, 0, 0, reason, 0);
}

/* ---- queries ------------------------------------------------------------------ */

nullarc_native_sync_status nullarc_native_sync_submission_query(nullarc_native_sync *sync,
                                                                nullarc_native_submission_id id,
                                                                nullarc_native_submission_info *out)
{
    if (!sync || !out || id.queue_id == 0 || id.seq == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    nls_lock_acquire(&sync->lock);
    const int idx = record_find_locked(sync, id.queue_id, id.seq);
    if (idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
    }
    const nls_record *r = &sync->records[idx];
    memset(out, 0, sizeof(*out));
    NLS_SET_HEADER(*out);
    out->queue_id = r->queue_id;
    out->seq = r->seq;
    out->backend_seqno = r->backend_seqno;
    out->plan_handle = r->plan_handle;
    out->resource_count = r->resource_count;
    out->timed_out_before_resolution = r->ever_timed_out ? 1u : 0u;
    out->state = r->state;
    out->reason = r->reason;
    nls_lock_release(&sync->lock);
    return NULLARC_NATIVE_SYNC_OK;
}

nullarc_native_sync_status nullarc_native_sync_fence_query(nullarc_native_sync *sync,
                                                           nullarc_native_submission_id id,
                                                           nullarc_native_fence_info *out)
{
    if (!sync || !out || id.queue_id == 0 || id.seq == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    nls_lock_acquire(&sync->lock);
    const int idx = record_find_locked(sync, id.queue_id, id.seq);
    if (idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
    }
    fill_fence(&sync->records[idx], out);
    nls_lock_release(&sync->lock);
    return NULLARC_NATIVE_SYNC_OK;
}

nullarc_native_sync_status nullarc_native_sync_queue_query(nullarc_native_sync *sync,
                                                           nullarc_native_queue_id queue_id,
                                                           nullarc_native_queue_info *out)
{
    if (!sync || !out || queue_id == 0) return NULLARC_NATIVE_SYNC_ERR_ARG;
    nls_lock_acquire(&sync->lock);
    const int idx = queue_find_locked(sync, queue_id);
    if (idx < 0) {
        nls_lock_release(&sync->lock);
        return NULLARC_NATIVE_SYNC_ERR_NOT_FOUND;
    }
    const nls_queue *q = &sync->queues[idx];
    memset(out, 0, sizeof(*out));
    NLS_SET_HEADER(*out);
    out->queue_id = q->queue_id;
    out->next_seq = q->next_seq;
    out->resolved_through_seq = q->resolved_watermark;
    out->active_count = q->active_count;
    out->created_total = q->created_total;
    out->submitted_total = q->submitted_total;
    out->resolved_total = q->resolved_total;
    out->all_success = q->watermark_all_success;
    nls_lock_release(&sync->lock);
    return NULLARC_NATIVE_SYNC_OK;
}

nullarc_native_sync_status nullarc_native_sync_get_stats(nullarc_native_sync *sync,
                                                         nullarc_native_sync_stats *out)
{
    if (!sync || !out) return NULLARC_NATIVE_SYNC_ERR_ARG;
    nls_lock_acquire(&sync->lock);
    *out = sync->stats;
    nls_lock_release(&sync->lock);
    NLS_SET_HEADER(*out);
    return NULLARC_NATIVE_SYNC_OK;
}
