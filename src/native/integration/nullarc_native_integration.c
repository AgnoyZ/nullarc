/*
 * NullArc - Item 337 native integration C ABI implementation.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Real offline glue across 3D runtime, 3E resources, 3F immutable plans and
 * 3G sync/completion. No GPU submission, no Vulkan/RADV/Turnip/metal2vulkan,
 * no libLLVM, no dynamic-loader fallback. See nullarc_native_integration.h.
 */
#include "nullarc_native_integration.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INTEG_MAX_PLANS_DEFAULT   64u
#define INTEG_MAX_PLANS_LIMIT     1024u
#define INTEG_MAX_QUEUES_DEFAULT  16u
#define INTEG_MAX_QUEUES_LIMIT    64u
#define INTEG_MAX_SOURCES         NVMTL_NATIVE_PLAN_MAX_PASSES
#define INTEG_MAX_SYNC_RESOURCES  NVMTL_NATIVE_PLAN_MAX_RESOURCES

typedef struct {
    uint8_t active;
    uint8_t delivered;
    uint8_t claimed;
    uint8_t from_3f;
    uint8_t reserved[4];
    nvmtl_n3d_submit_seq_t seq;
    uint64_t queue_id;
    uint64_t backend_seqno;
    nvmtl_n3d_cmdbuf_handle_t cmdbuf;
    nvmtl_n3d_plan_handle_t plan;
    uint64_t plan_digest;
    nullarc_native_submission_state sync_state;
    nullarc_native_reason sync_reason;
    uint32_t timed_out_before_resolution;
    nvmtl_n3d_status_t d3_status;
} tracked_sub_t;

typedef struct {
    uint8_t active;
    uint8_t kind;
    uint8_t reserved[2];
    uint32_t cap;
    nvmtl_n3d_queue_handle_t queue;
    uint64_t next_deliver_seq;
    uint64_t last_issued_seq;
    tracked_sub_t *ring;
} integ_queue_t;

typedef struct {
    uint8_t active;
    uint8_t owner_released;
    uint8_t reserved[2];
    uint32_t slot_index;
    uint32_t generation;
    uint32_t ref_count;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t resource_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    nvmtl_native_plan_t *plan;
    uint64_t digest;
    nvmtl_n3d_resource_handle_t *resources;
    nullarc_native_res_lease *leases;
} plan_slot_t;

typedef struct {
    nvmtl_n3d_queue_handle_t queue;
    uint64_t seq;
    nvmtl_n3d_status_t status;
    uint8_t from_3f;
    nullarc_native_submission_state sync_state;
    uint64_t plan_digest;
} delivery_action_t;

struct nullarc_native_integration {
    uint32_t magic;
    uint32_t reserved;
    nullarc_native_integration_config_t config;
    pthread_mutex_t state_lock; /* recursive */
    pthread_mutex_t event_lock; /* serializes event injection + delivery flush */
    uint8_t locks_ready;
    uint8_t fatal_seq_desync;
    uint8_t lost_3g;
    uint8_t lost_delivered_3d;
    nvmtl_native_device *device;
    nullarc_native_res_manager *res;
    nullarc_native_sync *sync;
    nvmtl_n3d_device_handle_t n3d_dev;
    plan_slot_t *plans;
    uint32_t plan_cap;
    integ_queue_t *queues;
    uint32_t queue_cap;
    nullarc_native_integration_stats_t stats;
};

#define INTEG_MAGIC 0x4933734Eu /* "I3sN" */

static _Thread_local int tls_3e_depth;
static _Thread_local nullarc_native_integration *tls_3e_owner;
static _Thread_local const nvmtl_native_completion_ops_t *tls_3f_completion;

/* ---- Small helpers ------------------------------------------------------- */

static void integ_lock(nullarc_native_integration *integ)
{
    (void)pthread_mutex_lock(&integ->state_lock);
}

static void integ_unlock(nullarc_native_integration *integ)
{
    (void)pthread_mutex_unlock(&integ->state_lock);
}

static int integ_err(char *err, size_t err_len, const char *msg)
{
    if (err && err_len > 0u) {
        if (msg) (void)snprintf(err, err_len, "%s", msg);
        else err[0] = '\0';
    }
    return NULLARC_NATIVE_INTEG_ERR_ARG;
}

static nvmtl_n3d_resource_handle_t wire_from_res_locked(nullarc_native_res_handle handle)
{
    if (!nullarc_native_res_handle_is_valid(handle)) return 0u;
    uint32_t gen = nullarc_native_res_handle_generation(handle);
    uint32_t idx = nullarc_native_res_handle_index(handle);
    if (gen == 0u || idx == UINT32_MAX) return 0u;
    return ((uint64_t)gen << 32) | (uint64_t)(idx + 1u);
}

static int wire_to_res_locked(nvmtl_n3d_resource_handle_t wire, nullarc_native_res_handle *out)
{
    if (out) *out = 0u;
    if (!out || !nvmtl_n3d_resource_handle_is_valid(wire)) return NULLARC_NATIVE_INTEG_ERR_ARG;
    uint32_t gen = (uint32_t)(wire >> 32);
    uint32_t low = (uint32_t)(wire & 0xFFFFFFFFu);
    if (gen == 0u || low == 0u) return NULLARC_NATIVE_INTEG_ERR_ARG;
    uint32_t idx = low - 1u;
    *out = ((uint64_t)gen << 32) | (uint64_t)idx;
    return NULLARC_NATIVE_INTEG_OK;
}

/* Every 3E entry point is serialized by state_lock and guarded against
 * re-entry from a 3E callback on the same thread. */
static int three_e_enter(nullarc_native_integration *integ)
{
    if (tls_3e_depth > 0) {
        integ->stats.three_e_reentry_rejections++;
        return 0;
    }
    tls_3e_depth = 1;
    tls_3e_owner = integ;
    integ->stats.three_e_calls++;
    if (integ->stats.three_e_max_depth < 1u) integ->stats.three_e_max_depth = 1u;
    return 1;
}

static void three_e_leave(nullarc_native_integration *integ)
{
    if (tls_3e_depth == 1 && tls_3e_owner == integ) {
        tls_3e_depth = 0;
        tls_3e_owner = NULL;
    }
}

static nvmtl_n3d_status_t map_res_status_to_n3d(nullarc_native_res_status st)
{
    switch (st) {
    case NULLARC_NATIVE_RES_OK: return NVMTL_N3D_OK;
    case NULLARC_NATIVE_RES_ERR_NOMEM: return NVMTL_N3D_ERR_NOMEM;
    case NULLARC_NATIVE_RES_ERR_BUSY: return NVMTL_N3D_ERR_BUSY;
    case NULLARC_NATIVE_RES_ERR_STALE: return NVMTL_N3D_ERR_STALE;
    case NULLARC_NATIVE_RES_ERR_DEVICE_LOST: return NVMTL_N3D_ERR_DEVICE_LOST;
    case NULLARC_NATIVE_RES_ERR_TRANSPORT: return NVMTL_N3D_ERR_TRANSPORT;
    case NULLARC_NATIVE_RES_ERR_UNSUPPORTED: return NVMTL_N3D_ERR_UNSUPPORTED;
    case NULLARC_NATIVE_RES_ERR_OVERFLOW: return NVMTL_N3D_ERR_OVERFLOW;
    case NULLARC_NATIVE_RES_ERR_INVALID: return NVMTL_N3D_ERR_INVALID;
    default: return NVMTL_N3D_ERR_TRANSPORT;
    }
}

static nvmtl_n3d_status_t map_sync_error_to_n3d(nullarc_native_sync_status st)
{
    switch (st) {
    case NULLARC_NATIVE_SYNC_ERR_ARG: return NVMTL_N3D_ERR_INVALID;
    case NULLARC_NATIVE_SYNC_ERR_CAPACITY: return NVMTL_N3D_ERR_BUSY;
    case NULLARC_NATIVE_SYNC_ERR_RESOURCE: return NVMTL_N3D_ERR_UNSUPPORTED;
    case NULLARC_NATIVE_SYNC_ERR_PLAN: return NVMTL_N3D_ERR_UNSUPPORTED;
    case NULLARC_NATIVE_SYNC_ERR_MEMORY: return NVMTL_N3D_ERR_NOMEM;
    case NULLARC_NATIVE_SYNC_ERR_SEQ: return NVMTL_N3D_ERR_STATE;
    default: return NVMTL_N3D_ERR_TRANSPORT;
    }
}

static nvmtl_n3d_status_t map_sync_terminal_to_d3(nullarc_native_submission_state state,
                                                  nullarc_native_reason reason)
{
    if (state == NULLARC_NATIVE_SUBMISSION_SUCCESS) return NVMTL_N3D_OK;
    if (state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED) return NVMTL_N3D_ERR_TRANSPORT;
    if (state == NULLARC_NATIVE_SUBMISSION_TERMINATED &&
        reason == NULLARC_NATIVE_REASON_DEVICE_LOST)
        return NVMTL_N3D_ERR_DEVICE_LOST;
    return NVMTL_N3D_ERR_TRANSPORT;
}

static integ_queue_t *find_queue_locked(nullarc_native_integration *integ,
                                        nvmtl_n3d_queue_handle_t handle)
{
    if (!integ || !integ->queues) return NULL;
    for (uint32_t i = 0u; i < integ->queue_cap; i++) {
        if (integ->queues[i].active && integ->queues[i].queue == handle)
            return &integ->queues[i];
    }
    return NULL;
}

static tracked_sub_t *find_ring_entry(integ_queue_t *q, uint64_t seq)
{
    if (!q || !q->ring || q->cap == 0u || seq == 0u) return NULL;
    size_t idx = (size_t)(seq % (uint64_t)q->cap);
    tracked_sub_t *ts = &q->ring[idx];
    if (!ts->active || ts->seq != seq || ts->queue_id != (uint64_t)q->queue) return NULL;
    return ts;
}

static plan_slot_t *plan_lookup_locked(nullarc_native_integration *integ,
                                       nvmtl_n3d_plan_handle_t handle)
{
    if (!integ || !integ->plans || !nvmtl_n3d_plan_handle_is_valid(handle)) return NULL;
    uint32_t gen = (uint32_t)(handle >> 32);
    uint32_t low = (uint32_t)(handle & 0xFFFFFFFFu);
    if (gen == 0u || low == 0u) return NULL;
    uint32_t idx = low - 1u;
    if (idx >= integ->plan_cap) return NULL;
    plan_slot_t *s = &integ->plans[idx];
    if (!s->active || s->generation != gen) return NULL;
    return s;
}

/* ---- 3E reclaim callback ------------------------------------------------- */

static void integ_reclaim_cb(void *ctx, const nullarc_native_res_reclaim_event *event)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return;
    integ->stats.three_e_reclaim_notifications++;
    if (integ->config.on_resource_reclaimed)
        integ->config.on_resource_reclaimed(integ->config.observer_ctx, event);
}

/* ---- Plan lifecycle helpers --------------------------------------------- */

static void plan_finalize_locked(nullarc_native_integration *integ, plan_slot_t *slot)
{
    if (!slot || !slot->active) return;
    if (slot->leases && slot->resources) {
        for (uint32_t i = 0u; i < slot->resource_count; i++) {
            if (slot->leases[i] == 0u) continue;
            if (three_e_enter(integ)) {
                (void)nullarc_native_res_lease_release(integ->res, slot->leases[i]);
                three_e_leave(integ);
            } else {
                integ->stats.fatal_errors++;
            }
            slot->leases[i] = 0u;
        }
    }
    free(slot->leases);
    free(slot->resources);
    slot->leases = NULL;
    slot->resources = NULL;
    if (slot->plan) {
        nvmtl_native_plan_destroy(slot->plan);
        slot->plan = NULL;
        integ->stats.plan_objects_destroyed++;
    }
    slot->active = 0u;
    slot->owner_released = 0u;
    slot->ref_count = 0u;
    slot->resource_count = 0u;
    slot->pass_count = 0u;
    slot->op_count = 0u;
    slot->compute_passes = 0u;
    slot->render_passes = 0u;
    slot->digest = 0u;
    uint32_t next_gen = slot->generation + 1u;
    if (next_gen == 0u) next_gen = 1u;
    slot->generation = next_gen;
    if (integ->stats.active_plans > 0u) integ->stats.active_plans--;
}

