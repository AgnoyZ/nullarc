/*
 * NullArc - Item 338 native frontend offline test harness implementation.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 */
#include "item338_native_frontend_harness.h"
#include "nvmtl_native_frontend.h"
#include "nvmtl_native_frontend_objc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct item338_harness {
    nvmtl_native_mock_transport mock;
    nvmtl_native_device *dev;
    struct nvmtl_native_frontend *fe;

    int refuse_next;
    int refuse_all;
    uint64_t backend_seqno;
    int reentry_probe;

    item338_harness_counters counters;
    item338_terminal_record terminals[ITEM338_MAX_RECORDS];
    item338_sync_record syncs[ITEM338_MAX_RECORDS];
    item338_reclaim_record reclaims[ITEM338_MAX_RECORDS];
    item338_qp_record qps[ITEM338_MAX_RECORDS];
};

static void harness_reentry_probe(item338_harness *h)
{
    if (!h || !h->reentry_probe || !h->fe) return;
    h->counters.observer_query_attempts++;
    item338_frontend_stats fs;
    item338_resource_stats rs;
    item338_fence_info fi;
    int ok = 1;
    if (item338_harness_frontend_stats(h, &fs) != 0) ok = 0;
    if (item338_harness_resource_stats(h, &rs) != 0) ok = 0;
    (void)item338_harness_fence_info(h, 1u, 1u, &fi);
    if (ok) h->counters.observer_queries_ok++;
}

static int harness_transport(void *ctx, nullarc_native_integration_submit_info_t *info)
{
    item338_harness *h = (item338_harness *)ctx;
    if (!h || !info) return -22;
    h->counters.transport_calls++;
    h->counters.last_digest = info->plan_digest;
    h->counters.last_queue = info->queue_id;
    h->counters.last_seq = info->seq;
    h->counters.last_resource_count = info->resource_count;
    h->counters.last_backend_seqno = 0u;
    if (h->refuse_all || h->refuse_next > 0) {
        if (h->refuse_next > 0) h->refuse_next--;
        h->counters.transport_refusals++;
        return -7;
    }
    if (h->backend_seqno != 0u) info->backend_seqno = h->backend_seqno;
    h->counters.last_backend_seqno = info->backend_seqno ? info->backend_seqno : info->seq;
    h->counters.transport_accepts++;
    return 0;
}

static void harness_on_terminal(void *ctx, const nvmtl_native_frontend_terminal_event_t *ev)
{
    item338_harness *h = (item338_harness *)ctx;
    if (!h || !ev) return;
    int idx = h->counters.terminal_events++;
    if (idx < ITEM338_MAX_RECORDS) {
        item338_terminal_record *r = &h->terminals[idx];
        memset(r, 0, sizeof(*r));
        r->cmdbuf = ev->cmdbuf;
        r->objc_token = ev->objc_token;
        r->queue_id = ev->queue_id;
        r->seq = ev->seq;
        r->backend_seqno = ev->backend_seqno;
        r->plan_digest = ev->plan_digest;
        r->plan = ev->plan;
        r->status = (int64_t)ev->status;
        r->timed_out_before_resolution = ev->timed_out_before_resolution;
        r->pass_count = ev->pass_count;
        r->op_count = ev->op_count;
        r->compute_passes = ev->compute_passes;
        r->render_passes = ev->render_passes;
        r->resource_count = ev->resource_count;
        for (uint32_t i = 0u; i < ev->resource_count && i < 32u; i++)
            r->resources[i] = ev->resources[i];
    }
    harness_reentry_probe(h);
}

static void harness_on_sync(void *ctx, const nullarc_native_completion_event *ev)
{
    item338_harness *h = (item338_harness *)ctx;
    if (!h || !ev) return;
    int idx = h->counters.sync_events++;
    if (idx < ITEM338_MAX_RECORDS) {
        item338_sync_record *r = &h->syncs[idx];
        memset(r, 0, sizeof(*r));
        r->queue_id = ev->queue_id;
        r->seq = ev->seq;
        r->backend_seqno = ev->backend_seqno;
        r->state = (int32_t)ev->state;
        r->reason = (int32_t)ev->reason;
        r->timed_out_before_resolution = ev->timed_out_before_resolution;
        r->resource_count = ev->resource_count;
    }
}