static int plan_validate_locked(nullarc_native_integration *integ, plan_slot_t *slot,
                                int allow_closing, int have_queue_kind,
                                nvmtl_native_queue_kind queue_kind,
                                char *err, size_t err_len)
{
    if (!slot || !slot->active || !slot->plan) {
        if (err && err_len) (void)snprintf(err, err_len, "plan handle is stale");
        return NULLARC_NATIVE_INTEG_ERR_STALE;
    }
    if (!allow_closing && slot->owner_released) {
        if (err && err_len) (void)snprintf(err, err_len, "plan owner was released");
        return NULLARC_NATIVE_INTEG_ERR_STALE;
    }
    if (slot->ref_count == 0u && slot->owner_released) {
        if (err && err_len) (void)snprintf(err, err_len, "plan is closing");
        return NULLARC_NATIVE_INTEG_ERR_STALE;
    }
    if (have_queue_kind && queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE && slot->render_passes > 0u) {
        if (err && err_len)
            (void)snprintf(err, err_len, "render plan cannot submit on a compute queue");
        return NVMTL_N3D_ERR_UNSUPPORTED;
    }
    int rc = nvmtl_native_plan_validate(slot->plan, err, err_len);
    if (rc != NVMTL_NATIVE_PLAN_OK) return NULLARC_NATIVE_INTEG_ERR_STATE;
    uint64_t digest = nvmtl_native_plan_digest(slot->plan);
    if (digest != slot->digest) {
        if (err && err_len) (void)snprintf(err, err_len, "immutable plan digest changed");
        return NULLARC_NATIVE_INTEG_ERR_STATE;
    }
    if (slot->resource_count > 0u) {
        if (!three_e_enter(integ)) return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
        int bad = 0;
        for (uint32_t i = 0u; i < slot->resource_count; i++) {
            nullarc_native_res_handle rh = 0u;
            if (wire_to_res_locked(slot->resources[i], &rh) != NULLARC_NATIVE_INTEG_OK) {
                bad = 1;
                break;
            }
            if (nullarc_native_res_validate(integ->res, rh) != NULLARC_NATIVE_RES_OK) {
                bad = 1;
                break;
            }
        }
        three_e_leave(integ);
        if (bad) {
            if (err && err_len) (void)snprintf(err, err_len, "plan resource is stale");
            return NVMTL_N3D_ERR_STALE;
        }
    }
    return NULLARC_NATIVE_INTEG_OK;
}

/* ---- 3F resource_ops query adapter --------------------------------------- */

static int integ_3f_resource_query(void *ctx, nvmtl_native_resource_handle_t handle,
                                   nvmtl_native_resource_info_t *out_info)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ || !out_info) return -1;
    memset(out_info, 0, sizeof(*out_info));
    integ_lock(integ);
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return -1;
    }
    nullarc_native_res_handle rh = 0u;
    int rc = -1;
    if (wire_to_res_locked(handle, &rh) == NULLARC_NATIVE_INTEG_OK) {
        nullarc_native_res_info info;
        memset(&info, 0, sizeof(info));
        if (nullarc_native_res_query(integ->res, rh, &info) == NULLARC_NATIVE_RES_OK) {
            int usable = (info.state == NULLARC_NATIVE_RES_STATE_LIVE) ||
                         (info.state == NULLARC_NATIVE_RES_STATE_CLOSING &&
                          info.lease_count > 0u);
            uint32_t kind = 0u;
            if (info.kind == NULLARC_NATIVE_RES_KIND_BUFFER) kind = NVMTL_NATIVE_RESOURCE_KIND_BUFFER;
            else if (info.kind == NULLARC_NATIVE_RES_KIND_TEXTURE)
                kind = NVMTL_NATIVE_RESOURCE_KIND_RENDER_TARGET;
            if (usable && kind != 0u && info.size_bytes > 0u) {
                out_info->abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
                out_info->live = 1u;
                out_info->kind = kind;
                out_info->reserved = 0u;
                out_info->handle = handle;
                out_info->length = info.size_bytes;
                rc = 0;
            }
        }
    }
    three_e_leave(integ);
    integ_unlock(integ);
    return rc;
}

/* ---- 3G sync callbacks --------------------------------------------------- */

static int integ_sync_validate_resource(void *ctx, nullarc_native_resource_handle handle)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return -1;
    integ_lock(integ);
    integ->stats.sync_validate_resource_calls++;
    int rc = -1;
    if (three_e_enter(integ)) {
        nullarc_native_res_handle rh = 0u;
        if (wire_to_res_locked(handle, &rh) == NULLARC_NATIVE_INTEG_OK &&
            nullarc_native_res_validate(integ->res, rh) == NULLARC_NATIVE_RES_OK)
            rc = 0;
        three_e_leave(integ);
    }
    integ_unlock(integ);
    return rc;
}

static void integ_sync_resource_retire(void *ctx, nullarc_native_resource_handle handle,
                                       const nullarc_native_retirement *info)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ || !info) return;
    integ_lock(integ);
    integ->stats.sync_resource_retire_calls++;
    int ok = 0;
    if (three_e_enter(integ)) {
        nullarc_native_res_handle rh = 0u;
        if (wire_to_res_locked(handle, &rh) == NULLARC_NATIVE_INTEG_OK) {
            nullarc_native_res_status st = nullarc_native_res_retire_submission_resource(
                integ->res, rh, info->queue_id, info->seq, (uint32_t)info->state,
                (uint32_t)info->reason);
            if (st == NULLARC_NATIVE_RES_OK) ok = 1;
        }
        three_e_leave(integ);
    }
    if (!ok) integ->stats.sync_resource_retire_errors++;
    integ_unlock(integ);
}

static int integ_sync_validate_plan(void *ctx, nullarc_native_plan_handle handle)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return -1;
    integ_lock(integ);
    integ->stats.sync_validate_plan_calls++;
    plan_slot_t *slot = plan_lookup_locked(integ, handle);
    int rc = -1;
    if (slot) {
        char err[128];
        if (plan_validate_locked(integ, slot, 1, 0, NVMTL_NATIVE_QUEUE_GFX, err, sizeof(err)) ==
            NULLARC_NATIVE_INTEG_OK)
            rc = 0;
    }
    integ_unlock(integ);
    return rc;
}

static void integ_sync_plan_retire(void *ctx, nullarc_native_plan_handle handle,
                                   const nullarc_native_retirement *info)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    (void)info;
    if (!integ) return;
    integ_lock(integ);
    integ->stats.sync_plan_retire_calls++;
    plan_slot_t *slot = plan_lookup_locked(integ, handle);
    if (!slot || !slot->plan || nvmtl_native_plan_digest(slot->plan) != slot->digest)
        integ->stats.sync_plan_retire_errors++;
    integ_unlock(integ);
}

static void integ_sync_queue_progress(void *ctx, const nullarc_native_queue_progress *progress)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ || !progress) return;
    integ_lock(integ);
    integ->stats.sync_queue_progress_calls++;
    int ok = 0;
    if (three_e_enter(integ)) {
        nullarc_native_res_status st = nullarc_native_res_notify_completion(
            integ->res, progress->queue_id, progress->resolved_through_seq);
        if (st == NULLARC_NATIVE_RES_OK) ok = 1;
        three_e_leave(integ);
    }
    if (!ok) integ->stats.sync_queue_progress_errors++;
    void (*obs)(void *, const nullarc_native_queue_progress *) = integ->config.on_queue_progress;
    void *obs_ctx = integ->config.observer_ctx;
    integ_unlock(integ);
    if (obs) obs(obs_ctx, progress);
}

static tracked_sub_t *tracked_lookup_locked(nullarc_native_integration *integ,
                                           uint64_t queue_id, uint64_t seq,
                                           integ_queue_t **out_q)
{
    integ_queue_t *q = find_queue_locked(integ, (nvmtl_n3d_queue_handle_t)queue_id);
    if (out_q) *out_q = q;
    if (!q) return NULL;
    return find_ring_entry(q, seq);
}

static void integ_sync_on_complete(void *user, const nullarc_native_completion_event *event)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)user;
    if (!integ || !event) return;
    integ_lock(integ);
    integ->stats.sync_on_complete_calls++;
    int is_terminal = (event->state == NULLARC_NATIVE_SUBMISSION_SUCCESS) ||
                      (event->state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED) ||
                      (event->state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    if (event->state == NULLARC_NATIVE_SUBMISSION_SUCCESS)
        integ->stats.sync_terminal_success++;
    else if (event->state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED)
        integ->stats.sync_terminal_unsubmitted++;
    else if (event->state == NULLARC_NATIVE_SUBMISSION_TERMINATED) {
        integ->stats.sync_terminal_terminated++;
        if (event->reason == NULLARC_NATIVE_REASON_DEVICE_LOST)
            integ->stats.sync_terminal_device_lost++;
    }
    if (is_terminal && event->timed_out_before_resolution)
        integ->stats.sync_timed_out_resolved++;

    integ_queue_t *q = NULL;
    tracked_sub_t *ts = tracked_lookup_locked(integ, event->queue_id, event->seq, &q);
    if (ts) {
        ts->sync_state = event->state;
        ts->sync_reason = event->reason;
        ts->timed_out_before_resolution = event->timed_out_before_resolution ? 1u : 0u;
        if (q && event->seq >= q->next_deliver_seq && q->next_deliver_seq != 0u) {
            if (event->seq > q->next_deliver_seq) {
                tracked_sub_t *prev = find_ring_entry(q, q->next_deliver_seq);
                if (!prev || prev->sync_state < NULLARC_NATIVE_SUBMISSION_SUCCESS)
                    integ->stats.sync_out_of_order_held++;
            }
        }
    }
    void (*obs)(void *, const nullarc_native_completion_event *) =
        integ->config.on_sync_completion;
    void *obs_ctx = integ->config.observer_ctx;
    integ_unlock(integ);
    if (obs) obs(obs_ctx, event);
}

static void integ_sync_on_fence(void *user, const nullarc_native_fence_info *info)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)user;
    (void)info;
    if (!integ) return;
    integ_lock(integ);
    integ->stats.sync_on_fence_calls++;
    integ_unlock(integ);
}

/* ---- 3D callbacks -------------------------------------------------------- */

static int integ_d3_resource_validate(void *ctx, nvmtl_n3d_resource_handle_t wire)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return NVMTL_N3D_ERR_INVALID;
    integ_lock(integ);
    integ->stats.resource_ops_validate_calls++;
    int rc = NVMTL_N3D_ERR_STALE;
    if (three_e_enter(integ)) {
        nullarc_native_res_handle rh = 0u;
        if (wire_to_res_locked(wire, &rh) == NULLARC_NATIVE_INTEG_OK) {
            nullarc_native_res_status st = nullarc_native_res_validate(integ->res, rh);
            rc = (st == NULLARC_NATIVE_RES_OK) ? 0 : (int)map_res_status_to_n3d(st);
        } else {
            rc = NVMTL_N3D_ERR_INVALID;
        }
        three_e_leave(integ);
    } else {
        rc = NVMTL_N3D_ERR_TRANSPORT;
    }
    integ_unlock(integ);
    return rc;
}

static int integ_d3_resource_retain(void *ctx, nvmtl_n3d_resource_handle_t wire)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return NVMTL_N3D_ERR_INVALID;
    integ_lock(integ);
    integ->stats.resource_ops_retain_calls++;
    int rc = NVMTL_N3D_ERR_STALE;
    if (three_e_enter(integ)) {
        nullarc_native_res_handle rh = 0u;
        if (wire_to_res_locked(wire, &rh) == NULLARC_NATIVE_INTEG_OK) {
            nullarc_native_res_status st = nullarc_native_res_retain(integ->res, rh);
            rc = (st == NULLARC_NATIVE_RES_OK) ? 0 : (int)map_res_status_to_n3d(st);
        } else {
            rc = NVMTL_N3D_ERR_INVALID;
        }
        three_e_leave(integ);
    } else {
        rc = NVMTL_N3D_ERR_TRANSPORT;
    }
    integ_unlock(integ);
    return rc;
}