static void harness_on_reclaim(void *ctx, const nullarc_native_res_reclaim_event *ev)
{
    item338_harness *h = (item338_harness *)ctx;
    if (!h || !ev) return;
    int idx = h->counters.reclaim_events++;
    if (idx < ITEM338_MAX_RECORDS) {
        item338_reclaim_record *r = &h->reclaims[idx];
        memset(r, 0, sizeof(*r));
        r->handle = ev->handle;
        r->kind = (int32_t)ev->kind;
        r->reclaim_kind = (int32_t)ev->reclaim_kind;
        r->terminal_state = ev->terminal_state;
        r->terminal_reason = ev->terminal_reason;
        r->queue_id = ev->queue_id;
        r->seq = ev->seq;
    }
    harness_reentry_probe(h);
}

static void harness_on_qp(void *ctx, const nullarc_native_queue_progress *ev)
{
    item338_harness *h = (item338_harness *)ctx;
    if (!h || !ev) return;
    int idx = h->counters.qp_events++;
    if (idx < ITEM338_MAX_RECORDS) {
        item338_qp_record *r = &h->qps[idx];
        memset(r, 0, sizeof(*r));
        r->queue_id = ev->queue_id;
        r->resolved_through_seq = ev->resolved_through_seq;
        r->active_count = ev->active_count;
        r->all_success = ev->all_success;
    }
}

static void harness_on_3f(void *ctx, const nvmtl_native_completion_t *ev)
{
    item338_harness *h = (item338_harness *)ctx;
    (void)ev;
    if (h) h->counters.f3_events++;
}

int item338_harness_init(item338_harness **out, char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (!out) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    *out = NULL;
    item338_harness *h = (item338_harness *)calloc(1u, sizeof(*h));
    if (!h) return (int)NVMTL_NATIVE_FRONTEND_ERR_NOMEM;
    nvmtl_native_mock_init(&h->mock);
    nvmtl_native_device_config dcfg;
    nvmtl_native_device_config_init(&dcfg, nvmtl_native_mock_ops(&h->mock));
    if (nvmtl_native_device_create(&dcfg, &h->dev) != NVMTL_NATIVE_OK) {
        nvmtl_native_mock_cleanup(&h->mock);
        free(h);
        if (err && err_len) snprintf(err, err_len, "mock native device create failed");
        return (int)NVMTL_NATIVE_FRONTEND_ERR_REJECTED;
    }
    nvmtl_native_frontend_config_t fcfg;
    nvmtl_native_frontend_config_init(&fcfg);
    fcfg.device = h->dev;
    fcfg.transport_submit = harness_transport;
    fcfg.transport_ctx = h;
    fcfg.observer_ctx = h;
    fcfg.on_terminal = harness_on_terminal;
    fcfg.on_sync_completion = harness_on_sync;
    fcfg.on_resource_reclaimed = harness_on_reclaim;
    fcfg.on_queue_progress = harness_on_qp;
    fcfg.on_3f_completion = harness_on_3f;
    int rc = nvmtl_native_frontend_create(&fcfg, &h->fe, err, err_len);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) {
        nvmtl_native_device_destroy(h->dev);
        nvmtl_native_mock_cleanup(&h->mock);
        free(h);
        return rc;
    }
    *out = h;
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

int item338_harness_close(item338_harness *h)
{
    if (!h) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    int rc = (int)NVMTL_NATIVE_FRONTEND_OK;
    if (h->fe) {
        rc = nvmtl_native_frontend_destroy(h->fe);
        if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
        h->fe = NULL;
    }
    if (h->dev) {
        (void)nvmtl_native_device_destroy(h->dev);
        h->dev = NULL;
    }
    nvmtl_native_mock_cleanup(&h->mock);
    free(h);
    return (int)NVMTL_NATIVE_FRONTEND_OK;
}

void *item338_harness_adapter(item338_harness *h)
{
    return h ? (void *)h->fe : NULL;
}