static void integ_d3_resource_release(void *ctx, nvmtl_n3d_resource_handle_t wire)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return;
    integ_lock(integ);
    integ->stats.resource_ops_release_calls++;
    if (three_e_enter(integ)) {
        nullarc_native_res_handle rh = 0u;
        if (wire_to_res_locked(wire, &rh) == NULLARC_NATIVE_INTEG_OK) {
            (void)nullarc_native_res_release(integ->res, rh);
        }
        three_e_leave(integ);
    } else {
        integ->stats.fatal_errors++;
    }
    integ_unlock(integ);
}

static int integ_d3_plan_validate(void *ctx, nvmtl_n3d_plan_handle_t plan,
                                  nvmtl_native_queue_kind queue_kind,
                                  char *err, size_t err_len)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return NVMTL_N3D_ERR_INVALID;
    integ_lock(integ);
    integ->stats.plan_ops_validate_calls++;
    plan_slot_t *slot = plan_lookup_locked(integ, plan);
    int rc = plan_validate_locked(integ, slot, 0, 1, queue_kind, err, err_len);
    integ_unlock(integ);
    return rc;
}

static int integ_d3_plan_retain(void *ctx, nvmtl_n3d_plan_handle_t plan)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return NVMTL_N3D_ERR_INVALID;
    integ_lock(integ);
    integ->stats.plan_ops_retain_calls++;
    plan_slot_t *slot = plan_lookup_locked(integ, plan);
    int rc = NVMTL_N3D_ERR_STALE;
    if (slot && !slot->owner_released && slot->active) {
        slot->ref_count++;
        rc = 0;
    }
    integ_unlock(integ);
    return rc;
}

static void integ_d3_plan_release(void *ctx, nvmtl_n3d_plan_handle_t plan)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return;
    integ_lock(integ);
    integ->stats.plan_ops_release_calls++;
    plan_slot_t *slot = plan_lookup_locked(integ, plan);
    if (slot && slot->active && slot->ref_count > 0u) {
        slot->ref_count--;
        if (slot->ref_count == 0u && slot->owner_released)
            plan_finalize_locked(integ, slot);
    }
    integ_unlock(integ);
}

static void integ_d3_notify(void *ctx, nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                            const nvmtl_n3d_submission_id_t *id,
                            nvmtl_native_queue_kind queue_kind,
                            nvmtl_n3d_status_t status)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ) return;
    integ_lock(integ);
    integ->stats.d3_terminal_notifications++;
    if (integ->lost_3g) integ->stats.d3_terminal_events_after_lost++;
    void (*obs)(void *, nvmtl_n3d_cmdbuf_handle_t, const nvmtl_n3d_submission_id_t *,
                nvmtl_native_queue_kind, nvmtl_n3d_status_t) = integ->config.on_3d_terminal;
    void *obs_ctx = integ->config.observer_ctx;
    nvmtl_n3d_submission_id_t id_copy = { 0u, 0u };
    if (id) id_copy = *id;
    integ_unlock(integ);
    if (obs) obs(obs_ctx, cmdbuf, &id_copy, queue_kind, status);
}

/* ---- 3D submit provider -------------------------------------------------- */

static int integ_d3_submit(void *ctx, const nvmtl_n3d_submit_request_t *req)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ || !req) return NVMTL_N3D_ERR_INVALID;
    integ_lock(integ);
    integ->stats.submit_provider_calls++;
    if (req->abi_version != NVMTL_N3D_SUBMIT_REQUEST_ABI_VERSION ||
        req->struct_size != (uint32_t)sizeof(nvmtl_n3d_submit_request_t) ||
        req->queue_id == 0u || req->seq == 0u || req->entries == NULL ||
        req->entry_count == 0u || req->reserved[0] != 0u || req->reserved[1] != 0u ||
        req->reserved[2] != 0u || req->reserved[3] != 0u) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_INVALID;
    }
    if (req->entry_count != 1u) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_UNSUPPORTED;
    }
    if (integ->fatal_seq_desync) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_TRANSPORT;
    }
    integ_queue_t *q = find_queue_locked(integ, (nvmtl_n3d_queue_handle_t)req->queue_id);
    if (!q || !q->ring || q->cap == 0u) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_STALE;
    }
    const nvmtl_n3d_submit_entry_t *entry = &req->entries[0];
    plan_slot_t *ps = plan_lookup_locked(integ, entry->plan);
    if (!ps) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_STALE;
    }
    char perr[128];
    int vrc = plan_validate_locked(integ, ps, 1, 1, req->queue_kind, perr, sizeof(perr));
    if (vrc != NULLARC_NATIVE_INTEG_OK) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return (vrc == NULLARC_NATIVE_INTEG_ERR_REENTRANT) ? NVMTL_N3D_ERR_TRANSPORT
                                                           : (int)NVMTL_N3D_ERR_UNSUPPORTED;
    }

    /* Validate and canonicalize the request resource set against the immutable
     * plan resource list: duplicates are collapsed, every plan resource must be
     * present and no unknown handle may be attached. */
    if (entry->resource_count > NVMTL_N3D_MAX_RESOURCES ||
        (entry->resource_count > 0u && entry->resources == NULL) ||
        ps->resource_count > INTEG_MAX_SYNC_RESOURCES) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_INVALID;
    }
    nvmtl_n3d_resource_handle_t req_handles[NVMTL_N3D_MAX_RESOURCES];
    uint32_t req_unique = 0u;
    for (uint32_t i = 0u; i < entry->resource_count; i++) {
        nvmtl_n3d_resource_handle_t h = entry->resources[i];
        nullarc_native_res_handle rh = 0u;
        if (wire_to_res_locked(h, &rh) != NULLARC_NATIVE_INTEG_OK) {
            integ->stats.submit_provider_rejections++;
            integ_unlock(integ);
            return NVMTL_N3D_ERR_INVALID;
        }
        int dup = 0;
        for (uint32_t j = 0u; j < req_unique; j++) {
            if (req_handles[j] == h) {
                dup = 1;
                break;
            }
        }
        if (!dup) req_handles[req_unique++] = h;
    }
    if (req_unique != ps->resource_count) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_INVALID;
    }
    nvmtl_n3d_resource_handle_t ordered[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    nullarc_native_res_handle ordered_res[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    for (uint32_t i = 0u; i < ps->resource_count; i++) {
        int found = 0;
        for (uint32_t j = 0u; j < req_unique; j++) {
            if (req_handles[j] == ps->resources[i]) {
                found = 1;
                break;
            }
        }
        if (!found) {
            integ->stats.submit_provider_rejections++;
            integ_unlock(integ);
            return NVMTL_N3D_ERR_INVALID;
        }
        ordered[i] = ps->resources[i];
        if (wire_to_res_locked(ordered[i], &ordered_res[i]) != NULLARC_NATIVE_INTEG_OK) {
            integ->stats.submit_provider_rejections++;
            integ_unlock(integ);
            return NVMTL_N3D_ERR_INVALID;
        }
    }
    uint32_t res_n = ps->resource_count;
    uint64_t plan_digest = ps->digest;
    nvmtl_n3d_plan_handle_t plan_handle = entry->plan;
    nvmtl_native_queue_kind queue_kind = req->queue_kind;

    nullarc_native_res_binding bindings[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    for (uint32_t i = 0u; i < res_n; i++) {
        bindings[i].handle = ordered_res[i];
        bindings[i].offset = 0u;
        bindings[i].size = 0u; /* whole resource */
    }
    if (!three_e_enter(integ)) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_TRANSPORT;
    }
    nullarc_native_res_status arc = nullarc_native_res_submission_acquire(
        integ->res, req->queue_id, req->seq, bindings, res_n);
    three_e_leave(integ);
    if (arc != NULLARC_NATIVE_RES_OK) {
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return map_res_status_to_n3d(arc);
    }

    size_t ridx = (size_t)(req->seq % (uint64_t)q->cap);
    tracked_sub_t *ts = &q->ring[ridx];
    if (ts->active) {
        integ->stats.fatal_errors++;
        integ->fatal_seq_desync = 1u;
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_STATE;
    }
    memset(ts, 0, sizeof(*ts));
    ts->active = 1u;
    ts->queue_id = req->queue_id;
    ts->seq = req->seq;
    ts->cmdbuf = req->cmdbuf;
    ts->plan = plan_handle;
    ts->plan_digest = plan_digest;
    ts->from_3f = (tls_3f_completion != NULL) ? 1u : 0u;
    ts->sync_state = NULLARC_NATIVE_SUBMISSION_PENDING;
    ts->sync_reason = NULLARC_NATIVE_REASON_NONE;
    ts->d3_status = NVMTL_N3D_OK;
    q->last_issued_seq = req->seq;
    /* No integration lock is held across 3G/transport calls or callbacks. */
    integ_unlock(integ);

    nullarc_native_submit_desc desc;
    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = req->queue_id;
    desc.plan_handle = plan_handle;
    desc.resources = ordered;
    desc.resource_count = res_n;
    desc.flags = 0u;
    desc.on_complete = integ_sync_on_complete;
    desc.complete_user = integ;
    desc.on_fence = integ_sync_on_fence;
    desc.fence_user = integ;

    nullarc_native_submission_id gid = { 0u, 0u };
    nullarc_native_sync_status brc = nullarc_native_sync_submit_begin(integ->sync, &desc, &gid);
    if (brc != NULLARC_NATIVE_SYNC_OK) {
        integ_lock(integ);
        integ_queue_t *q2 = find_queue_locked(integ, (nvmtl_n3d_queue_handle_t)req->queue_id);
        tracked_sub_t *ts2 = q2 ? find_ring_entry(q2, req->seq) : NULL;
        if (ts2 && ts2->sync_state == NULLARC_NATIVE_SUBMISSION_PENDING) ts2->active = 0u;
        /* Roll back the 3E in-flight bindings without advancing the queue
         * completion watermark. 3D rolls its sequence back too. */
        if (three_e_enter(integ)) {
            for (uint32_t i = 0u; i < res_n; i++) {
                (void)nullarc_native_res_retire_submission_resource(
                    integ->res, ordered_res[i], req->queue_id, req->seq,
                    (uint32_t)NULLARC_NATIVE_RES_TERMINAL_UNSUBMITTED,
                    (uint32_t)NULLARC_NATIVE_RES_REASON_SUBMIT_REFUSED);
            }
            three_e_leave(integ);
        } else {
            integ->stats.fatal_errors++;
        }
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return map_sync_error_to_n3d(brc);
    }
    if (gid.queue_id != req->queue_id || gid.seq != req->seq) {
        /* Sequence ownership drifted between 3D and 3G: fail closed. */
        (void)nullarc_native_sync_submit_refuse(integ->sync, gid);
        integ_lock(integ);
        integ->fatal_seq_desync = 1u;
        integ->stats.fatal_errors++;
        integ_queue_t *q2 = find_queue_locked(integ, (nvmtl_n3d_queue_handle_t)req->queue_id);
        tracked_sub_t *ts2 = q2 ? find_ring_entry(q2, req->seq) : NULL;
        if (ts2) ts2->active = 0u;
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return NVMTL_N3D_ERR_TRANSPORT;
    }

    uint64_t backend_seqno = req->seq;
    int refused = 0;
    if (integ->config.transport_submit) {
        nullarc_native_integration_submit_info_t sinfo;
        memset(&sinfo, 0, sizeof(sinfo));
        sinfo.abi_version = NULLARC_NATIVE_INTEG_ABI_VERSION;
        sinfo.struct_size = (uint32_t)sizeof(sinfo);
        sinfo.queue_id = req->queue_id;
        sinfo.seq = req->seq;
        sinfo.queue_kind = queue_kind;
        sinfo.cmdbuf = req->cmdbuf;
        sinfo.plan = plan_handle;
        sinfo.plan_digest = plan_digest;
        sinfo.resources = ordered;
        sinfo.resource_count = res_n;
        integ_lock(integ);
        integ->stats.transport_submits++;
        void *tctx = integ->config.transport_ctx;
        int (*thook)(void *, nullarc_native_integration_submit_info_t *) =
            integ->config.transport_submit;
        integ_unlock(integ);
        int trc = thook(tctx, &sinfo);
        integ_lock(integ);
        if (trc != 0) {
            integ->stats.transport_refusals++;
            refused = 1;
        } else {
            integ->stats.transport_accepts++;
            if (sinfo.backend_seqno != 0u) backend_seqno = sinfo.backend_seqno;
        }
        integ_unlock(integ);
    }

    if (refused) {
        /* Backend refused the concrete submission: 3G PENDING -> UNSUBMITTED
         * retires resources/plan exactly once. 3D still accepts the queue
         * sequence; the terminal failure is delivered through the wrapper
         * flush (and consumes the same sequence in both layers). */
        nullarc_native_sync_status rrc = nullarc_native_sync_submit_refuse(integ->sync, gid);
        if (rrc != NULLARC_NATIVE_SYNC_OK) {
            integ_lock(integ);
            integ_queue_t *q2 = find_queue_locked(integ, (nvmtl_n3d_queue_handle_t)req->queue_id);
            tracked_sub_t *ts2 = q2 ? find_ring_entry(q2, req->seq) : NULL;
            if (ts2) ts2->active = 0u;
            integ->stats.fatal_errors++;
            integ->fatal_seq_desync = 1u;
            integ->stats.submit_provider_rejections++;
            integ_unlock(integ);
            return map_sync_error_to_n3d(rrc);
        }
        return 0;
    }

    nullarc_native_sync_status crc = nullarc_native_sync_submit_commit(
        integ->sync, gid, backend_seqno);
    if (crc != NULLARC_NATIVE_SYNC_OK) {
        (void)nullarc_native_sync_submit_refuse(integ->sync, gid);
        integ_lock(integ);
        integ_queue_t *q2 = find_queue_locked(integ, (nvmtl_n3d_queue_handle_t)req->queue_id);
        tracked_sub_t *ts2 = q2 ? find_ring_entry(q2, req->seq) : NULL;
        if (ts2) ts2->active = 0u;
        integ->stats.fatal_errors++;
        integ->fatal_seq_desync = 1u;
        integ->stats.submit_provider_rejections++;
        integ_unlock(integ);
        return map_sync_error_to_n3d(crc);
    }
    integ_lock(integ);
    {
        integ_queue_t *q2 = find_queue_locked(integ, (nvmtl_n3d_queue_handle_t)req->queue_id);
        tracked_sub_t *ts2 = q2 ? find_ring_entry(q2, req->seq) : NULL;
        if (ts2) {
            ts2->backend_seqno = backend_seqno;
            ts2->sync_state = NULLARC_NATIVE_SUBMISSION_IN_FLIGHT;
            ts2->sync_reason = NULLARC_NATIVE_REASON_NONE;
        }
    }
    integ_unlock(integ);
    return 0;
}

/* ---- Completion delivery (3G -> 3D FIFO bridge) -------------------------- */

static void emit_3f_completion(nullarc_native_integration *integ, uint64_t queue_id,
                               uint64_t seq, uint64_t digest, int32_t status)
{
    nvmtl_native_completion_t c;
    memset(&c, 0, sizeof(c));
    c.queue_id = queue_id;
    c.sequence = seq;
    c.plan_digest = digest;
    c.status = status;
    c.reserved = 0u;
    integ_lock(integ);
    integ->stats.three_f_completions++;
    void (*obs)(void *, const nvmtl_native_completion_t *) = integ->config.on_3f_completion;
    void *obs_ctx = integ->config.observer_ctx;
    integ_unlock(integ);
    if (obs) obs(obs_ctx, &c);
}

static int integ_flush_locked_event(nullarc_native_integration *integ)
{
    int result = 0;
    /* Lost-device drain first: 3D latches loss and fails every pending command
     * buffer in FIFO order once; 3G already retired resources/plans. */
    for (;;) {
        int do_lost = 0;
        integ_lock(integ);
        if (integ->lost_3g && !integ->lost_delivered_3d) {
            do_lost = 1;
        } else {
            integ_unlock(integ);
        }
        if (do_lost) {
            nvmtl_n3d_status_t lst =
                nvmtl_n3d_device_latch_lost(integ->n3d_dev, NVMTL_N3D_ERR_DEVICE_LOST);
            integ_lock(integ);
            if (lst == NVMTL_N3D_OK) {
                integ->stats.d3_device_latch_lost++;
                integ->lost_delivered_3d = 1u;
            } else {
                integ->stats.fatal_errors++;
                result = NULLARC_NATIVE_INTEG_ERR_FATAL;
            }
            nvmtl_n3d_status_t d3s = (lst == NVMTL_N3D_OK) ? NVMTL_N3D_ERR_DEVICE_LOST
                                                           : NVMTL_N3D_ERR_TRANSPORT;
            uint32_t max_acts = 0u;
            for (uint32_t qi = 0u; qi < integ->queue_cap; qi++) {
                integ_queue_t *q = &integ->queues[qi];
                if (!q->active || !q->ring) continue;
                for (uint32_t ri = 0u; ri < q->cap; ri++) {
                    if (q->ring[ri].active) max_acts++;
                }
            }
            delivery_action_t *acts = NULL;
            if (max_acts > 0u) {
                acts = (delivery_action_t *)calloc(max_acts, sizeof(*acts));
                if (!acts) {
                    integ->stats.fatal_errors++;
                    result = NULLARC_NATIVE_INTEG_ERR_NOMEM;
                }
            }
            uint32_t act_n = 0u;
            for (uint32_t qi = 0u; qi < integ->queue_cap; qi++) {
                integ_queue_t *q = &integ->queues[qi];
                if (!q->active || !q->ring) continue;
                for (uint32_t ri = 0u; ri < q->cap; ri++) {
                    tracked_sub_t *ts = &q->ring[ri];
                    if (!ts->active) continue;
                    if (acts && act_n < max_acts && ts->from_3f) {
                        acts[act_n].queue = q->queue;
                        acts[act_n].seq = ts->seq;
                        acts[act_n].from_3f = 1u;
                        acts[act_n].plan_digest = ts->plan_digest;
                        acts[act_n].sync_state = ts->sync_state;
                        acts[act_n].status = d3s;
                        act_n++;
                    }
                    ts->active = 0u;
                }
                q->next_deliver_seq = q->last_issued_seq + 1u;
            }
            integ_unlock(integ);
            for (uint32_t i = 0u; i < act_n; i++) {
                emit_3f_completion(integ, (uint64_t)acts[i].queue, acts[i].seq,
                                   acts[i].plan_digest, (int32_t)d3s);
            }
            free(acts);
            break;
        }

        /* Normal contiguous FIFO delivery to 3D. */
        delivery_action_t act;
        memset(&act, 0, sizeof(act));
        int have_act = 0;
        integ_lock(integ);
        for (uint32_t qi = 0u; qi < integ->queue_cap && !have_act; qi++) {
            integ_queue_t *q = &integ->queues[qi];
            if (!q->active || !q->ring) continue;
            uint64_t s = q->next_deliver_seq;
            if (s == 0u || s > q->last_issued_seq) continue;
            tracked_sub_t *ts = find_ring_entry(q, s);
            if (!ts) continue;
            if (ts->delivered || ts->claimed) continue;
            if (ts->sync_state != NULLARC_NATIVE_SUBMISSION_SUCCESS &&
                ts->sync_state != NULLARC_NATIVE_SUBMISSION_UNSUBMITTED &&
                ts->sync_state != NULLARC_NATIVE_SUBMISSION_TERMINATED)
                continue;
            ts->claimed = 1u;
            act.queue = q->queue;
            act.seq = s;
            act.status = map_sync_terminal_to_d3(ts->sync_state, ts->sync_reason);
            act.from_3f = ts->from_3f;
            act.sync_state = ts->sync_state;
            act.plan_digest = ts->plan_digest;
            have_act = 1;
        }
        if (!have_act) {
            integ_unlock(integ);
            break;
        }
        integ_unlock(integ);

        int qrc = (int)nvmtl_n3d_queue_complete(act.queue, act.seq, act.status);

        integ_lock(integ);
        if (qrc == (int)NVMTL_N3D_OK) integ->stats.d3_queue_complete_ok++;
        else {
            integ->stats.d3_queue_complete_rejected++;
            integ->stats.fatal_errors++;
            result = NULLARC_NATIVE_INTEG_ERR_FATAL;
        }
        integ_queue_t *q = find_queue_locked(integ, act.queue);
        if (q && q->ring) {
            tracked_sub_t *ts = find_ring_entry(q, act.seq);
            if (ts) {
                ts->claimed = 0u;
                ts->delivered = (qrc == (int)NVMTL_N3D_OK) ? 1u : 0u;
                ts->d3_status = act.status;
                ts->active = 0u;
            }
            if (q->next_deliver_seq <= act.seq) q->next_deliver_seq = act.seq + 1u;
        }
        integ_unlock(integ);
        if (act.from_3f) {
            emit_3f_completion(integ, (uint64_t)act.queue, act.seq, act.plan_digest,
                               (act.status == NVMTL_N3D_OK) ? 0 : (int32_t)act.status);
        }
    }
    return result;
}

/* ---- Public config / lifecycle ------------------------------------------- */

void nullarc_native_integration_config_init(nullarc_native_integration_config_t *config,
                                            nvmtl_native_device *device)
{
    if (!config) return;
    memset(config, 0, sizeof(*config));
    config->abi_version = NULLARC_NATIVE_INTEG_ABI_VERSION;
    config->struct_size = (uint32_t)sizeof(*config);
    config->device = device;
}

int nullarc_native_integration_create(const nullarc_native_integration_config_t *config,
                                      nullarc_native_integration **out,
                                      char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (!out) return NULLARC_NATIVE_INTEG_ERR_ARG;
    *out = NULL;
    if (!config || !config->device ||
        config->abi_version != NULLARC_NATIVE_INTEG_ABI_VERSION ||
        config->struct_size != (uint32_t)sizeof(*config) ||
        config->reserved[0] != 0u || config->reserved[1] != 0u ||
        config->reserved[2] != 0u || config->reserved[3] != 0u)
        return integ_err(err, err_len, "integration_create: invalid config");

    uint32_t plan_cap = config->max_plans ? config->max_plans : INTEG_MAX_PLANS_DEFAULT;
    uint32_t queue_cap = config->max_queues ? config->max_queues : INTEG_MAX_QUEUES_DEFAULT;
    if (plan_cap == 0u || plan_cap > INTEG_MAX_PLANS_LIMIT ||
        queue_cap == 0u || queue_cap > INTEG_MAX_QUEUES_LIMIT)
        return integ_err(err, err_len, "integration_create: plan/queue capacity out of range");

    nullarc_native_integration *integ =
        (nullarc_native_integration *)calloc(1u, sizeof(*integ));
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_NOMEM;
    integ->magic = INTEG_MAGIC;
    integ->config = *config;
    integ->device = config->device;
    pthread_mutexattr_t mattr;
    (void)pthread_mutexattr_init(&mattr);
    (void)pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_RECURSIVE);
    if (pthread_mutex_init(&integ->state_lock, &mattr) != 0 ||
        pthread_mutex_init(&integ->event_lock, NULL) != 0) {
        (void)pthread_mutexattr_destroy(&mattr);
        /* event_lock may not be initialized if the first init failed */
        free(integ);
        return NULLARC_NATIVE_INTEG_ERR_STATE;
    }
    (void)pthread_mutexattr_destroy(&mattr);
    integ->locks_ready = 1u;

    integ->plans = (plan_slot_t *)calloc(plan_cap, sizeof(plan_slot_t));
    integ->queues = (integ_queue_t *)calloc(queue_cap, sizeof(integ_queue_t));
    integ->plan_cap = plan_cap;
    integ->queue_cap = queue_cap;
    if (!integ->plans || !integ->queues) goto fail;

    nullarc_native_res_config rcfg;
    nullarc_native_res_config_init(&rcfg, nullarc_native_res_device_ops_native_device(config->device));
    rcfg.max_resources = config->max_resources;
    rcfg.max_leases = config->max_leases;
    rcfg.max_usage_entries = config->max_usage_entries;
    rcfg.max_queues = config->max_resource_queues;
    rcfg.notify.ctx = integ;
    rcfg.notify.on_reclaimed = integ_reclaim_cb;
    nullarc_native_res_status rrc = nullarc_native_res_manager_create(&rcfg, &integ->res);
    if (rrc != NULLARC_NATIVE_RES_OK) goto fail;

    nullarc_native_sync_config scfg;
    nullarc_native_sync_config_init(&scfg);
    scfg.max_submissions = config->max_sync_submissions ? config->max_sync_submissions
                                                        : NULLARC_NATIVE_SYNC_DEFAULT_MAX_SUBMISSIONS;
    scfg.max_resources_per_submission = config->max_sync_resources ? config->max_sync_resources
                                                                   : INTEG_MAX_SYNC_RESOURCES;
    scfg.max_queues = config->max_sync_queues ? config->max_sync_queues
                                              : NULLARC_NATIVE_SYNC_DEFAULT_MAX_QUEUES;
    scfg.ops.ctx = integ;
    scfg.ops.validate_resource = integ_sync_validate_resource;
    scfg.ops.resource_retire = integ_sync_resource_retire;
    scfg.ops.validate_plan = integ_sync_validate_plan;
    scfg.ops.plan_retire = integ_sync_plan_retire;
    scfg.ops.queue_progress = integ_sync_queue_progress;
    integ->sync = nullarc_native_sync_create(&scfg);
    if (!integ->sync) goto fail;

    nvmtl_n3d_device_config_t dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    dcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    dcfg.struct_size = (uint32_t)sizeof(dcfg);
    dcfg.name = "nullarc-native-integration";
    dcfg.submit.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    dcfg.submit.struct_size = (uint32_t)sizeof(dcfg.submit);
    dcfg.submit.name = "integration-submit";
    dcfg.submit.ctx = integ;
    dcfg.submit.submit = integ_d3_submit;
    dcfg.plan.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    dcfg.plan.struct_size = (uint32_t)sizeof(dcfg.plan);
    dcfg.plan.name = "integration-plan";
    dcfg.plan.ctx = integ;
    dcfg.plan.validate = integ_d3_plan_validate;
    dcfg.plan.retain = integ_d3_plan_retain;
    dcfg.plan.release = integ_d3_plan_release;
    dcfg.resource.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    dcfg.resource.struct_size = (uint32_t)sizeof(dcfg.resource);
    dcfg.resource.name = "integration-resource";
    dcfg.resource.ctx = integ;
    dcfg.resource.validate = integ_d3_resource_validate;
    dcfg.resource.retain = integ_d3_resource_retain;
    dcfg.resource.release = integ_d3_resource_release;
    dcfg.notify.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    dcfg.notify.struct_size = (uint32_t)sizeof(dcfg.notify);
    dcfg.notify.name = "integration-notify";
    dcfg.notify.ctx = integ;
    dcfg.notify.on_terminal = integ_d3_notify;
    nvmtl_n3d_status_t drc = nvmtl_n3d_device_create(&dcfg, &integ->n3d_dev, err, err_len);
    if (drc != NVMTL_N3D_OK) goto fail;
    *out = integ;
    return NULLARC_NATIVE_INTEG_OK;

fail:
    if (integ->sync) (void)nullarc_native_sync_destroy(integ->sync);
    if (integ->res) nullarc_native_res_manager_destroy(integ->res);
    free(integ->plans);
    free(integ->queues);
    if (integ->locks_ready) {
        (void)pthread_mutex_destroy(&integ->state_lock);
        (void)pthread_mutex_destroy(&integ->event_lock);
    }
    free(integ);
    if (err && err_len > 0u && err[0] == '\0')
        (void)snprintf(err, err_len, "integration_create: layer initialization failed");
    return NULLARC_NATIVE_INTEG_ERR_STATE;
}