int item338_harness_probe_missing_backend(char *err, size_t err_len)
{
    nvmtl_native_frontend_config_t cfg;
    nvmtl_native_frontend_config_init(&cfg);
    struct nvmtl_native_frontend *fe = NULL;
    int rc1 = nvmtl_native_frontend_create(&cfg, &fe, err, err_len);
    if (rc1 == (int)NVMTL_NATIVE_FRONTEND_OK) {
        (void)nvmtl_native_frontend_destroy(fe);
        return (int)NVMTL_NATIVE_FRONTEND_ERR_REJECTED;
    }
    item338_harness *h = (item338_harness *)calloc(1u, sizeof(*h));
    if (!h) return rc1;
    nvmtl_native_mock_init(&h->mock);
    nvmtl_native_device_config dcfg;
    nvmtl_native_device_config_init(&dcfg, nvmtl_native_mock_ops(&h->mock));
    if (nvmtl_native_device_create(&dcfg, &h->dev) != NVMTL_NATIVE_OK) {
        nvmtl_native_mock_cleanup(&h->mock);
        free(h);
        return rc1;
    }
    nvmtl_native_frontend_config_init(&cfg);
    cfg.device = h->dev;
    cfg.transport_submit = NULL;
    fe = NULL;
    int rc2 = nvmtl_native_frontend_create(&cfg, &fe, err, err_len);
    if (rc2 == (int)NVMTL_NATIVE_FRONTEND_OK) {
        (void)nvmtl_native_frontend_destroy(fe);
        rc2 = (int)NVMTL_NATIVE_FRONTEND_ERR_REJECTED;
    }
    nvmtl_native_device_destroy(h->dev);
    nvmtl_native_mock_cleanup(&h->mock);
    free(h);
    return (rc1 == (int)NVMTL_NATIVE_FRONTEND_ERR_MISSING_BACKEND &&
            rc2 == (int)NVMTL_NATIVE_FRONTEND_ERR_MISSING_BACKEND)
               ? (int)NVMTL_NATIVE_FRONTEND_OK
               : (int)NVMTL_NATIVE_FRONTEND_ERR_REJECTED;
}

int item338_harness_set_refuse_next(item338_harness *h, int count)
{
    if (!h) return -1;
    h->refuse_next = count;
    return 0;
}

int item338_harness_set_refuse_all(item338_harness *h, int refuse_all)
{
    if (!h) return -1;
    h->refuse_all = refuse_all;
    return 0;
}

int item338_harness_set_backend_seqno(item338_harness *h, uint64_t backend_seqno)
{
    if (!h) return -1;
    h->backend_seqno = backend_seqno;
    return 0;
}

int item338_harness_set_reentry_probe(item338_harness *h, int enabled)
{
    if (!h) return -1;
    h->reentry_probe = enabled;
    return 0;
}

int item338_harness_counters_get(item338_harness *h, item338_harness_counters *out)
{
    if (!h || !out) return -1;
    *out = h->counters;
    return 0;
}

int item338_harness_terminal_count(item338_harness *h)
{
    return h ? h->counters.terminal_events : -1;
}

int item338_harness_terminal_get(item338_harness *h, int index, item338_terminal_record *out)
{
    if (!h || !out || index < 0 || index >= h->counters.terminal_events ||
        index >= ITEM338_MAX_RECORDS)
        return -1;
    *out = h->terminals[index];
    return 0;
}

int item338_harness_sync_count(item338_harness *h)
{
    return h ? h->counters.sync_events : -1;
}

int item338_harness_sync_get(item338_harness *h, int index, item338_sync_record *out)
{
    if (!h || !out || index < 0 || index >= h->counters.sync_events ||
        index >= ITEM338_MAX_RECORDS)
        return -1;
    *out = h->syncs[index];
    return 0;
}

int item338_harness_reclaim_count(item338_harness *h)
{
    return h ? h->counters.reclaim_events : -1;
}

int item338_harness_reclaim_get(item338_harness *h, int index, item338_reclaim_record *out)
{
    if (!h || !out || index < 0 || index >= h->counters.reclaim_events ||
        index >= ITEM338_MAX_RECORDS)
        return -1;
    *out = h->reclaims[index];
    return 0;
}

int item338_harness_qp_count(item338_harness *h)
{
    return h ? h->counters.qp_events : -1;
}