int nullarc_native_integration_destroy(nullarc_native_integration *integ)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    if (integ->magic != INTEG_MAGIC) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    if (integ->stats.active_plans > 0u || integ->stats.active_queues > 0u) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_BUSY;
    }
    for (uint32_t i = 0u; i < integ->queue_cap; i++) {
        if (integ->queues[i].active || integ->queues[i].ring) {
            integ_unlock(integ);
            return NULLARC_NATIVE_INTEG_ERR_BUSY;
        }
    }
    nullarc_native_res_stats rs;
    memset(&rs, 0, sizeof(rs));
    if (three_e_enter(integ)) {
        nullarc_native_res_get_stats(integ->res, &rs);
        three_e_leave(integ);
    }
    if (rs.active_resources != 0u || rs.active_leases != 0u ||
        rs.active_usages != 0u || rs.active_heaps != 0u) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_BUSY;
    }
    integ_unlock(integ);

    nvmtl_n3d_status_t drc = nvmtl_n3d_device_destroy(integ->n3d_dev);
    if (drc != NVMTL_N3D_OK) return NULLARC_NATIVE_INTEG_ERR_BUSY;
    if (nullarc_native_sync_destroy(integ->sync) != 0) return NULLARC_NATIVE_INTEG_ERR_STATE;
    nullarc_native_res_manager_destroy(integ->res);
    free(integ->plans);
    free(integ->queues);
    (void)pthread_mutex_destroy(&integ->state_lock);
    (void)pthread_mutex_destroy(&integ->event_lock);
    integ->magic = 0u;
    free(integ);
    return NULLARC_NATIVE_INTEG_OK;
}

int nullarc_native_integration_get_stats(nullarc_native_integration *integ,
                                         nullarc_native_integration_stats_t *out_stats)
{
    if (!integ || !out_stats) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    *out_stats = integ->stats;
    integ_unlock(integ);
    return NULLARC_NATIVE_INTEG_OK;
}

/* ---- Handle translation -------------------------------------------------- */

nvmtl_n3d_resource_handle_t
nullarc_native_integration_wire_from_resource(nullarc_native_res_handle handle)
{
    return wire_from_res_locked(handle);
}

int nullarc_native_integration_resource_from_wire(nvmtl_n3d_resource_handle_t wire,
                                                  nullarc_native_res_handle *out_handle)
{
    return wire_to_res_locked(wire, out_handle);
}

/* ---- 3E resource wrappers ------------------------------------------------ */

int nullarc_native_integration_buffer_create(nullarc_native_integration *integ,
                                             uint64_t size, uint64_t alignment, uint32_t flags,
                                             nvmtl_n3d_resource_handle_t *out_handle)
{
    if (out_handle) *out_handle = 0u;
    if (!integ || !out_handle) return NULLARC_NATIVE_INTEG_ERR_ARG;
    nullarc_native_res_buffer_desc d;
    memset(&d, 0, sizeof(d));
    d.size = size;
    d.alignment = alignment;
    d.flags = flags;
    integ_lock(integ);
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_handle rh = 0u;
    nullarc_native_res_status st = nullarc_native_res_buffer_create(integ->res, &d, &rh);
    three_e_leave(integ);
    if (st == NULLARC_NATIVE_RES_OK) {
        nvmtl_n3d_resource_handle_t w = wire_from_res_locked(rh);
        if (w == 0u) st = NULLARC_NATIVE_RES_ERR_TRANSPORT;
        else *out_handle = w;
    }
    integ_unlock(integ);
    return (int)st;
}

int nullarc_native_integration_texture_create(nullarc_native_integration *integ,
                                              const nullarc_native_res_texture_desc *desc,
                                              nvmtl_n3d_resource_handle_t *out_handle)
{
    if (out_handle) *out_handle = 0u;
    if (!integ || !desc || !out_handle) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_handle rh = 0u;
    nullarc_native_res_status st = nullarc_native_res_texture_create(integ->res, desc, &rh);
    three_e_leave(integ);
    if (st == NULLARC_NATIVE_RES_OK) {
        nvmtl_n3d_resource_handle_t w = wire_from_res_locked(rh);
        if (w == 0u) st = NULLARC_NATIVE_RES_ERR_TRANSPORT;
        else *out_handle = w;
    }
    integ_unlock(integ);
    return (int)st;
}

int nullarc_native_integration_heap_create(nullarc_native_integration *integ,
                                           const nullarc_native_res_heap_desc *desc,
                                           nvmtl_n3d_resource_handle_t *out_handle)
{
    if (out_handle) *out_handle = 0u;
    if (!integ || !desc || !out_handle) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_handle rh = 0u;
    nullarc_native_res_status st = nullarc_native_res_heap_create(integ->res, desc, &rh);
    three_e_leave(integ);
    if (st == NULLARC_NATIVE_RES_OK) {
        nvmtl_n3d_resource_handle_t w = wire_from_res_locked(rh);
        if (w == 0u) st = NULLARC_NATIVE_RES_ERR_TRANSPORT;
        else *out_handle = w;
    }
    integ_unlock(integ);
    return (int)st;
}

int nullarc_native_integration_heap_alloc_buffer(nullarc_native_integration *integ,
                                                 nvmtl_n3d_resource_handle_t heap_wire,
                                                 const nullarc_native_res_buffer_desc *desc,
                                                 nvmtl_heap_hazard_mode hazard,
                                                 nvmtl_n3d_resource_handle_t *out_handle)
{
    if (out_handle) *out_handle = 0u;
    if (!integ || !desc || !out_handle) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    nullarc_native_res_handle heap = 0u;
    int wrc = wire_to_res_locked(heap_wire, &heap);
    if (wrc != NULLARC_NATIVE_INTEG_OK) {
        integ_unlock(integ);
        return NULLARC_NATIVE_RES_ERR_INVALID;
    }
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_handle rh = 0u;
    nullarc_native_res_status st =
        nullarc_native_res_heap_alloc_buffer(integ->res, heap, desc, hazard, &rh);
    three_e_leave(integ);
    if (st == NULLARC_NATIVE_RES_OK) {
        nvmtl_n3d_resource_handle_t w = wire_from_res_locked(rh);
        if (w == 0u) st = NULLARC_NATIVE_RES_ERR_TRANSPORT;
        else *out_handle = w;
    }
    integ_unlock(integ);
    return (int)st;
}

int nullarc_native_integration_resource_retain(nullarc_native_integration *integ,
                                               nvmtl_n3d_resource_handle_t wire)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    nullarc_native_res_handle rh = 0u;
    if (wire_to_res_locked(wire, &rh) != NULLARC_NATIVE_INTEG_OK) {
        integ_unlock(integ);
        return NULLARC_NATIVE_RES_ERR_INVALID;
    }
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_status st = nullarc_native_res_retain(integ->res, rh);
    three_e_leave(integ);
    integ_unlock(integ);
    return (int)st;
}

int nullarc_native_integration_resource_release(nullarc_native_integration *integ,
                                                nvmtl_n3d_resource_handle_t wire)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    nullarc_native_res_handle rh = 0u;
    if (wire_to_res_locked(wire, &rh) != NULLARC_NATIVE_INTEG_OK) {
        integ_unlock(integ);
        return NULLARC_NATIVE_RES_ERR_INVALID;
    }
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_status st = nullarc_native_res_release(integ->res, rh);
    three_e_leave(integ);
    integ_unlock(integ);
    return (int)st;
}

int nullarc_native_integration_resource_validate(nullarc_native_integration *integ,
                                                 nvmtl_n3d_resource_handle_t wire)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    nullarc_native_res_handle rh = 0u;
    if (wire_to_res_locked(wire, &rh) != NULLARC_NATIVE_INTEG_OK) {
        integ_unlock(integ);
        return NULLARC_NATIVE_RES_ERR_INVALID;
    }
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_status st = nullarc_native_res_validate(integ->res, rh);
    three_e_leave(integ);
    integ_unlock(integ);
    return (int)st;
}

int nullarc_native_integration_resource_query(nullarc_native_integration *integ,
                                              nvmtl_n3d_resource_handle_t wire,
                                              nullarc_native_res_info *out_info)
{
    if (!integ || !out_info) return NULLARC_NATIVE_INTEG_ERR_ARG;
    memset(out_info, 0, sizeof(*out_info));
    integ_lock(integ);
    nullarc_native_res_handle rh = 0u;
    if (wire_to_res_locked(wire, &rh) != NULLARC_NATIVE_INTEG_OK) {
        integ_unlock(integ);
        return NULLARC_NATIVE_RES_ERR_INVALID;
    }
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_status st = nullarc_native_res_query(integ->res, rh, out_info);
    three_e_leave(integ);
    integ_unlock(integ);
    return (int)st;
}

int nullarc_native_integration_resource_heap_query(nullarc_native_integration *integ,
                                                   nvmtl_n3d_resource_handle_t heap_wire,
                                                   nullarc_native_res_heap_info *out_info)
{
    if (!integ || !out_info) return NULLARC_NATIVE_INTEG_ERR_ARG;
    memset(out_info, 0, sizeof(*out_info));
    integ_lock(integ);
    nullarc_native_res_handle rh = 0u;
    if (wire_to_res_locked(heap_wire, &rh) != NULLARC_NATIVE_INTEG_OK) {
        integ_unlock(integ);
        return NULLARC_NATIVE_RES_ERR_INVALID;
    }
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_REENTRANT;
    }
    nullarc_native_res_status st = nullarc_native_res_heap_query(integ->res, rh, out_info);
    three_e_leave(integ);
    integ_unlock(integ);
    return (int)st;
}

void nullarc_native_integration_resource_stats(nullarc_native_integration *integ,
                                               nullarc_native_res_stats *out_stats)
{
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!integ) return;
    integ_lock(integ);
    if (!three_e_enter(integ)) {
        integ_unlock(integ);
        return;
    }
    nullarc_native_res_get_stats(integ->res, out_stats);
    three_e_leave(integ);
    integ_unlock(integ);
}

/* ---- 3D queue wrappers --------------------------------------------------- */

int nullarc_native_integration_queue_create(nullarc_native_integration *integ,
                                            nvmtl_native_queue_kind queue_kind,
                                            uint32_t max_in_flight,
                                            nvmtl_n3d_queue_handle_t *out_queue,
                                            char *err, size_t err_len)
{
    if (out_queue) *out_queue = NVMTL_N3D_HANDLE_NONE;
    if (!integ || !out_queue) return NULLARC_NATIVE_INTEG_ERR_ARG;
    nvmtl_n3d_queue_config_t qcfg;
    memset(&qcfg, 0, sizeof(qcfg));
    qcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    qcfg.struct_size = (uint32_t)sizeof(qcfg);
    qcfg.queue_kind = queue_kind;
    qcfg.max_in_flight = max_in_flight;
    qcfg.flags = 0u;

    nvmtl_n3d_queue_handle_t qh = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_status_t rc = nvmtl_n3d_queue_create(integ->n3d_dev, &qcfg, &qh, err, err_len);
    if (rc != NVMTL_N3D_OK) return (int)rc;
    nvmtl_n3d_queue_info_t info;
    memset(&info, 0, sizeof(info));
    (void)nvmtl_n3d_queue_info(qh, &info);
    uint32_t cap = info.max_in_flight ? info.max_in_flight : NVMTL_N3D_DEFAULT_MAX_IN_FLIGHT;
    tracked_sub_t *ring = (tracked_sub_t *)calloc(cap, sizeof(tracked_sub_t));
    if (!ring) {
        (void)nvmtl_n3d_queue_destroy(qh);
        return NULLARC_NATIVE_INTEG_ERR_NOMEM;
    }
    integ_lock(integ);
    integ_queue_t *slot = NULL;
    for (uint32_t i = 0u; i < integ->queue_cap; i++) {
        if (!integ->queues[i].active && !integ->queues[i].ring) {
            slot = &integ->queues[i];
            break;
        }
    }
    if (!slot) {
        integ_unlock(integ);
        free(ring);
        (void)nvmtl_n3d_queue_destroy(qh);
        return integ_err(err, err_len, "queue_create: integration queue slots exhausted");
    }
    memset(slot, 0, sizeof(*slot));
    slot->active = 1u;
    slot->kind = (uint8_t)queue_kind;
    slot->cap = cap;
    slot->queue = qh;
    slot->next_deliver_seq = 1u;
    slot->last_issued_seq = 0u;
    slot->ring = ring;
    integ->stats.queue_objects_created++;
    integ->stats.active_queues++;
    *out_queue = qh;
    integ_unlock(integ);
    return NULLARC_NATIVE_INTEG_OK;
}

int nullarc_native_integration_queue_destroy(nullarc_native_integration *integ,
                                             nvmtl_n3d_queue_handle_t queue)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    nvmtl_n3d_status_t rc = nvmtl_n3d_queue_destroy(queue);
    if (rc != NVMTL_N3D_OK) return (int)rc;
    integ_lock(integ);
    integ_queue_t *slot = find_queue_locked(integ, queue);
    if (slot) {
        if (slot->ring) {
            for (uint32_t i = 0u; i < slot->cap; i++) {
                if (slot->ring[i].active) integ->stats.fatal_errors++;
            }
            free(slot->ring);
        }
        memset(slot, 0, sizeof(*slot));
        integ->stats.queue_objects_destroyed++;
        if (integ->stats.active_queues > 0u) integ->stats.active_queues--;
    }
    integ_unlock(integ);
    return NULLARC_NATIVE_INTEG_OK;
}

int nullarc_native_integration_queue_info(nullarc_native_integration *integ,
                                          nvmtl_n3d_queue_handle_t queue,
                                          nvmtl_n3d_queue_info_t *out_info)
{
    if (!integ || !out_info) return NULLARC_NATIVE_INTEG_ERR_ARG;
    return (int)nvmtl_n3d_queue_info(queue, out_info);
}

int nullarc_native_integration_device_stats(nullarc_native_integration *integ,
                                            nvmtl_n3d_stats_t *out_stats)
{
    if (!integ || !out_stats) return NULLARC_NATIVE_INTEG_ERR_ARG;
    return (int)nvmtl_n3d_device_stats(integ->n3d_dev, out_stats);
}

int nullarc_native_integration_device_lost_status(nullarc_native_integration *integ,
                                                  nvmtl_n3d_status_t *out_status)
{
    if (!integ || !out_status) return NULLARC_NATIVE_INTEG_ERR_ARG;
    return (int)nvmtl_n3d_device_lost_status(integ->n3d_dev, out_status);
}

int nullarc_native_integration_cmdbuf_commit(nullarc_native_integration *integ,
                                             nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                             nvmtl_n3d_submission_id_t *out_id)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    int rc = (int)nvmtl_n3d_cmdbuf_commit(cmdbuf, out_id);
    (void)pthread_mutex_lock(&integ->event_lock);
    int frc = integ_flush_locked_event(integ);
    (void)pthread_mutex_unlock(&integ->event_lock);
    if (rc != (int)NVMTL_N3D_OK) return rc;
    return frc;
}

int nullarc_native_integration_flush(nullarc_native_integration *integ)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    int frc = integ_flush_locked_event(integ);
    (void)pthread_mutex_unlock(&integ->event_lock);
    return frc;
}

/* ---- 3F plans ------------------------------------------------------------ */