int item338_harness_qp_get(item338_harness *h, int index, item338_qp_record *out)
{
    if (!h || !out || index < 0 || index >= h->counters.qp_events ||
        index >= ITEM338_MAX_RECORDS)
        return -1;
    *out = h->qps[index];
    return 0;
}

int item338_harness_event_success(item338_harness *h, uint64_t q, uint64_t seq,
                                  uint64_t backend_seqno)
{
    return h && h->fe
        ? nvmtl_native_frontend_event_success(h->fe, q, seq, backend_seqno)
        : (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
}

int item338_harness_event_failure(item338_harness *h, uint64_t q, uint64_t seq,
                                  uint64_t backend_seqno, int32_t reason)
{
    return h && h->fe
        ? nvmtl_native_frontend_event_failure(h->fe, q, seq, backend_seqno,
                                              (nullarc_native_reason)reason)
        : (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
}

int item338_harness_event_timeout(item338_harness *h, uint64_t q, uint64_t seq)
{
    return h && h->fe ? nvmtl_native_frontend_event_timeout(h->fe, q, seq)
                      : (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
}

int item338_harness_event_device_lost(item338_harness *h)
{
    return h && h->fe ? nvmtl_native_frontend_event_device_lost(h->fe)
                      : (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
}

int item338_harness_terminate_submission(item338_harness *h, uint64_t q, uint64_t seq,
                                         int32_t reason)
{
    return h && h->fe
        ? nvmtl_native_frontend_terminate_submission(h->fe, q, seq,
                                                     (nullarc_native_reason)reason)
        : (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
}

int item338_harness_terminate_queue(item338_harness *h, uint64_t q, int32_t reason)
{
    return h && h->fe
        ? nvmtl_native_frontend_terminate_queue(h->fe, q, (nullarc_native_reason)reason)
        : (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
}

int item338_harness_terminate_all(item338_harness *h, int32_t reason)
{
    return h && h->fe
        ? nvmtl_native_frontend_terminate_all(h->fe, (nullarc_native_reason)reason)
        : (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
}

int item338_harness_frontend_stats(item338_harness *h, item338_frontend_stats *out)
{
    if (!h || !h->fe || !out) return -1;
    nvmtl_native_frontend_stats_t s;
    memset(&s, 0, sizeof s);
    int rc = nvmtl_native_frontend_get_stats(h->fe, &s);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
    out->commits_accepted = s.commits_accepted;
    out->commits_rejected = s.commits_rejected;
    out->stale_handles = s.stale_handles;
    out->missing_backend_rejections = s.missing_backend_rejections;
    out->terminal_events = s.terminal_events;
    out->duplicate_terminal_events = s.duplicate_terminal_events;
    out->plan_destroys = s.plan_destroys;
    out->plan_destroy_errors = s.plan_destroy_errors;
    out->resources_created = s.resources_created;
    out->resource_release_errors = s.resource_release_errors;
    out->reuses_generation_bumps = s.reuses_generation_bumps;
    out->notifications_dispatched = s.notifications_dispatched;
    out->notifications_while_locked = s.notifications_while_locked;
    out->observer_reentry_calls = s.observer_reentry_calls;
    out->max_cmdbuf_entries_used = s.max_cmdbuf_entries_used;
    out->notes_overflow = s.notes_overflow;
    return 0;
}

int item338_harness_integration_stats(item338_harness *h, item338_integration_stats *out)
{
    if (!h || !h->fe || !out) return -1;
    nullarc_native_integration_stats_t s;
    memset(&s, 0, sizeof s);
    int rc = nvmtl_native_frontend_integration_stats(h->fe, &s);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
    out->three_e_max_depth = s.three_e_max_depth;
    out->three_e_reentry_rejections = s.three_e_reentry_rejections;
    out->plan_objects_created = s.plan_objects_created;
    out->plan_objects_destroyed = s.plan_objects_destroyed;
    out->queue_objects_created = s.queue_objects_created;
    out->queue_objects_destroyed = s.queue_objects_destroyed;
    out->plan_ops_retain_calls = s.plan_ops_retain_calls;
    out->plan_ops_release_calls = s.plan_ops_release_calls;
    out->resource_ops_retain_calls = s.resource_ops_retain_calls;
    out->resource_ops_release_calls = s.resource_ops_release_calls;
    out->sync_terminal_success = s.sync_terminal_success;
    out->sync_terminal_unsubmitted = s.sync_terminal_unsubmitted;
    out->sync_terminal_terminated = s.sync_terminal_terminated;
    out->sync_terminal_device_lost = s.sync_terminal_device_lost;
    out->sync_duplicate_events = s.sync_duplicate_events;
    out->sync_timeouts = s.sync_timeouts;
    out->sync_timed_out_resolved = s.sync_timed_out_resolved;
    out->sync_out_of_order_held = s.sync_out_of_order_held;
    out->sync_on_complete_calls = s.sync_on_complete_calls;
    out->sync_on_fence_calls = s.sync_on_fence_calls;
    out->d3_queue_complete_ok = s.d3_queue_complete_ok;
    out->d3_queue_complete_rejected = s.d3_queue_complete_rejected;
    out->d3_terminal_notifications = s.d3_terminal_notifications;
    out->d3_device_latch_lost = s.d3_device_latch_lost;
    out->transport_submits = s.transport_submits;
    out->transport_accepts = s.transport_accepts;
    out->transport_refusals = s.transport_refusals;
    out->fatal_errors = s.fatal_errors;
    out->active_plans = s.active_plans;
    out->active_queues = s.active_queues;
    return 0;
}

int item338_harness_resource_stats(item338_harness *h, item338_resource_stats *out)
{
    if (!h || !h->fe || !out) return -1;
    nullarc_native_res_stats s;
    memset(&s, 0, sizeof s);
    int rc = nvmtl_native_frontend_resource_stats(h->fe, &s);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
    out->buffers_created = s.buffers_created;
    out->textures_created = s.textures_created;
    out->buffers_reclaimed = s.buffers_reclaimed;
    out->textures_reclaimed = s.textures_reclaimed;
    out->submissions_acquired = s.submissions_acquired;
    out->submission_bindings_acquired = s.submission_bindings_acquired;
    out->submission_bindings_retired = s.submission_bindings_retired;
    out->completion_notifications = s.completion_notifications;
    out->completion_duplicates = s.completion_duplicates;
    out->reclaim_notifications = s.reclaim_notifications;
    out->pins_ok = s.pins_ok;
    out->pins_failed = s.pins_failed;
    out->unpins_ok = s.unpins_ok;
    out->unpins_failed = s.unpins_failed;
    out->active_resources = s.active_resources;
    out->active_leases = s.active_leases;
    out->active_usages = s.active_usages;
    out->active_heaps = s.active_heaps;
    return 0;
}

int item338_harness_fence_info(item338_harness *h, uint64_t q, uint64_t seq,
                               item338_fence_info *out)
{
    if (!h || !h->fe || !out) return -1;
    nullarc_native_fence_info fi;
    memset(&fi, 0, sizeof fi);
    int rc = nvmtl_native_frontend_sync_fence_info(h->fe, q, seq, &fi);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
    out->state = (int32_t)fi.state;
    out->submission_state = (int32_t)fi.submission_state;
    out->reason = (int32_t)fi.reason;
    out->timed_out_before_resolution = fi.timed_out_before_resolution;
    out->queue_id = fi.queue_id;
    out->seq = fi.seq;
    out->backend_seqno = fi.backend_seqno;
    out->plan_handle = fi.plan_handle;
    return 0;
}

int item338_harness_submission_info(item338_harness *h, uint64_t q, uint64_t seq,
                                    item338_submission_info *out)
{
    if (!h || !h->fe || !out) return -1;
    nullarc_native_integration_submission_info_t si;
    memset(&si, 0, sizeof si);
    int rc = nvmtl_native_frontend_submission_info(h->fe, q, seq, &si);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
    out->sync_state = (int32_t)si.sync_state;
    out->sync_reason = (int32_t)si.sync_reason;
    out->d3_status = (int32_t)si.d3_status;
    out->timed_out_before_resolution = si.timed_out_before_resolution;
    out->terminal_delivered_to_3d = si.terminal_delivered_to_3d;
    return 0;
}

int item338_harness_cmdbuf_info(item338_harness *h, uint64_t handle,
                                item338_cmdbuf_info *out)
{
    if (!h || !h->fe || !out) return -1;
    nvmtl_native_frontend_cmdbuf_info_t ci;
    memset(&ci, 0, sizeof ci);
    int rc = nvmtl_native_frontend_cmdbuf_info(h->fe, handle, &ci);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
    out->state = (int32_t)ci.state;
    out->pending = ci.pending;
    out->terminal = ci.terminal;
    out->plan_destroyed = ci.plan_destroyed;
    out->queue_id = ci.queue_id;
    out->seq = ci.seq;
    out->backend_seqno = ci.backend_seqno;
    out->plan = ci.plan;
    out->plan_digest = ci.plan_digest;
    out->pass_count = ci.pass_count;
    out->op_count = ci.op_count;
    out->compute_passes = ci.compute_passes;
    out->render_passes = ci.render_passes;
    out->resource_count = ci.resource_count;
    for (uint32_t i = 0u; i < ci.resource_count && i < 32u; i++)
        out->resources[i] = ci.resources[i];
    return 0;
}

int item338_harness_cmdbuf_destroy(item338_harness *h, uint64_t handle)
{
    if (!h || !h->fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    return nvmtl_native_frontend_cmdbuf_destroy(h->fe, handle);
}

int item338_harness_plan_validate(item338_harness *h, uint64_t handle,
                                  char *err, size_t err_len)
{
    if (!h || !h->fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    return nvmtl_native_frontend_plan_validate(h->fe, handle, err, err_len);
}

int item338_harness_queue_info(item338_harness *h, uint64_t handle,
                               item338_queue_info *out)
{
    if (!h || !h->fe || !out) return -1;
    nvmtl_n3d_queue_info_t qi;
    memset(&qi, 0, sizeof qi);
    int rc = nvmtl_native_frontend_queue_info(h->fe, handle, &qi);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
    out->queue_id = qi.queue_id;
    out->queue_kind = (int32_t)qi.queue_kind;
    out->max_in_flight = qi.max_in_flight;
    out->in_flight = qi.in_flight;
    out->last_submitted_seq = qi.last_submitted_seq;
    out->last_completed_seq = qi.last_completed_seq;
    out->submitted_count = qi.submitted_count;
    out->completed_count = qi.completed_count;
    out->failed_count = qi.failed_count;
    return 0;
}

int item338_harness_queue_destroy(item338_harness *h, uint64_t handle)
{
    if (!h || !h->fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    return nvmtl_native_frontend_queue_destroy(h->fe, handle);
}

int item338_harness_queue_lookup(item338_harness *h, uint64_t token, uint64_t *out_handle)
{
    if (!h || !h->fe || !out_handle) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    return nvmtl_native_frontend_queue_lookup(h->fe, token, out_handle);
}

int item338_harness_queue_register(item338_harness *h, uint64_t token,
                                   uint64_t *out_handle)
{
    if (!h || !h->fe || !out_handle) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    return nvmtl_native_frontend_queue_register(h->fe, token, NVMTL_NATIVE_QUEUE_GFX,
                                                0u, out_handle);
}

int item338_harness_set_terminal_listener_hook(item338_harness *h, int enable_bridge)
{
    if (!h) return -1;
    nvmtl_native_frontend_objc_bind(enable_bridge ? h->fe : NULL);
    return 0;
}

int item338_harness_adapter_destroy_expect_busy(item338_harness *h)
{
    if (!h || !h->fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    int rc = nvmtl_native_frontend_destroy(h->fe);
    if (rc == (int)NVMTL_NATIVE_FRONTEND_OK) h->fe = NULL;
    return rc;
}

int item338_harness_device_lost_status(item338_harness *h)
{
    if (!h || !h->fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    nvmtl_n3d_status_t st = NVMTL_N3D_OK;
    int rc = nvmtl_native_frontend_device_lost_status(h->fe, &st);
    if (rc != (int)NVMTL_NATIVE_FRONTEND_OK) return rc;
    return (int)st;
}