int nullarc_native_integration_plan_create(nullarc_native_integration *integ,
                                           const nullarc_native_integration_source_t *sources,
                                           size_t source_count,
                                           nvmtl_n3d_plan_handle_t *out_plan,
                                           char *err, size_t err_len)
{
    if (out_plan) *out_plan = NVMTL_N3D_HANDLE_NONE;
    if (err && err_len) err[0] = '\0';
    if (!integ || !sources || source_count == 0u || !out_plan)
        return NULLARC_NATIVE_INTEG_ERR_ARG;
    if (source_count > INTEG_MAX_SOURCES)
        return (int)NVMTL_NATIVE_PLAN_ERR_BUDGET_PASSES;

    integ_lock(integ);
    size_t total_map = 0u;
    for (size_t i = 0u; i < source_count; i++) {
        if (sources[i].map_count > 0u &&
            (!sources[i].capture_resource_ids || !sources[i].resource_handles)) {
            integ_unlock(integ);
            return NULLARC_NATIVE_INTEG_ERR_ARG;
        }
        if (total_map > 1024u - sources[i].map_count) {
            integ_unlock(integ);
            return NULLARC_NATIVE_INTEG_ERR_CAPACITY;
        }
        total_map += sources[i].map_count;
    }
    if (total_map == 0u) {
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_ARG;
    }

    nvmtl_native_plan_source_t *plan_sources =
        (nvmtl_native_plan_source_t *)calloc(source_count, sizeof(*plan_sources));
    nvmtl_native_plan_resource_map_t **maps =
        (nvmtl_native_plan_resource_map_t **)calloc(source_count, sizeof(*maps));
    uint64_t *uniq = (uint64_t *)calloc(total_map, sizeof(uint64_t));
    nullarc_native_res_lease *leases =
        (nullarc_native_res_lease *)calloc(total_map, sizeof(nullarc_native_res_lease));
    uint8_t *lease_held = (uint8_t *)calloc(total_map, sizeof(uint8_t));
    uint8_t *lease_used = (uint8_t *)calloc(total_map, sizeof(uint8_t));
    if (!plan_sources || !maps || !uniq || !leases || !lease_held || !lease_used) {
        free(plan_sources); free(maps); free(uniq); free(leases); free(lease_held); free(lease_used);
        integ_unlock(integ);
        return NULLARC_NATIVE_INTEG_ERR_NOMEM;
    }

    int rc = NULLARC_NATIVE_INTEG_OK;
    nvmtl_native_plan_t *plan = NULL;
    uint32_t uniq_n = 0u;
    size_t mcursor = 0u;
    for (size_t si = 0u; si < source_count && rc == NULLARC_NATIVE_INTEG_OK; si++) {
        const nullarc_native_integration_source_t *src = &sources[si];
        if (src->kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) {
            if (!src->compute_capture) { rc = NULLARC_NATIVE_INTEG_ERR_ARG; break; }
            plan_sources[si].kind = src->kind;
            plan_sources[si].compute_capture = src->compute_capture;
            plan_sources[si].render_capture = NULL;
        } else if (src->kind == NVMTL_NATIVE_PLAN_PASS_RENDER) {
            if (!src->render_capture) { rc = NULLARC_NATIVE_INTEG_ERR_ARG; break; }
            plan_sources[si].kind = src->kind;
            plan_sources[si].render_capture = src->render_capture;
            plan_sources[si].compute_capture = NULL;
        } else {
            rc = NULLARC_NATIVE_INTEG_ERR_ARG;
            break;
        }
        if (src->map_count > 0u) {
            maps[si] = (nvmtl_native_plan_resource_map_t *)calloc(
                src->map_count, sizeof(nvmtl_native_plan_resource_map_t));
            if (!maps[si]) { rc = NULLARC_NATIVE_INTEG_ERR_NOMEM; break; }
        }
        for (size_t mi = 0u; mi < src->map_count; mi++) {
            uint64_t rid = src->capture_resource_ids[mi];
            nvmtl_n3d_resource_handle_t wire = src->resource_handles[mi];
            nullarc_native_res_handle rh = 0u;
            if (rid == 0u || wire_to_res_locked(wire, &rh) != NULLARC_NATIVE_INTEG_OK) {
                rc = NULLARC_NATIVE_INTEG_ERR_ARG;
                break;
            }
            for (size_t prev = 0u; prev < mi; prev++) {
                if (src->capture_resource_ids[prev] == rid ||
                    src->resource_handles[prev] == wire) {
                    rc = NULLARC_NATIVE_INTEG_ERR_ARG;
                    break;
                }
            }
            if (rc != NULLARC_NATIVE_INTEG_OK) break;
            int dup = 0;
            for (uint32_t u = 0u; u < uniq_n; u++) {
                if (uniq[u] == wire) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) uniq[uniq_n++] = wire;
            maps[si][mi].capture_resource_id = rid;
            maps[si][mi].handle = wire;
        }
        plan_sources[si].resource_map = maps[si];
        plan_sources[si].resource_map_count = src->map_count;
        mcursor += src->map_count;
        (void)mcursor;
    }
    if (rc != NULLARC_NATIVE_INTEG_OK) goto cleanup;

    for (uint32_t u = 0u; u < uniq_n; u++) {
        nullarc_native_res_handle rh = 0u;
        if (wire_to_res_locked(uniq[u], &rh) != NULLARC_NATIVE_INTEG_OK) {
            rc = NULLARC_NATIVE_INTEG_ERR_ARG;
            goto cleanup;
        }
        if (!three_e_enter(integ)) {
            rc = NULLARC_NATIVE_INTEG_ERR_REENTRANT;
            goto cleanup;
        }
        nullarc_native_res_status lst = nullarc_native_res_lease_acquire(
            integ->res, rh, &leases[u]);
        three_e_leave(integ);
        if (lst != NULLARC_NATIVE_RES_OK) {
            rc = (int)lst;
            goto cleanup;
        }
        lease_held[u] = 1u;
    }

    nvmtl_native_resource_ops_t rops;
    memset(&rops, 0, sizeof(rops));
    rops.abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    rops.struct_size = (uint32_t)sizeof(rops);
    rops.ctx = integ;
    rops.query = integ_3f_resource_query;
    int brc = nvmtl_native_plan_build_from_sources(plan_sources, source_count, NULL,
                                                   &rops, &plan, err, err_len);
    if (brc != NVMTL_NATIVE_PLAN_OK) {
        rc = brc;
        goto cleanup;
    }
    brc = nvmtl_native_plan_validate(plan, err, err_len);
    if (brc != NVMTL_NATIVE_PLAN_OK) {
        rc = brc;
        goto cleanup;
    }
    brc = nvmtl_native_plan_verify_sources(plan, plan_sources, source_count, err, err_len);
    if (brc != NVMTL_NATIVE_PLAN_OK) {
        rc = brc;
        goto cleanup;
    }

    uint32_t rn = nvmtl_native_plan_resource_count(plan);
    if (rn == 0u || rn > uniq_n) {
        rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNUSED;
        goto cleanup;
    }
    nvmtl_n3d_resource_handle_t *ps_res =
        (nvmtl_n3d_resource_handle_t *)calloc(rn, sizeof(*ps_res));
    nullarc_native_res_lease *ps_leases =
        (nullarc_native_res_lease *)calloc(rn, sizeof(*ps_leases));
    if (!ps_res || !ps_leases) {
        free(ps_res); free(ps_leases);
        rc = NULLARC_NATIVE_INTEG_ERR_NOMEM;
        goto cleanup;
    }
    for (uint32_t i = 0u; i < rn; i++) {
        nvmtl_native_plan_resource_info_t ri;
        if (nvmtl_native_plan_get_resource(plan, i, &ri) != NVMTL_NATIVE_PLAN_OK) {
            rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN;
            goto cleanup_with_ps;
        }
        int found = -1;
        for (uint32_t u = 0u; u < uniq_n; u++) {
            if (uniq[u] == ri.handle) {
                found = (int)u;
                break;
            }
        }
        if (found < 0 || !lease_held[(uint32_t)found]) {
            rc = NVMTL_NATIVE_PLAN_ERR_RESOURCE_UNKNOWN;
            goto cleanup_with_ps;
        }
        ps_res[i] = ri.handle;
        ps_leases[i] = leases[(uint32_t)found];
    }

    plan_slot_t *slot = NULL;
    for (uint32_t i = 0u; i < integ->plan_cap; i++) {
        if (!integ->plans[i].active) {
            slot = &integ->plans[i];
            break;
        }
    }
    if (!slot) {
        rc = NULLARC_NATIVE_INTEG_ERR_CAPACITY;
        goto cleanup_with_ps;
    }
    uint32_t gen = slot->generation ? slot->generation : 1u;
    if (gen == 0u) gen = 1u;
    memset(slot, 0, sizeof(*slot));
    slot->active = 1u;
    slot->owner_released = 0u;
    slot->slot_index = (uint32_t)(slot - integ->plans);
    slot->generation = gen;
    slot->ref_count = 1u;
    slot->plan = plan;
    slot->digest = nvmtl_native_plan_digest(plan);
    slot->resources = ps_res;
    slot->leases = ps_leases;
    slot->resource_count = rn;
    slot->pass_count = nvmtl_native_plan_pass_count(plan);
    slot->op_count = nvmtl_native_plan_op_count(plan);
    for (uint32_t p = 0u; p < slot->pass_count; p++) {
        nvmtl_native_plan_pass_info_t pi;
        if (nvmtl_native_plan_get_pass(plan, p, &pi) != NVMTL_NATIVE_PLAN_OK) continue;
        if (pi.kind == NVMTL_NATIVE_PLAN_PASS_COMPUTE) slot->compute_passes++;
        else if (pi.kind == NVMTL_NATIVE_PLAN_PASS_RENDER) slot->render_passes++;
    }
    /* The slot now owns the rn referenced leases; mark them transferred. */
    for (uint32_t i = 0u; i < rn; i++) {
        for (uint32_t u = 0u; u < uniq_n; u++) {
            if (uniq[u] == ps_res[i]) {
                lease_held[u] = 0u;
                lease_used[u] = 1u;
                break;
            }
        }
    }
    ps_res = NULL;
    ps_leases = NULL;
    plan = NULL; /* owned by slot */
    /* Release leases for map entries not referenced by the finalized plan. */
    for (uint32_t u = 0u; u < uniq_n; u++) {
        if (lease_used[u] || !lease_held[u]) continue;
        if (three_e_enter(integ)) {
            (void)nullarc_native_res_lease_release(integ->res, leases[u]);
            three_e_leave(integ);
        } else {
            integ->stats.fatal_errors++;
        }
        lease_held[u] = 0u;
    }
    integ->stats.plan_objects_created++;
    integ->stats.active_plans++;
    *out_plan = nvmtl_n3d_resource_handle_make(slot->generation, slot->slot_index);
    rc = NULLARC_NATIVE_INTEG_OK;
    goto cleanup;

cleanup_with_ps:
    free(ps_res);
    free(ps_leases);
cleanup:
    if (plan) nvmtl_native_plan_destroy(plan);
    for (uint32_t u = 0u; u < uniq_n; u++) {
        if (lease_held[u]) {
            if (three_e_enter(integ)) {
                (void)nullarc_native_res_lease_release(integ->res, leases[u]);
                three_e_leave(integ);
            } else {
                integ->stats.fatal_errors++;
            }
        }
    }
    for (size_t si = 0u; si < source_count; si++) free(maps[si]);
    free(maps);
    free(plan_sources);
    free(uniq);
    free(leases);
    free(lease_held);
    free(lease_used);
    integ_unlock(integ);
    if (rc != NULLARC_NATIVE_INTEG_OK && err && err_len > 0u && err[0] == '\0')
        (void)snprintf(err, err_len, "plan_create failed (%d)", rc);
    return rc;
}

int nullarc_native_integration_plan_destroy(nullarc_native_integration *integ,
                                            nvmtl_n3d_plan_handle_t plan)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    plan_slot_t *slot = plan_lookup_locked(integ, plan);
    int rc = NULLARC_NATIVE_INTEG_OK;
    if (!slot) rc = NULLARC_NATIVE_INTEG_ERR_STALE;
    else if (slot->owner_released) rc = NULLARC_NATIVE_INTEG_ERR_STATE;
    else {
        slot->owner_released = 1u;
        if (slot->ref_count > 0u) slot->ref_count--;
        if (slot->ref_count == 0u) plan_finalize_locked(integ, slot);
    }
    integ_unlock(integ);
    return rc;
}

int nullarc_native_integration_plan_validate(nullarc_native_integration *integ,
                                             nvmtl_n3d_plan_handle_t plan,
                                             char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    plan_slot_t *slot = plan_lookup_locked(integ, plan);
    int rc = plan_validate_locked(integ, slot, 1, 0, NVMTL_NATIVE_QUEUE_GFX, err, err_len);
    integ_unlock(integ);
    return rc;
}

int nullarc_native_integration_plan_info(nullarc_native_integration *integ,
                                         nvmtl_n3d_plan_handle_t plan,
                                         nullarc_native_integration_plan_info_t *out_info)
{
    if (!out_info) return NULLARC_NATIVE_INTEG_ERR_ARG;
    memset(out_info, 0, sizeof(*out_info));
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    plan_slot_t *slot = plan_lookup_locked(integ, plan);
    int rc = NULLARC_NATIVE_INTEG_OK;
    if (!slot) rc = NULLARC_NATIVE_INTEG_ERR_STALE;
    else {
        out_info->abi_version = NULLARC_NATIVE_INTEG_ABI_VERSION;
        out_info->struct_size = (uint32_t)sizeof(*out_info);
        out_info->handle = plan;
        out_info->digest = slot->digest;
        out_info->pass_count = slot->pass_count;
        out_info->op_count = slot->op_count;
        out_info->resource_count = slot->resource_count;
        out_info->compute_passes = slot->compute_passes;
        out_info->render_passes = slot->render_passes;
        out_info->ref_count = slot->ref_count;
        out_info->owner_live = slot->owner_released ? 0u : 1u;
    }
    integ_unlock(integ);
    return rc;
}

int nullarc_native_integration_plan_digest(nullarc_native_integration *integ,
                                           nvmtl_n3d_plan_handle_t plan,
                                           uint64_t *out_digest)
{
    if (!integ || !out_digest) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    plan_slot_t *slot = plan_lookup_locked(integ, plan);
    int rc = NULLARC_NATIVE_INTEG_OK;
    if (!slot || !slot->plan) rc = NULLARC_NATIVE_INTEG_ERR_STALE;
    else *out_digest = nvmtl_native_plan_digest(slot->plan);
    integ_unlock(integ);
    return rc;
}

static int integ_3f_queue_submit(void *ctx, uint64_t queue_id,
                                 const nvmtl_native_plan_t *plan,
                                 const nvmtl_native_completion_ops_t *completion,
                                 nvmtl_native_submission_t *out_submission)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ || !plan || !completion || !out_submission) return 1;
    integ_lock(integ);
    nvmtl_n3d_plan_handle_t plan_handle = NVMTL_N3D_HANDLE_NONE;
    uint64_t digest = 0u;
    uint32_t rn = nvmtl_native_plan_resource_count(plan);
    nvmtl_n3d_resource_handle_t resources[NVMTL_NATIVE_PLAN_MAX_RESOURCES];
    if (rn == 0u || rn > NVMTL_NATIVE_PLAN_MAX_RESOURCES) {
        integ_unlock(integ);
        return 1;
    }
    for (uint32_t i = 0u; i < integ->plan_cap; i++) {
        plan_slot_t *s = &integ->plans[i];
        if (s->active && s->plan == plan) {
            plan_handle = nvmtl_n3d_resource_handle_make(s->generation, s->slot_index);
            digest = s->digest;
            break;
        }
    }
    if (plan_handle == NVMTL_N3D_HANDLE_NONE) {
        integ_unlock(integ);
        return 1;
    }
    integ_unlock(integ);
    for (uint32_t i = 0u; i < rn; i++) {
        nvmtl_native_plan_resource_info_t ri;
        if (nvmtl_native_plan_get_resource(plan, i, &ri) != NVMTL_NATIVE_PLAN_OK) {
            return 1;
        }
        resources[i] = ri.handle;
    }

    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    char err[128];
    if (nvmtl_n3d_cmdbuf_create((nvmtl_n3d_queue_handle_t)queue_id, 0u, &cb,
                                err, sizeof(err)) != NVMTL_N3D_OK)
        return 1;
    if (nvmtl_n3d_cmdbuf_begin(cb) != NVMTL_N3D_OK) {
        (void)nvmtl_n3d_cmdbuf_destroy(cb);
        return 1;
    }
    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = plan_handle;
    desc.payload = digest;
    desc.resources = resources;
    desc.resource_count = rn;
    int rec_ok = (nvmtl_n3d_cmdbuf_record(cb, &desc) == NVMTL_N3D_OK) &&
                 (nvmtl_n3d_cmdbuf_end(cb) == NVMTL_N3D_OK);
    if (!rec_ok) {
        (void)nvmtl_n3d_cmdbuf_destroy(cb);
        return 1;
    }
    nvmtl_n3d_submission_id_t id = { 0u, 0u };
    const nvmtl_native_completion_ops_t *prev_tls = tls_3f_completion;
    tls_3f_completion = completion;
    nvmtl_n3d_status_t crc = nvmtl_n3d_cmdbuf_commit(cb, &id);
    tls_3f_completion = prev_tls;
    (void)nvmtl_n3d_cmdbuf_destroy(cb);
    if (crc != NVMTL_N3D_OK || id.queue_id == 0u || id.seq == 0u) return 1;
    out_submission->queue_id = id.queue_id;
    out_submission->sequence = id.seq;
    return 0;
}

static int integ_3f_queue_last_sequence(void *ctx, uint64_t queue_id, uint64_t *out_last)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ || !out_last) return 1;
    nvmtl_n3d_queue_info_t info;
    memset(&info, 0, sizeof(info));
    if (nvmtl_n3d_queue_info((nvmtl_n3d_queue_handle_t)queue_id, &info) != NVMTL_N3D_OK)
        return 1;
    *out_last = info.last_submitted_seq;
    return 0;
}

static int integ_3f_completion_notify(void *ctx, const nvmtl_native_completion_t *completion)
{
    nullarc_native_integration *integ = (nullarc_native_integration *)ctx;
    if (!integ || !completion) return -1;
    integ_lock(integ);
    integ->stats.three_f_completions++;
    void (*obs)(void *, const nvmtl_native_completion_t *) = integ->config.on_3f_completion;
    void *obs_ctx = integ->config.observer_ctx;
    integ_unlock(integ);
    if (obs) obs(obs_ctx, completion);
    return 0;
}

int nullarc_native_integration_plan_submit_3f(nullarc_native_integration *integ,
                                              nvmtl_n3d_plan_handle_t plan,
                                              nvmtl_n3d_queue_handle_t queue,
                                              nvmtl_native_submission_t *out_submission,
                                              char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (out_submission) {
        out_submission->queue_id = 0u;
        out_submission->sequence = 0u;
    }
    if (!integ || !out_submission || queue == NVMTL_N3D_HANDLE_NONE)
        return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    integ_lock(integ);
    plan_slot_t *slot = plan_lookup_locked(integ, plan);
    if (!slot || slot->owner_released || !slot->plan) {
        integ_unlock(integ);
        (void)pthread_mutex_unlock(&integ->event_lock);
        return NULLARC_NATIVE_INTEG_ERR_STALE;
    }
    const nvmtl_native_plan_t *plan_ptr = slot->plan;
    slot->ref_count++;
    integ_unlock(integ);

    nvmtl_native_queue_ops_t qops;
    memset(&qops, 0, sizeof(qops));
    qops.abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    qops.struct_size = (uint32_t)sizeof(qops);
    qops.ctx = integ;
    qops.submit = integ_3f_queue_submit;
    qops.last_sequence = integ_3f_queue_last_sequence;
    nvmtl_native_resource_ops_t rops;
    memset(&rops, 0, sizeof(rops));
    rops.abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    rops.struct_size = (uint32_t)sizeof(rops);
    rops.ctx = integ;
    rops.query = integ_3f_resource_query;
    nvmtl_native_completion_ops_t cops;
    memset(&cops, 0, sizeof(cops));
    cops.abi_version = NVMTL_NATIVE_PLAN_ABI_VERSION;
    cops.struct_size = (uint32_t)sizeof(cops);
    cops.ctx = integ;
    cops.notify = integ_3f_completion_notify;
    nvmtl_native_plan_submit_request_t req;
    memset(&req, 0, sizeof(req));
    req.queue_id = (uint64_t)queue;
    req.queue_ops = &qops;
    req.resource_ops = &rops;
    req.completion_ops = &cops;

    int rc = nvmtl_native_plan_submit(plan_ptr, &req, out_submission, err, err_len);

    integ_lock(integ);
    slot = plan_lookup_locked(integ, plan);
    if (slot) {
        if (slot->ref_count > 0u) slot->ref_count--;
        if (slot->ref_count == 0u && slot->owner_released) plan_finalize_locked(integ, slot);
    }
    integ_unlock(integ);
    int frc = integ_flush_locked_event(integ);
    (void)pthread_mutex_unlock(&integ->event_lock);
    if (rc == NVMTL_NATIVE_PLAN_OK && frc != NULLARC_NATIVE_INTEG_OK) return frc;
    return rc;
}

/* ---- Outer event injection ---------------------------------------------- */

static int integ_finish_event(nullarc_native_integration *integ, int rc)
{
    if (rc == (int)NULLARC_NATIVE_SYNC_DUPLICATE) {
        integ_lock(integ);
        integ->stats.sync_duplicate_events++;
        integ_unlock(integ);
    }
    int frc = integ_flush_locked_event(integ);
    (void)pthread_mutex_unlock(&integ->event_lock);
    if (rc != (int)NULLARC_NATIVE_SYNC_OK) return rc;
    return frc;
}

static void integ_mark_timeout_state(nullarc_native_integration *integ,
                                     nullarc_native_submission_id id)
{
    integ_lock(integ);
    tracked_sub_t *ts = tracked_lookup_locked(integ, id.queue_id, id.seq, NULL);
    if (ts) {
        ts->sync_state = NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN;
        ts->sync_reason = NULLARC_NATIVE_REASON_TIMEOUT;
        ts->timed_out_before_resolution = 1u;
    }
    integ_unlock(integ);
}

int nullarc_native_integration_event_success(nullarc_native_integration *integ,
                                             uint64_t queue_id, uint64_t seq,
                                             uint64_t backend_seqno)
{
    if (!integ || queue_id == 0u || seq == 0u) return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    nullarc_native_submission_id id = { queue_id, seq };
    int rc = (int)nullarc_native_sync_event_success(integ->sync, id, backend_seqno);
    return integ_finish_event(integ, rc);
}

int nullarc_native_integration_event_failure(nullarc_native_integration *integ,
                                             uint64_t queue_id, uint64_t seq,
                                             uint64_t backend_seqno,
                                             nullarc_native_reason reason)
{
    if (!integ || queue_id == 0u || seq == 0u) return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    nullarc_native_submission_id id = { queue_id, seq };
    int rc = (int)nullarc_native_sync_event_failure(integ->sync, id, backend_seqno, reason);
    if (rc == (int)NULLARC_NATIVE_SYNC_OK && reason == NULLARC_NATIVE_REASON_DEVICE_LOST) {
        integ_lock(integ);
        integ->lost_3g = 1u;
        integ_unlock(integ);
        (void)nullarc_native_sync_event_device_lost(integ->sync);
    }
    return integ_finish_event(integ, rc);
}

int nullarc_native_integration_event_timeout(nullarc_native_integration *integ,
                                             uint64_t queue_id, uint64_t seq)
{
    if (!integ || queue_id == 0u || seq == 0u) return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    nullarc_native_submission_id id = { queue_id, seq };
    int rc = (int)nullarc_native_sync_event_timeout(integ->sync, id);
    if (rc == (int)NULLARC_NATIVE_SYNC_OK) {
        integ_lock(integ);
        integ->stats.sync_timeouts++;
        integ_unlock(integ);
        integ_mark_timeout_state(integ, id);
    }
    return integ_finish_event(integ, rc);
}

int nullarc_native_integration_event_device_lost(nullarc_native_integration *integ)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    integ_lock(integ);
    integ->lost_3g = 1u;
    integ_unlock(integ);
    int rc = (int)nullarc_native_sync_event_device_lost(integ->sync);
    return integ_finish_event(integ, rc);
}

int nullarc_native_integration_terminate_submission(nullarc_native_integration *integ,
                                                    uint64_t queue_id, uint64_t seq,
                                                    nullarc_native_reason reason)
{
    if (!integ || queue_id == 0u || seq == 0u) return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    nullarc_native_submission_id id = { queue_id, seq };
    int rc = (int)nullarc_native_sync_terminate_submission(integ->sync, id, reason);
    if (rc == (int)NULLARC_NATIVE_SYNC_OK && reason == NULLARC_NATIVE_REASON_DEVICE_LOST) {
        integ_lock(integ);
        integ->lost_3g = 1u;
        integ_unlock(integ);
        (void)nullarc_native_sync_event_device_lost(integ->sync);
    }
    return integ_finish_event(integ, rc);
}

int nullarc_native_integration_terminate_queue(nullarc_native_integration *integ,
                                               uint64_t queue_id,
                                               nullarc_native_reason reason)
{
    if (!integ || queue_id == 0u) return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    int rc = (int)nullarc_native_sync_terminate_queue(integ->sync, queue_id, reason);
    if (rc == (int)NULLARC_NATIVE_SYNC_OK && reason == NULLARC_NATIVE_REASON_DEVICE_LOST) {
        integ_lock(integ);
        integ->lost_3g = 1u;
        integ_unlock(integ);
        (void)nullarc_native_sync_event_device_lost(integ->sync);
    }
    return integ_finish_event(integ, rc);
}

int nullarc_native_integration_terminate_all(nullarc_native_integration *integ,
                                             nullarc_native_reason reason)
{
    if (!integ) return NULLARC_NATIVE_INTEG_ERR_ARG;
    (void)pthread_mutex_lock(&integ->event_lock);
    int rc = (int)nullarc_native_sync_terminate_all(integ->sync, reason);
    if (rc == (int)NULLARC_NATIVE_SYNC_OK && reason == NULLARC_NATIVE_REASON_DEVICE_LOST) {
        integ_lock(integ);
        integ->lost_3g = 1u;
        integ_unlock(integ);
        (void)nullarc_native_sync_event_device_lost(integ->sync);
    }
    return integ_finish_event(integ, rc);
}

/* ---- Queries ------------------------------------------------------------- */

int nullarc_native_integration_submission_info(nullarc_native_integration *integ,
                                               uint64_t queue_id, uint64_t seq,
                                               nullarc_native_integration_submission_info_t *out_info)
{
    if (!out_info) return NULLARC_NATIVE_INTEG_ERR_ARG;
    memset(out_info, 0, sizeof(*out_info));
    if (!integ || queue_id == 0u || seq == 0u) return NULLARC_NATIVE_INTEG_ERR_ARG;
    integ_lock(integ);
    tracked_sub_t *ts = tracked_lookup_locked(integ, queue_id, seq, NULL);
    int rc = NULLARC_NATIVE_INTEG_OK;
    if (!ts) rc = NULLARC_NATIVE_INTEG_ERR_STALE;
    else {
        out_info->abi_version = NULLARC_NATIVE_INTEG_ABI_VERSION;
        out_info->struct_size = (uint32_t)sizeof(*out_info);
        out_info->queue_id = ts->queue_id;
        out_info->seq = ts->seq;
        out_info->backend_seqno = ts->backend_seqno;
        out_info->cmdbuf = ts->cmdbuf;
        out_info->plan = ts->plan;
        out_info->sync_state = ts->sync_state;
        out_info->sync_reason = ts->sync_reason;
        out_info->timed_out_before_resolution = ts->timed_out_before_resolution;
        out_info->terminal_delivered_to_3d = ts->delivered;
        out_info->d3_status = ts->d3_status;
    }
    integ_unlock(integ);
    return rc;
}

int nullarc_native_integration_sync_stats(nullarc_native_integration *integ,
                                          nullarc_native_sync_stats *out_stats)
{
    if (!integ || !out_stats) return NULLARC_NATIVE_INTEG_ERR_ARG;
    return (int)nullarc_native_sync_get_stats(integ->sync, out_stats);
}

int nullarc_native_integration_sync_submission_info(nullarc_native_integration *integ,
                                                    uint64_t queue_id, uint64_t seq,
                                                    nullarc_native_submission_info *out_info)
{
    if (!integ || !out_info) return NULLARC_NATIVE_INTEG_ERR_ARG;
    nullarc_native_submission_id id = { queue_id, seq };
    return (int)nullarc_native_sync_submission_query(integ->sync, id, out_info);
}

int nullarc_native_integration_sync_fence_info(nullarc_native_integration *integ,
                                               uint64_t queue_id, uint64_t seq,
                                               nullarc_native_fence_info *out_info)
{
    if (!integ || !out_info) return NULLARC_NATIVE_INTEG_ERR_ARG;
    nullarc_native_submission_id id = { queue_id, seq };
    return (int)nullarc_native_sync_fence_query(integ->sync, id, out_info);
}
