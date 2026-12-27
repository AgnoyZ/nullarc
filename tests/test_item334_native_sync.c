/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * Item 334 offline C tests for the 3G native sync tracker and G2 adapter.
 * All events are injected on the CPU; no ioctl, GPU command, Metal/Vulkan
 * object or live driver call is made.
 */
#include "nullarc_native_sync.h"
#include "nullarc_native_sync_g2.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAX_EVENTS 1024
#define ORDER_CAP  512
#define EVERTS_CAP 128

static int g_checks;
static int g_failures;

static void check_impl(int ok, const char *expr, int line)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL line %d: %s\n", line, expr);
    }
}

#define CHECK(cond) check_impl((cond) ? 1 : 0, #cond, __LINE__)

typedef struct {
    nullarc_native_resource_handle handle;
    nullarc_native_retirement info;
} res_event;

typedef struct {
    nullarc_native_plan_handle plan;
    nullarc_native_retirement info;
} plan_event;

typedef struct {
    int completion_count;
    nullarc_native_completion_event completion[EVERTS_CAP];
    int fence_count;
    nullarc_native_fence_info fence[EVERTS_CAP];
    int resource_count;
    unsigned long resource_overflow;
    res_event resource[EVERTS_CAP];
    int plan_count;
    plan_event plan[EVERTS_CAP];
    int queue_progress_count;
    nullarc_native_queue_progress queue_progress[EVERTS_CAP];
    unsigned validate_resource_calls;
    nullarc_native_resource_handle reject_resource;
    unsigned validate_plan_calls;
    nullarc_native_plan_handle reject_plan;
    char order[ORDER_CAP];
    int order_len;
} test_state;

static void ts_order(test_state *s, char c)
{
    if (s->order_len < ORDER_CAP - 1) {
        s->order[s->order_len++] = c;
        s->order[s->order_len] = '\0';
    }
}

static void ts_clear_order(test_state *s)
{
    s->order_len = 0;
    s->order[0] = '\0';
}

static void ts_reset_counts(test_state *s)
{
    int *counts[] = { &s->completion_count, &s->fence_count, &s->resource_count,
                      &s->plan_count, &s->queue_progress_count };
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) *counts[i] = 0;
    ts_clear_order(s);
}

static int ts_validate_resource_impl(void *ctx, nullarc_native_resource_handle h)
{
    test_state *s = (test_state *)ctx;
    s->validate_resource_calls++;
    return h == s->reject_resource ? 1 : 0;
}

static int ts_validate_plan_impl(void *ctx, nullarc_native_plan_handle p)
{
    test_state *s = (test_state *)ctx;
    s->validate_plan_calls++;
    return p == s->reject_plan ? 1 : 0;
}

static void ts_resource_retire(void *ctx, nullarc_native_resource_handle h,
                               const nullarc_native_retirement *info)
{
    test_state *s = (test_state *)ctx;
    if (s->resource_count < EVERTS_CAP) {
        res_event *e = &s->resource[s->resource_count];
        e->handle = h;
        e->info = *info;
    } else {
        s->resource_overflow++;
    }
    s->resource_count++;
    ts_order(s, 'r');
}

static void ts_plan_retire(void *ctx, nullarc_native_plan_handle p,
                           const nullarc_native_retirement *info)
{
    test_state *s = (test_state *)ctx;
    if (s->plan_count < EVERTS_CAP) {
        plan_event *e = &s->plan[s->plan_count];
        e->plan = p;
        e->info = *info;
    }
    s->plan_count++;
    ts_order(s, 'p');
}

static void ts_fence_cb(void *user, const nullarc_native_fence_info *info)
{
    test_state *s = (test_state *)user;
    if (s->fence_count < EVERTS_CAP) s->fence[s->fence_count] = *info;
    s->fence_count++;
    ts_order(s, 'f');
}

static void ts_completion_cb(void *user, const nullarc_native_completion_event *ev)
{
    test_state *s = (test_state *)user;
    if (s->completion_count < EVERTS_CAP) s->completion[s->completion_count] = *ev;
    s->completion_count++;
    ts_order(s, 'c');
}

static void ts_queue_progress_cb(void *ctx, const nullarc_native_queue_progress *p)
{
    test_state *s = (test_state *)ctx;
    if (s->queue_progress_count < EVERTS_CAP) s->queue_progress[s->queue_progress_count] = *p;
    s->queue_progress_count++;
    ts_order(s, 'q');
}

static nullarc_native_sync_config make_config(test_state *st, nullarc_native_sync_ops *ops)
{
    nullarc_native_sync_config cfg;
    nullarc_native_sync_config_init(&cfg);
    memset(ops, 0, sizeof(*ops));
    ops->ctx = st;
    ops->validate_resource = ts_validate_resource_impl;
    ops->resource_retire = ts_resource_retire;
    ops->validate_plan = ts_validate_plan_impl;
    ops->plan_retire = ts_plan_retire;
    ops->queue_progress = ts_queue_progress_cb;
    cfg.ops = *ops;
    return cfg;
}

static nullarc_native_submit_desc make_desc(uint64_t queue_id,
                                            const nullarc_native_resource_handle *res,
                                            uint32_t nres, uint64_t plan,
                                            test_state *st)
{
    nullarc_native_submit_desc d;
    nullarc_native_submit_desc_init(&d);
    d.queue_id = queue_id;
    d.plan_handle = plan;
    d.resources = res;
    d.resource_count = nres;
    d.on_complete = ts_completion_cb;
    d.complete_user = st;
    d.on_fence = ts_fence_cb;
    d.fence_user = st;
    return d;
}

static int begin_commit(nullarc_native_sync *sync, const nullarc_native_submit_desc *d,
                        uint64_t backend_seqno, nullarc_native_submission_id *id)
{
    if (nullarc_native_sync_submit_begin(sync, d, id) != NULLARC_NATIVE_SYNC_OK) return 0;
    if (nullarc_native_sync_submit_commit(sync, *id, backend_seqno) != NULLARC_NATIVE_SYNC_OK)
        return 0;
    return 1;
}

/* ---- core tests --------------------------------------------------------------- */

static void test_handles_and_config(void)
{
    const nullarc_native_resource_handle h = nullarc_native_resource_handle_make(3u, 7u);
    CHECK(h != 0);
    CHECK(nullarc_native_resource_handle_index(h) == 3u);
    CHECK(nullarc_native_resource_handle_generation(h) == 7u);
    CHECK(nullarc_native_resource_handle_is_valid(h));
    CHECK(nullarc_native_resource_handle_make(1u, 0u) == 0);
    CHECK(!nullarc_native_resource_handle_is_valid(0));
    CHECK(!nullarc_native_resource_handle_is_valid(5u));
    CHECK(nullarc_native_resource_handle_is_valid(nullarc_native_resource_handle_make(0u, 1u)));
    CHECK(nullarc_native_sync_abi_version() == 1u);
    CHECK(strcmp(nullarc_native_sync_state_name(NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN),
                 "in-flight-unknown") == 0);
    CHECK(strcmp(nullarc_native_sync_reason_name(NULLARC_NATIVE_REASON_DEVICE_LOST),
                 "device-lost") == 0);
    CHECK(strcmp(nullarc_native_sync_fence_state_name(NULLARC_NATIVE_FENCE_SIGNALED),
                 "signaled") == 0);
    CHECK(strcmp(nullarc_native_sync_status_name(NULLARC_NATIVE_SYNC_DUPLICATE),
                 "duplicate") == 0);
    CHECK(nullarc_native_sync_state_is_terminal(NULLARC_NATIVE_SUBMISSION_SUCCESS));
    CHECK(nullarc_native_sync_state_is_terminal(NULLARC_NATIVE_SUBMISSION_UNSUBMITTED));
    CHECK(nullarc_native_sync_state_is_terminal(NULLARC_NATIVE_SUBMISSION_TERMINATED));
    CHECK(!nullarc_native_sync_state_is_terminal(NULLARC_NATIVE_SUBMISSION_PENDING));
    CHECK(!nullarc_native_sync_state_is_terminal(NULLARC_NATIVE_SUBMISSION_IN_FLIGHT));
    CHECK(!nullarc_native_sync_state_is_terminal(NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN));

    nullarc_native_sync_config cfg;
    nullarc_native_sync_config_init(&cfg);
    CHECK(cfg.abi_version == 1u);
    CHECK(cfg.struct_size == sizeof(cfg));
    CHECK(cfg.max_submissions == NULLARC_NATIVE_SYNC_DEFAULT_MAX_SUBMISSIONS);
    CHECK(cfg.max_resources_per_submission == NULLARC_NATIVE_SYNC_DEFAULT_MAX_RESOURCES);
    CHECK(cfg.max_queues == NULLARC_NATIVE_SYNC_DEFAULT_MAX_QUEUES);

    nullarc_native_sync *fallback = nullarc_native_sync_create(NULL);
    CHECK(fallback != NULL);
    CHECK(nullarc_native_sync_destroy(fallback) == 0);
    CHECK(nullarc_native_sync_destroy(NULL) == 0);

    nullarc_native_sync_config bad = cfg;
    bad.abi_version = 2u;
    CHECK(nullarc_native_sync_create(&bad) == NULL);
    bad = cfg;
    bad.struct_size -= 4u;
    CHECK(nullarc_native_sync_create(&bad) == NULL);
    bad = cfg;
    bad.flags = 1u;
    CHECK(nullarc_native_sync_create(&bad) == NULL);
    bad = cfg;
    bad.ops.reserved[2] = 1u;
    CHECK(nullarc_native_sync_create(&bad) == NULL);
    bad = cfg;
    bad.max_submissions = NULLARC_NATIVE_SYNC_MAX_SUBMISSIONS + 1u;
    CHECK(nullarc_native_sync_create(&bad) == NULL);
    bad = cfg;
    bad.max_resources_per_submission = NULLARC_NATIVE_SYNC_MAX_RESOURCES + 1u;
    CHECK(nullarc_native_sync_create(&bad) == NULL);
    bad = cfg;
    bad.max_queues = NULLARC_NATIVE_SYNC_MAX_QUEUES + 1u;
    CHECK(nullarc_native_sync_create(&bad) == NULL);
}

static void test_success_and_duplicates(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    const nullarc_native_resource_handle res[2] = {
        nullarc_native_resource_handle_make(1u, 1u),
        nullarc_native_resource_handle_make(2u, 1u),
    };
    nullarc_native_submit_desc desc = make_desc(11u, res, 2u, 0x901u, &st);
    nullarc_native_submission_id id;

    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_OK);
    CHECK(id.queue_id == 11u && id.seq == 1u);
    CHECK(st.completion_count == 0 && st.resource_count == 0 && st.plan_count == 0);
    CHECK(st.fence_count == 0 && st.queue_progress_count == 0);

    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.abi_version == 1u && si.struct_size == sizeof(si));
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_PENDING);
    CHECK(si.reason == NULLARC_NATIVE_REASON_NONE);
    CHECK(si.resource_count == 2u);
    CHECK(si.plan_handle == 0x901u);
    CHECK(si.backend_seqno == 0u);

    nullarc_native_fence_info fi;
    CHECK(nullarc_native_sync_fence_query(sync, id, &fi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(fi.state == NULLARC_NATIVE_FENCE_PENDING);

    nullarc_native_queue_info qi;
    CHECK(nullarc_native_sync_queue_query(sync, 11u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.next_seq == 2u && qi.resolved_through_seq == 0u && qi.active_count == 1u);
    CHECK(qi.created_total == 1u && qi.submitted_total == 0u && qi.resolved_total == 0u);
    CHECK(qi.all_success == 1u);

    CHECK(nullarc_native_sync_event_success(sync, id, 4242u) == NULLARC_NATIVE_SYNC_ERR_STATE);
    CHECK(nullarc_native_sync_event_timeout(sync, id) == NULLARC_NATIVE_SYNC_ERR_STATE);
    CHECK(st.completion_count == 0 && st.resource_count == 0);

    CHECK(nullarc_native_sync_submit_commit(sync, id, 4242u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_IN_FLIGHT && si.backend_seqno == 4242u);
    CHECK(nullarc_native_sync_queue_query(sync, 11u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.submitted_total == 1u && qi.active_count == 1u);

    CHECK(nullarc_native_sync_event_success(sync, id, 9999u) == NULLARC_NATIVE_SYNC_ERR_SEQ);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_IN_FLIGHT);
    nullarc_native_sync_stats stats;
    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.seq_mismatch_rejections == 1u);
    CHECK(stats.completion_notifications == 0u);

    CHECK(nullarc_native_sync_event_success(sync, id, 4242u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(si.reason == NULLARC_NATIVE_REASON_NONE);
    CHECK(si.backend_seqno == 4242u);
    CHECK(si.timed_out_before_resolution == 0u);

    CHECK(st.resource_count == 2 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.completion_count == 1 && st.queue_progress_count == 1);
    CHECK(strcmp(st.order, "rrpfcq") == 0);
    CHECK(st.resource[0].handle == res[0] && st.resource[1].handle == res[1]);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(st.resource[0].info.reason == NULLARC_NATIVE_REASON_NONE);
    CHECK(st.resource[0].info.queue_id == 11u && st.resource[0].info.seq == 1u);
    CHECK(st.resource[0].info.backend_seqno == 4242u);
    CHECK(st.plan[0].plan == 0x901u);
    CHECK(st.plan[0].info.resource == 0u);
    CHECK(st.plan[0].info.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_SIGNALED);
    CHECK(st.fence[0].submission_state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(st.completion[0].state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(st.completion[0].resource_count == 2u);
    CHECK(st.queue_progress[0].queue_id == 11u);
    CHECK(st.queue_progress[0].resolved_through_seq == 1u);
    CHECK(st.queue_progress[0].all_success == 1u);
    CHECK(st.queue_progress[0].active_count == 0u);

    CHECK(nullarc_native_sync_fence_query(sync, id, &fi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(fi.state == NULLARC_NATIVE_FENCE_SIGNALED);
    CHECK(nullarc_native_sync_queue_query(sync, 11u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.resolved_through_seq == 1u && qi.resolved_total == 1u && qi.active_count == 0u);
    CHECK(qi.all_success == 1u);

    /* Duplicate/late terminal events are ignored and never re-fire callbacks. */
    CHECK(nullarc_native_sync_event_success(sync, id, 4242u) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_event_failure(sync, id, 4242u,
                                            NULLARC_NATIVE_REASON_GPU_ERROR) ==
          NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_event_timeout(sync, id) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_submit_refuse(sync, id) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_terminate_submission(sync, id,
                                                   NULLARC_NATIVE_REASON_ABORTED) ==
          NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_submit_commit(sync, id, 4242u) == NULLARC_NATIVE_SYNC_ERR_STATE);
    CHECK(st.resource_count == 2 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.completion_count == 1 && st.queue_progress_count == 1);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);

    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.submissions_created == 1u);
    CHECK(stats.submissions_submitted == 1u);
    CHECK(stats.submissions_success == 1u);
    CHECK(stats.submissions_terminated == 0u);
    CHECK(stats.duplicate_completions == 5u);
    CHECK(stats.resource_retire_notifications == 2u);
    CHECK(stats.plan_retire_notifications == 1u);
    CHECK(stats.fence_notifications == 1u);
    CHECK(stats.completion_notifications == 1u);
    CHECK(stats.queue_progress_notifications == 1u);

    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_unsubmitted(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(7u, 3u);
    nullarc_native_submit_desc desc = make_desc(21u, &res, 1u, 0xA2u, &st);
    nullarc_native_submission_id id;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submit_refuse(sync, id) == NULLARC_NATIVE_SYNC_OK);

    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    CHECK(si.backend_seqno == 0u);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.completion_count == 1 && st.queue_progress_count == 1);
    CHECK(strcmp(st.order, "rpfcq") == 0);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(st.resource[0].info.reason == NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_UNSUBMITTED);
    CHECK(st.fence[0].submission_state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(st.completion[0].state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(st.completion[0].reason == NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    CHECK(st.queue_progress[0].resolved_through_seq == 1u);
    CHECK(st.queue_progress[0].all_success == 0u);
    CHECK(st.queue_progress[0].active_count == 0u);

    nullarc_native_queue_info qi;
    CHECK(nullarc_native_sync_queue_query(sync, 21u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.created_total == 1u && qi.submitted_total == 0u && qi.resolved_total == 1u);
    CHECK(qi.all_success == 0u && qi.active_count == 0u);

    CHECK(nullarc_native_sync_submit_refuse(sync, id) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_event_success(sync, id, 1u) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_event_failure(sync, id, 1u,
                                            NULLARC_NATIVE_REASON_GPU_ERROR) ==
          NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_submit_commit(sync, id, 1u) == NULLARC_NATIVE_SYNC_ERR_STATE);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.completion_count == 1 && st.queue_progress_count == 1);

    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_out_of_order(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    const nullarc_native_resource_handle r[3] = {
        nullarc_native_resource_handle_make(10u, 1u),
        nullarc_native_resource_handle_make(11u, 1u),
        nullarc_native_resource_handle_make(12u, 1u),
    };
    nullarc_native_submit_desc desc = make_desc(31u, r, 1u, 0u, &st);
    nullarc_native_submission_id ids[3];
    for (uint32_t i = 0; i < 3u; i++) {
        desc.resources = &r[i];
        CHECK(begin_commit(sync, &desc, 200u + i, &ids[i]));
        CHECK(ids[i].queue_id == 31u && ids[i].seq == i + 1u);
    }

    CHECK(nullarc_native_sync_event_success(sync, ids[2], 202u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.completion_count == 1 && st.resource_count == 1 && st.fence_count == 1);
    CHECK(st.completion[0].seq == 3u);
    CHECK(st.queue_progress_count == 0);
    nullarc_native_queue_info qi;
    CHECK(nullarc_native_sync_queue_query(sync, 31u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.resolved_through_seq == 0u && qi.active_count == 2u);

    CHECK(nullarc_native_sync_event_success(sync, ids[0], 200u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.completion_count == 2 && st.completion[1].seq == 1u);
    CHECK(st.queue_progress_count == 1);
    CHECK(st.queue_progress[0].resolved_through_seq == 1u);
    CHECK(st.queue_progress[0].all_success == 1u);
    CHECK(st.queue_progress[0].active_count == 1u);
    CHECK(nullarc_native_sync_queue_query(sync, 31u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.resolved_through_seq == 1u && qi.active_count == 1u);

    CHECK(nullarc_native_sync_event_success(sync, ids[1], 201u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.completion_count == 3 && st.completion[2].seq == 2u);
    CHECK(st.resource_count == 3 && st.fence_count == 3);
    CHECK(st.queue_progress_count == 2);
    CHECK(st.queue_progress[1].resolved_through_seq == 3u);
    CHECK(st.queue_progress[1].all_success == 1u);
    CHECK(st.queue_progress[1].active_count == 0u);
    CHECK(nullarc_native_sync_queue_query(sync, 31u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.next_seq == 4u && qi.resolved_through_seq == 3u && qi.resolved_total == 3u);
    CHECK(qi.all_success == 1u);

    /* Out-of-order failure advances the contiguous resolved watermark but marks it not all-success. */
    ts_reset_counts(&st);
    nullarc_native_submit_desc d2 = make_desc(32u, NULL, 0u, 0u, &st);
    nullarc_native_submission_id q32[3];
    for (uint32_t i = 0; i < 3u; i++) CHECK(begin_commit(sync, &d2, 300u + i, &q32[i]));
    CHECK(nullarc_native_sync_event_success(sync, q32[0], 300u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.queue_progress_count == 1 && st.queue_progress[0].resolved_through_seq == 1u);
    CHECK(st.queue_progress[0].all_success == 1u);
    CHECK(nullarc_native_sync_event_success(sync, q32[2], 302u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.queue_progress_count == 1);
    CHECK(nullarc_native_sync_event_failure(sync, q32[1], 301u,
                                            NULLARC_NATIVE_REASON_GPU_ERROR) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.queue_progress_count == 2);
    CHECK(st.queue_progress[1].resolved_through_seq == 3u);
    CHECK(st.queue_progress[1].all_success == 0u);
    CHECK(st.completion_count == 3);
    CHECK(st.completion[2].seq == 2u && st.completion[2].state ==
          NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(st.completion[2].reason == NULLARC_NATIVE_REASON_GPU_ERROR);

    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_timeout_not_released_early(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(20u, 4u);
    nullarc_native_submit_desc desc = make_desc(41u, &res, 1u, 0xB1u, &st);
    nullarc_native_submission_id id;
    CHECK(begin_commit(sync, &desc, 777u, &id));

    CHECK(nullarc_native_sync_event_timeout(sync, id) == NULLARC_NATIVE_SYNC_OK);
    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN);
    CHECK(si.reason == NULLARC_NATIVE_REASON_TIMEOUT);
    CHECK(si.timed_out_before_resolution == 1u);
    CHECK(!nullarc_native_sync_state_is_terminal(si.state));

    nullarc_native_fence_info fi;
    CHECK(nullarc_native_sync_fence_query(sync, id, &fi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(fi.state == NULLARC_NATIVE_FENCE_IN_FLIGHT_UNKNOWN);
    CHECK(fi.submission_state == NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN);
    CHECK(fi.reason == NULLARC_NATIVE_REASON_TIMEOUT);

    /* Timeout must not release resources, fire callbacks or advance queue progress. */
    CHECK(st.resource_count == 0 && st.plan_count == 0 && st.fence_count == 0);
    CHECK(st.completion_count == 0 && st.queue_progress_count == 0);
    nullarc_native_queue_info qi;
    CHECK(nullarc_native_sync_queue_query(sync, 41u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.resolved_through_seq == 0u && qi.active_count == 1u && qi.all_success == 1u);
    nullarc_native_sync_stats stats;
    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.timeouts == 1u && stats.in_flight_unknown_submissions == 1u);
    CHECK(stats.resource_retire_notifications == 0u);

    CHECK(nullarc_native_sync_event_timeout(sync, id) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(st.resource_count == 0 && st.completion_count == 0);
    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.repeated_timeouts == 1u && stats.resource_retire_notifications == 0u);

    /* Authoritative late completion finally resolves it once. */
    CHECK(nullarc_native_sync_event_success(sync, id, 777u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(si.reason == NULLARC_NATIVE_REASON_NONE);
    CHECK(si.timed_out_before_resolution == 1u);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.completion_count == 1 && st.queue_progress_count == 1);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(st.resource[0].info.reason == NULLARC_NATIVE_REASON_NONE);
    CHECK(st.resource[0].info.timed_out_before_resolution == 1u);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_SIGNALED);
    CHECK(st.fence[0].timed_out_before_resolution == 1u);
    CHECK(st.completion[0].state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(st.completion[0].timed_out_before_resolution == 1u);
    CHECK(st.queue_progress[0].resolved_through_seq == 1u);
    CHECK(st.queue_progress[0].all_success == 1u);

    CHECK(nullarc_native_sync_event_success(sync, id, 777u) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_event_timeout(sync, id) == NULLARC_NATIVE_SYNC_DUPLICATE);

    /* Timeout then terminal failure: resources retire once with timed_out flag. */
    ts_reset_counts(&st);
    CHECK(begin_commit(sync, &desc, 778u, &id));
    CHECK(nullarc_native_sync_event_timeout(sync, id) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_event_failure(sync, id, 778u,
                                            NULLARC_NATIVE_REASON_GPU_ERROR) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.completion_count == 1 && st.queue_progress_count == 1);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(st.resource[0].info.reason == NULLARC_NATIVE_REASON_GPU_ERROR);
    CHECK(st.resource[0].info.timed_out_before_resolution == 1u);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_ERROR);
    CHECK(st.completion[0].reason == NULLARC_NATIVE_REASON_GPU_ERROR);
    CHECK(st.queue_progress[0].resolved_through_seq == 2u);
    CHECK(st.queue_progress[0].all_success == 0u);
    CHECK(nullarc_native_sync_event_success(sync, id, 778u) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(st.resource_count == 1 && st.completion_count == 1);

    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_failure_and_device_lost(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(30u, 2u);
    nullarc_native_submit_desc desc = make_desc(51u, &res, 1u, 0u, &st);
    nullarc_native_submission_id id1, id2;
    CHECK(begin_commit(sync, &desc, 501u, &id1));
    CHECK(nullarc_native_sync_event_failure(sync, id1, 501u,
                                            NULLARC_NATIVE_REASON_NONE) == NULLARC_NATIVE_SYNC_OK);
    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, id1, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_GPU_ERROR); /* NONE normalizes to GPU_ERROR */
    CHECK(st.resource_count == 1 && st.fence_count == 1 && st.completion_count == 1);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(st.resource[0].info.reason == NULLARC_NATIVE_REASON_GPU_ERROR);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_ERROR);
    CHECK(st.completion[0].state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(st.queue_progress_count == 1 && st.queue_progress[0].resolved_through_seq == 1u);
    CHECK(st.queue_progress[0].all_success == 0u);
    CHECK(nullarc_native_sync_event_success(sync, id1, 501u) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(st.resource_count == 1 && st.completion_count == 1);

    ts_reset_counts(&st);
    CHECK(begin_commit(sync, &desc, 502u, &id2));
    CHECK(nullarc_native_sync_event_timeout(sync, id2) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.resource_count == 0 && st.completion_count == 0);
    CHECK(nullarc_native_sync_event_device_lost(sync) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id2, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(si.timed_out_before_resolution == 1u);
    CHECK(st.resource_count == 1 && st.plan_count == 0 && st.fence_count == 1);
    CHECK(st.completion_count == 1 && st.queue_progress_count == 1);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(st.resource[0].info.reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(st.resource[0].info.timed_out_before_resolution == 1u);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_ERROR);
    CHECK(st.fence[0].reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(st.completion[0].reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(st.queue_progress[0].resolved_through_seq == 2u);
    CHECK(st.queue_progress[0].all_success == 0u);
    nullarc_native_sync_stats stats;
    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.device_lost_events == 1u);
    CHECK(nullarc_native_sync_event_success(sync, id2, 502u) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(st.resource_count == 1 && st.completion_count == 1);

    /* Device loss while PENDING: never submitted -> UNSUBMITTED, not TERMINATED. */
    ts_reset_counts(&st);
    nullarc_native_submit_desc d2 = make_desc(52u, &res, 1u, 0u, &st);
    nullarc_native_submission_id pid, iid;
    CHECK(nullarc_native_sync_submit_begin(sync, &d2, &pid) == NULLARC_NATIVE_SYNC_OK);
    CHECK(begin_commit(sync, &d2, 600u, &iid));
    CHECK(nullarc_native_sync_event_device_lost(sync) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, pid, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    CHECK(nullarc_native_sync_submission_query(sync, iid, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(st.resource_count == 2 && st.completion_count == 2);

    CHECK(nullarc_native_sync_event_failure(sync, id1, 501u,
                                            NULLARC_NATIVE_REASON_TIMEOUT) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_termination(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(40u, 1u);
    nullarc_native_submit_desc desc = make_desc(61u, &res, 1u, 0u, &st);

    /* Pending submission terminated directly: never submitted. */
    nullarc_native_submission_id pend;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &pend) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_terminate_submission(sync, pend, NULLARC_NATIVE_REASON_ABORTED) ==
          NULLARC_NATIVE_SYNC_OK);
    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, pend, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_SUBMIT_REFUSED);

    ts_reset_counts(&st);
    nullarc_native_submission_id id1, id2, id3;
    CHECK(begin_commit(sync, &desc, 611u, &id1));
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id2) == NULLARC_NATIVE_SYNC_OK);
    CHECK(begin_commit(sync, &desc, 613u, &id3));
    CHECK(nullarc_native_sync_event_timeout(sync, id3) == NULLARC_NATIVE_SYNC_OK);

    CHECK(nullarc_native_sync_terminate_queue(sync, 61u, NULLARC_NATIVE_REASON_QUEUE_DESTROYED) ==
          NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id1, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_QUEUE_DESTROYED);
    CHECK(nullarc_native_sync_submission_query(sync, id2, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    CHECK(nullarc_native_sync_submission_query(sync, id3, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_QUEUE_DESTROYED);
    CHECK(si.timed_out_before_resolution == 1u);
    CHECK(st.resource_count == 3 && st.fence_count == 3 && st.completion_count == 3);
    CHECK(st.queue_progress_count == 1);
    CHECK(st.queue_progress[0].resolved_through_seq == 4u);
    CHECK(st.queue_progress[0].all_success == 0u);
    CHECK(st.queue_progress[0].active_count == 0u);

    CHECK(nullarc_native_sync_terminate_queue(sync, 61u, NULLARC_NATIVE_REASON_QUEUE_DESTROYED) ==
          NULLARC_NATIVE_SYNC_OK);
    CHECK(st.resource_count == 3 && st.completion_count == 3);
    CHECK(nullarc_native_sync_terminate_queue(sync, 999u, NULLARC_NATIVE_REASON_ABORTED) ==
          NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);
    CHECK(nullarc_native_sync_terminate_queue(sync, 0u, NULLARC_NATIVE_REASON_ABORTED) ==
          NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_terminate_submission(sync, id1, NULLARC_NATIVE_REASON_ABORTED) ==
          NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(nullarc_native_sync_terminate_submission(sync, id1, NULLARC_NATIVE_REASON_TIMEOUT) ==
          NULLARC_NATIVE_SYNC_ERR_ARG);

    /* terminate_submission with NONE normalizes to ABORTED for an in-flight submission. */
    ts_reset_counts(&st);
    nullarc_native_submission_id ab;
    CHECK(begin_commit(sync, &desc, 700u, &ab));
    CHECK(nullarc_native_sync_terminate_submission(sync, ab, NULLARC_NATIVE_REASON_NONE) ==
          NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, ab, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_ABORTED);
    CHECK(st.resource_count == 1 && st.completion_count == 1);

    CHECK(nullarc_native_sync_terminate_all(sync, NULLARC_NATIVE_REASON_ABORTED) ==
          NULLARC_NATIVE_SYNC_OK);
    CHECK(st.resource_count == 1 && st.completion_count == 1);

    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_validation_capacity_errors(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    st.reject_resource = nullarc_native_resource_handle_make(9u, 9u);
    st.reject_plan = 0xBADu;
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    cfg.max_submissions = 2u;
    cfg.max_resources_per_submission = 2u;
    cfg.max_queues = 1u;
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    nullarc_native_submission_id id;
    nullarc_native_submit_desc desc;
    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = 0u;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_ARG);
    desc.queue_id = 71u;
    CHECK(nullarc_native_sync_submit_begin(sync, NULL, &id) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, NULL) == NULLARC_NATIVE_SYNC_ERR_ARG);
    desc.abi_version = 2u;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_ARG);
    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = 71u;
    desc.struct_size -= 8u;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_ARG);
    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = 71u;
    desc.flags = 1u;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_ARG);

    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = 71u;
    desc.resource_count = 3u;
    const nullarc_native_resource_handle r3[3] = {
        nullarc_native_resource_handle_make(1u, 1u),
        nullarc_native_resource_handle_make(2u, 1u),
        nullarc_native_resource_handle_make(3u, 1u),
    };
    desc.resources = r3;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_CAPACITY);

    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = 71u;
    desc.resource_count = 1u;
    desc.resources = NULL;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_ARG);
    const nullarc_native_resource_handle zero_h = 0u;
    desc.resources = &zero_h;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_RESOURCE);
    const nullarc_native_resource_handle nogen_h = 5u;
    desc.resources = &nogen_h;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_RESOURCE);
    const nullarc_native_resource_handle dup_h[2] = {
        nullarc_native_resource_handle_make(4u, 1u),
        nullarc_native_resource_handle_make(4u, 1u),
    };
    desc.resources = dup_h;
    desc.resource_count = 2u;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_RESOURCE);
    const nullarc_native_resource_handle rej_h = st.reject_resource;
    desc.resources = &rej_h;
    desc.resource_count = 1u;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_RESOURCE);
    CHECK(st.validate_resource_calls >= 1u);

    const nullarc_native_resource_handle ok_h = nullarc_native_resource_handle_make(5u, 2u);
    desc.resources = &ok_h;
    desc.plan_handle = 0xBADu;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_ERR_PLAN);
    CHECK(st.validate_plan_calls == 1u);
    nullarc_native_queue_info qi;
    CHECK(nullarc_native_sync_queue_query(sync, 71u, &qi) == NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);

    desc.plan_handle = 0xC0DEu;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_OK);
    CHECK(id.seq == 1u);
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_OK);
    CHECK(id.seq == 2u);
    nullarc_native_submission_id third;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &third) == NULLARC_NATIVE_SYNC_ERR_CAPACITY);
    CHECK(nullarc_native_sync_queue_query(sync, 71u, &qi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(qi.next_seq == 3u && qi.created_total == 2u);
    desc.queue_id = 72u;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &third) == NULLARC_NATIVE_SYNC_ERR_CAPACITY);

    nullarc_native_submission_info si;
    nullarc_native_fence_info fi;
    nullarc_native_sync_stats stats;
    CHECK(nullarc_native_sync_submission_query(sync, (nullarc_native_submission_id){ 71u, 99u }, &si) ==
          NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);
    CHECK(nullarc_native_sync_submission_query(sync, (nullarc_native_submission_id){ 0u, 1u }, &si) ==
          NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_submission_query(sync, (nullarc_native_submission_id){ 71u, 1u }, NULL) ==
          NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_fence_query(sync, (nullarc_native_submission_id){ 71u, 99u }, &fi) ==
          NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);
    CHECK(nullarc_native_sync_fence_query(sync, (nullarc_native_submission_id){ 71u, 1u }, NULL) ==
          NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_queue_query(sync, 0u, &qi) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_queue_query(sync, 71u, NULL) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_get_stats(sync, NULL) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_get_stats(NULL, &stats) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_event_success(sync, (nullarc_native_submission_id){ 71u, 99u }, 1u) ==
          NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);
    CHECK(nullarc_native_sync_event_success(sync, (nullarc_native_submission_id){ 0u, 0u }, 1u) ==
          NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_event_failure(sync, (nullarc_native_submission_id){ 71u, 1u }, 1u,
                                            NULLARC_NATIVE_REASON_TIMEOUT) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_event_timeout(sync, (nullarc_native_submission_id){ 71u, 99u }) ==
          NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);
    CHECK(nullarc_native_sync_terminate_submission(sync, (nullarc_native_submission_id){ 71u, 99u },
                                                   NULLARC_NATIVE_REASON_ABORTED) ==
          NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);
    CHECK(nullarc_native_sync_submit_commit(sync, (nullarc_native_submission_id){ 71u, 99u }, 1u) ==
          NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);
    CHECK(nullarc_native_sync_submit_refuse(sync, (nullarc_native_submission_id){ 71u, 99u }) ==
          NULLARC_NATIVE_SYNC_ERR_NOT_FOUND);

    CHECK(nullarc_native_sync_destroy(sync) == 0);

    /* Resource retirement callback is required whenever resources are attached. */
    test_state st2;
    memset(&st2, 0, sizeof(st2));
    nullarc_native_sync_ops ops2;
    nullarc_native_sync_config cfg2 = make_config(&st2, &ops2);
    ops2.resource_retire = NULL;
    cfg2.ops = ops2;
    nullarc_native_sync *sync2 = nullarc_native_sync_create(&cfg2);
    CHECK(sync2 != NULL);
    nullarc_native_submit_desc d2;
    nullarc_native_submit_desc_init(&d2);
    d2.queue_id = 75u;
    d2.resources = &ok_h;
    d2.resource_count = 1u;
    CHECK(nullarc_native_sync_submit_begin(sync2, &d2, &id) == NULLARC_NATIVE_SYNC_ERR_ARG);
    d2.resource_count = 0u;
    CHECK(nullarc_native_sync_submit_begin(sync2, &d2, &id) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_destroy(sync2) == 0);

    /* Queue table capacity check. */
    test_state st3;
    memset(&st3, 0, sizeof(st3));
    nullarc_native_sync_ops ops3;
    nullarc_native_sync_config cfg3 = make_config(&st3, &ops3);
    cfg3.max_queues = 1u;
    nullarc_native_sync *sync3 = nullarc_native_sync_create(&cfg3);
    CHECK(sync3 != NULL);
    nullarc_native_submit_desc d3;
    nullarc_native_submit_desc_init(&d3);
    d3.queue_id = 81u;
    CHECK(nullarc_native_sync_submit_begin(sync3, &d3, &id) == NULLARC_NATIVE_SYNC_OK);
    d3.queue_id = 82u;
    CHECK(nullarc_native_sync_submit_begin(sync3, &d3, &id) == NULLARC_NATIVE_SYNC_ERR_CAPACITY);
    CHECK(nullarc_native_sync_destroy(sync3) == 0);
}

static void test_destroy_terminates_unknown(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(50u, 5u);
    nullarc_native_submit_desc desc = make_desc(71u, &res, 1u, 0xD0D0u, &st);
    nullarc_native_submission_id id;
    CHECK(begin_commit(sync, &desc, 900u, &id));
    CHECK(nullarc_native_sync_event_timeout(sync, id) == NULLARC_NATIVE_SYNC_OK);
    CHECK(st.resource_count == 0 && st.completion_count == 0);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.completion_count == 1 && st.queue_progress_count == 1);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(st.resource[0].info.reason == NULLARC_NATIVE_REASON_SHUTDOWN);
    CHECK(st.resource[0].info.timed_out_before_resolution == 1u);
    CHECK(st.plan[0].info.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(st.plan[0].info.reason == NULLARC_NATIVE_REASON_SHUTDOWN);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_ERROR);
    CHECK(st.fence[0].reason == NULLARC_NATIVE_REASON_SHUTDOWN);
    CHECK(st.completion[0].state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(st.completion[0].reason == NULLARC_NATIVE_REASON_SHUTDOWN);
    CHECK(st.completion[0].timed_out_before_resolution == 1u);
    CHECK(st.queue_progress[0].resolved_through_seq == 1u);
    CHECK(st.queue_progress[0].all_success == 0u);
    CHECK(st.queue_progress[0].active_count == 0u);
}

typedef struct {
    nullarc_native_sync *sync;
    int calls;
    int query_state_ok;
    int fence_query_ok;
    int queue_query_ok;
    int second_submit_ok;
    nullarc_native_submission_id second_id;
} reenter_ctx;

static void reenter_completion_cb(void *user, const nullarc_native_completion_event *ev)
{
    reenter_ctx *r = (reenter_ctx *)user;
    r->calls++;
    if (r->calls != 1) return;

    nullarc_native_submission_info si;
    nullarc_native_fence_info fi;
    nullarc_native_queue_info qi;
    r->query_state_ok =
        nullarc_native_sync_submission_query(r->sync,
            (nullarc_native_submission_id){ ev->queue_id, ev->seq }, &si) == NULLARC_NATIVE_SYNC_OK &&
        si.state == NULLARC_NATIVE_SUBMISSION_SUCCESS;
    r->fence_query_ok =
        nullarc_native_sync_fence_query(r->sync,
            (nullarc_native_submission_id){ ev->queue_id, ev->seq }, &fi) == NULLARC_NATIVE_SYNC_OK &&
        fi.state == NULLARC_NATIVE_FENCE_SIGNALED;
    r->queue_query_ok =
        nullarc_native_sync_queue_query(r->sync, ev->queue_id, &qi) == NULLARC_NATIVE_SYNC_OK &&
        qi.active_count == 0u;

    nullarc_native_submit_desc d;
    nullarc_native_submit_desc_init(&d);
    d.queue_id = ev->queue_id;
    d.on_complete = reenter_completion_cb;
    d.complete_user = r;
    if (nullarc_native_sync_submit_begin(r->sync, &d, &r->second_id) == NULLARC_NATIVE_SYNC_OK &&
        nullarc_native_sync_submit_commit(r->sync, r->second_id, 808u) == NULLARC_NATIVE_SYNC_OK &&
        nullarc_native_sync_event_success(r->sync, r->second_id, 808u) == NULLARC_NATIVE_SYNC_OK) {
        r->second_submit_ok = 1;
    }
}

static void test_reentrant_callbacks(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    reenter_ctx r;
    memset(&r, 0, sizeof(r));
    r.sync = sync;

    nullarc_native_submit_desc desc;
    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = 81u;
    desc.on_complete = reenter_completion_cb;
    desc.complete_user = &r;
    nullarc_native_submission_id id;
    CHECK(nullarc_native_sync_submit_begin(sync, &desc, &id) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submit_commit(sync, id, 707u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_event_success(sync, id, 707u) == NULLARC_NATIVE_SYNC_OK);
    CHECK(r.calls == 2);
    CHECK(r.query_state_ok && r.fence_query_ok && r.queue_query_ok);
    CHECK(r.second_submit_ok);
    CHECK(r.second_id.queue_id == 81u && r.second_id.seq == 2u);

    nullarc_native_submission_info si2;
    CHECK(nullarc_native_sync_submission_query(sync, r.second_id, &si2) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si2.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

typedef struct {
    atomic_int completion_count;
    atomic_int resource_count;
    atomic_int fence_count;
    atomic_int queue_count;
} atomic_fixture;

typedef struct {
    nullarc_native_sync *sync;
    nullarc_native_submission_id id;
    int rc;
} race_arg;

static atomic_int g_race_go;

static void atomic_resource_cb(void *ctx, nullarc_native_resource_handle h,
                               const nullarc_native_retirement *info)
{
    atomic_fixture *f = (atomic_fixture *)ctx;
    (void)h;
    (void)info;
    atomic_fetch_add(&f->resource_count, 1);
}

static void atomic_fence_cb(void *user, const nullarc_native_fence_info *info)
{
    atomic_fixture *f = (atomic_fixture *)user;
    (void)info;
    atomic_fetch_add(&f->fence_count, 1);
}

static void atomic_completion_cb(void *user, const nullarc_native_completion_event *ev)
{
    atomic_fixture *f = (atomic_fixture *)user;
    (void)ev;
    atomic_fetch_add(&f->completion_count, 1);
}

static void atomic_queue_cb(void *ctx, const nullarc_native_queue_progress *p)
{
    atomic_fixture *f = (atomic_fixture *)ctx;
    (void)p;
    atomic_fetch_add(&f->queue_count, 1);
}

static void *race_worker(void *arg)
{
    race_arg *a = (race_arg *)arg;
    while (atomic_load_explicit(&g_race_go, memory_order_acquire) == 0) {
        /* spin until both workers are ready */
    }
    a->rc = nullarc_native_sync_event_success(a->sync, a->id, 321u);
    return NULL;
}

static void test_concurrent_duplicate_once(void)
{
    atomic_fixture af;
    memset(&af, 0, sizeof(af));
    nullarc_native_sync_config cfg;
    nullarc_native_sync_config_init(&cfg);
    cfg.ops.ctx = &af;
    cfg.ops.resource_retire = atomic_resource_cb;
    cfg.ops.queue_progress = atomic_queue_cb;
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(60u, 1u);
    nullarc_native_submit_desc desc;
    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = 131u;
    desc.resources = &res;
    desc.resource_count = 1u;
    desc.on_fence = atomic_fence_cb;
    desc.fence_user = &af;
    desc.on_complete = atomic_completion_cb;
    desc.complete_user = &af;

    nullarc_native_submission_id id;
    CHECK(begin_commit(sync, &desc, 321u, &id));

    atomic_store_explicit(&g_race_go, 0, memory_order_release);
    race_arg a1 = { sync, id, 0 };
    race_arg a2 = { sync, id, 0 };
    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, race_worker, &a1) == 0);
    CHECK(pthread_create(&t2, NULL, race_worker, &a2) == 0);
    atomic_store_explicit(&g_race_go, 1, memory_order_release);
    CHECK(pthread_join(t1, NULL) == 0);
    CHECK(pthread_join(t2, NULL) == 0);

    const int ok1 = a1.rc == NULLARC_NATIVE_SYNC_OK;
    const int ok2 = a2.rc == NULLARC_NATIVE_SYNC_OK;
    const int dup1 = a1.rc == NULLARC_NATIVE_SYNC_DUPLICATE;
    const int dup2 = a2.rc == NULLARC_NATIVE_SYNC_DUPLICATE;
    CHECK((ok1 && dup2) || (ok2 && dup1));
    CHECK(atomic_load(&af.completion_count) == 1);
    CHECK(atomic_load(&af.resource_count) == 1);
    CHECK(atomic_load(&af.fence_count) == 1);
    CHECK(atomic_load(&af.queue_count) == 1);

    nullarc_native_sync_stats stats;
    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.duplicate_completions == 1u);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

/* ---- G2 adapter tests --------------------------------------------------------- */

typedef struct {
    void *event;
    uint64_t value;
    int count;
    test_state *ts;
} signal_log;

static void ts_signal_cb(void *ctx, void *event, uint64_t value)
{
    signal_log *s = (signal_log *)ctx;
    s->count++;
    s->event = event;
    s->value = value;
    if (s->ts) ts_order(s->ts, 's');
}

typedef struct {
    int count;
    uint64_t seqno;
    nvmtl_pm4_status status;
    test_state *ts;
} legacy_log;

static void ts_legacy_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    legacy_log *l = (legacy_log *)user;
    l->count++;
    l->seqno = seqno;
    l->status = status;
    if (l->ts) ts_order(l->ts, 'l');
}

typedef struct {
    int rc;
    int sync_complete;
    uint64_t sync_seqno;
    nvmtl_pm4_status sync_status;
    int calls;
    nvmtl_g2_runtime_capture *cap;
    void *wait_event;
    uint64_t wait_value;
    int wait_satisfied;
    void *signal_event;
    uint64_t signal_value;
    const nvmtl_g2_plane_usage_rec *planes;
    uint32_t n_planes;
    nvmtl_drv_complete_fn cb;
    void *user;
} fake_backend;

static fake_backend *g_fake;

static int fake_commit_ex2(nvmtl_g2_runtime_capture *cap,
                           void *wait_event, uint64_t wait_value, int wait_satisfied,
                           void *signal_event, uint64_t signal_value,
                           const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
                           nvmtl_drv_complete_fn on_complete, void *user)
{
    fake_backend *b = g_fake;
    b->calls++;
    b->cap = cap;
    b->wait_event = wait_event;
    b->wait_value = wait_value;
    b->wait_satisfied = wait_satisfied;
    b->signal_event = signal_event;
    b->signal_value = signal_value;
    b->planes = planes;
    b->n_planes = n_planes;
    b->cb = on_complete;
    b->user = user;
    if (b->sync_complete && on_complete)
        on_complete(user, b->sync_seqno, b->sync_status);
    return b->rc;
}

static nullarc_native_g2_adapter *make_g2_adapter(nullarc_native_sync *sync,
                                                  signal_log *sl)
{
    nullarc_native_g2_adapter_config acfg;
    nullarc_native_g2_adapter_config_init(&acfg);
    acfg.sync = sync;
    acfg.commit_ex2 = fake_commit_ex2;
    acfg.signal_completion_event = ts_signal_cb;
    acfg.event_ctx = sl;
    return nullarc_native_g2_adapter_create(&acfg);
}

static nullarc_native_g2_submit_request make_g2_request(uint64_t queue_id,
                                                        const nullarc_native_resource_handle *res,
                                                        uint32_t nres, uint64_t plan,
                                                        legacy_log *lf, test_state *st)
{
    nullarc_native_g2_submit_request req;
    nullarc_native_g2_submit_request_init(&req);
    req.queue_id = queue_id;
    req.plan_handle = plan;
    req.resources = res;
    req.resource_count = nres;
    req.capture = (nvmtl_g2_runtime_capture *)(uintptr_t)0x1234u;
    req.wait_event = (void *)(uintptr_t)0xAAA0u;
    req.wait_value = 7u;
    req.wait_satisfied = 1;
    req.signal_event = (void *)(uintptr_t)0xBBB0u;
    req.signal_value = 9u;
    req.planes = (const nvmtl_g2_plane_usage_rec *)(uintptr_t)0xCCC0u;
    req.n_planes = 2u;
    req.on_complete = ts_legacy_cb;
    req.complete_user = lf;
    req.on_fence = ts_fence_cb;
    req.fence_user = st;
    return req;
}

static void test_g2_adapter_config(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);
    signal_log sl;
    memset(&sl, 0, sizeof(sl));

    CHECK(strcmp(nullarc_native_g2_status_name(NULLARC_NATIVE_G2_UNSUBMITTED),
                 "unsubmitted") == 0);
    nullarc_native_g2_adapter_config acfg;
    nullarc_native_g2_adapter_config_init(&acfg);
    CHECK(acfg.abi_version == 1u && acfg.struct_size == sizeof(acfg));
    acfg.sync = sync;
    acfg.commit_ex2 = fake_commit_ex2;
    acfg.signal_completion_event = ts_signal_cb;
    acfg.event_ctx = &sl;
    nullarc_native_g2_adapter *adapter = nullarc_native_g2_adapter_create(&acfg);
    CHECK(adapter != NULL);

    nullarc_native_g2_adapter_config bad = acfg;
    bad.abi_version = 2u;
    CHECK(nullarc_native_g2_adapter_create(&bad) == NULL);
    bad = acfg;
    bad.struct_size -= 4u;
    CHECK(nullarc_native_g2_adapter_create(&bad) == NULL);
    bad = acfg;
    bad.sync = NULL;
    CHECK(nullarc_native_g2_adapter_create(&bad) == NULL);
    bad = acfg;
    bad.commit_ex2 = NULL;
    CHECK(nullarc_native_g2_adapter_create(&bad) == NULL);
    bad = acfg;
    bad.reserved[1] = 1u;
    CHECK(nullarc_native_g2_adapter_create(&bad) == NULL);
    CHECK(nullarc_native_g2_adapter_create(NULL) == NULL);

    fake_backend fb;
    memset(&fb, 0, sizeof(fb));
    g_fake = &fb;
    legacy_log lf;
    memset(&lf, 0, sizeof(lf));
    nullarc_native_g2_submit_request req = make_g2_request(91u, NULL, 0u, 0u, &lf, &st);
    nullarc_native_submission_id id;
    CHECK(nullarc_native_g2_adapter_submit(NULL, &req, &id) == NULLARC_NATIVE_G2_ERR_ARG);
    CHECK(nullarc_native_g2_adapter_submit(adapter, NULL, &id) == NULLARC_NATIVE_G2_ERR_ARG);
    nullarc_native_g2_submit_request badreq = req;
    badreq.abi_version = 2u;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &badreq, &id) == NULLARC_NATIVE_G2_ERR_ARG);
    badreq = req;
    badreq.struct_size -= 4u;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &badreq, &id) == NULLARC_NATIVE_G2_ERR_ARG);
    badreq = req;
    badreq.flags = 1u;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &badreq, &id) == NULLARC_NATIVE_G2_ERR_ARG);
    badreq = req;
    badreq.queue_id = 0u;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &badreq, &id) == NULLARC_NATIVE_G2_ERR_ARG);
    CHECK(fb.calls == 0);
    CHECK(nullarc_native_g2_adapter_note_fault(NULL, (nullarc_native_submission_id){ 1u, 1u },
                                               0u, NVMTL_CB_FAULT_NONE) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_g2_adapter_note_metal_error(NULL, (nullarc_native_submission_id){ 1u, 1u },
                                                     0u, 0) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_g2_adapter_note_device_lost(NULL) == NULLARC_NATIVE_SYNC_ERR_ARG);

    nullarc_native_g2_adapter_destroy(adapter);
    nullarc_native_g2_adapter_destroy(NULL);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_g2_adapter_success_and_duplicate(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);
    signal_log sl;
    memset(&sl, 0, sizeof(sl));
    sl.ts = &st;
    legacy_log lf;
    memset(&lf, 0, sizeof(lf));
    lf.ts = &st;
    fake_backend fb;
    memset(&fb, 0, sizeof(fb));
    fb.rc = 0;
    g_fake = &fb;
    nullarc_native_g2_adapter *adapter = make_g2_adapter(sync, &sl);
    CHECK(adapter != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(5u, 5u);
    nullarc_native_g2_submit_request req = make_g2_request(91u, &res, 1u, 0xA1u, &lf, &st);
    nullarc_native_submission_id id;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(id.queue_id == 91u && id.seq == 1u);
    CHECK(fb.calls == 1);
    CHECK(fb.cap == req.capture && fb.wait_event == req.wait_event &&
          fb.wait_value == req.wait_value && fb.wait_satisfied == req.wait_satisfied);
    CHECK(fb.signal_event == req.signal_event && fb.signal_value == req.signal_value);
    CHECK(fb.planes == req.planes && fb.n_planes == req.n_planes);
    CHECK(fb.cb != NULL && fb.user != NULL);

    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_IN_FLIGHT && si.backend_seqno == 0u);
    CHECK(st.resource_count == 0 && st.plan_count == 0 && st.fence_count == 0);
    CHECK(sl.count == 0 && lf.count == 0 && st.queue_progress_count == 0);

    fb.cb(fb.user, 555u, NVMTL_PM4_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_SUCCESS && si.backend_seqno == 555u);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.queue_progress_count == 1);
    CHECK(sl.count == 1 && sl.event == req.signal_event && sl.value == req.signal_value);
    CHECK(lf.count == 1 && lf.seqno == 555u && lf.status == NVMTL_PM4_OK);
    CHECK(strcmp(st.order, "rpfslq") == 0);

    /* Duplicate backend completion callback is ignored and never re-invokes hooks. */
    fb.cb(fb.user, 555u, NVMTL_PM4_OK);
    fb.cb(fb.user, 555u, NVMTL_PM4_ERR_TRANSPORT);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.queue_progress_count == 1);
    CHECK(sl.count == 1 && lf.count == 1);
    nullarc_native_sync_stats stats;
    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.duplicate_completions == 2u);

    nullarc_native_g2_adapter_destroy(adapter);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_g2_adapter_unsubmitted(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);
    signal_log sl;
    memset(&sl, 0, sizeof(sl));
    sl.ts = &st;
    legacy_log lf;
    memset(&lf, 0, sizeof(lf));
    lf.ts = &st;
    fake_backend fb;
    memset(&fb, 0, sizeof(fb));
    fb.rc = -1;
    g_fake = &fb;
    nullarc_native_g2_adapter *adapter = make_g2_adapter(sync, &sl);
    CHECK(adapter != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(6u, 2u);
    nullarc_native_g2_submit_request req = make_g2_request(92u, &res, 1u, 0xA2u, &lf, &st);
    nullarc_native_submission_id id;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_UNSUBMITTED);
    CHECK(id.queue_id == 92u && id.seq == 1u);
    CHECK(fb.calls == 1);
    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_SUBMIT_REFUSED);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_UNSUBMITTED);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_UNSUBMITTED);
    CHECK(st.queue_progress_count == 1 && st.queue_progress[0].all_success == 0u);
    CHECK(sl.count == 0 && lf.count == 0);
    CHECK(strcmp(st.order, "rpfq") == 0);

    /* A spurious late backend callback for a refused submission stays silent. */
    fb.cb(fb.user, 444u, NVMTL_PM4_OK);
    CHECK(sl.count == 0 && lf.count == 0);
    CHECK(st.resource_count == 1 && st.fence_count == 1 && st.queue_progress_count == 1);
    nullarc_native_sync_stats stats;
    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.duplicate_completions == 1u);

    nullarc_native_g2_adapter_destroy(adapter);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_g2_adapter_synchronous_completion(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);
    signal_log sl;
    memset(&sl, 0, sizeof(sl));
    sl.ts = &st;
    legacy_log lf;
    memset(&lf, 0, sizeof(lf));
    lf.ts = &st;
    fake_backend fb;
    memset(&fb, 0, sizeof(fb));
    g_fake = &fb;
    nullarc_native_g2_adapter *adapter = make_g2_adapter(sync, &sl);
    CHECK(adapter != NULL);
    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(7u, 2u);
    nullarc_native_submission_id id;

    /* Success delivered from inside commit_ex2 before it returns. */
    fb.rc = 0;
    fb.sync_complete = 1;
    fb.sync_seqno = 777u;
    fb.sync_status = NVMTL_PM4_OK;
    nullarc_native_g2_submit_request req = make_g2_request(93u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_SUCCESS && si.backend_seqno == 777u);
    CHECK(st.resource_count == 1 && st.fence_count == 1 && st.queue_progress_count == 1);
    CHECK(sl.count == 1 && lf.count == 1 && lf.seqno == 777u && lf.status == NVMTL_PM4_OK);
    CHECK(strcmp(st.order, "rfslq") == 0);

    /* Failure delivered synchronously preserves the backend pm4 error status. */
    ts_reset_counts(&st);
    memset(&sl, 0, sizeof(sl));
    sl.ts = &st;
    memset(&lf, 0, sizeof(lf));
    lf.ts = &st;
    memset(&fb, 0, sizeof(fb));
    fb.rc = 0;
    fb.sync_complete = 1;
    fb.sync_seqno = 778u;
    fb.sync_status = NVMTL_PM4_ERR_TRANSPORT;
    req = make_g2_request(94u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_GPU_ERROR);
    CHECK(si.backend_seqno == 778u);
    CHECK(st.resource_count == 1 && st.fence_count == 1 && st.queue_progress_count == 1);
    CHECK(st.resource[0].info.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(sl.count == 0 && lf.count == 1 && lf.seqno == 778u);
    CHECK(lf.status == NVMTL_PM4_ERR_TRANSPORT);
    CHECK(strcmp(st.order, "rflq") == 0);

    nullarc_native_g2_adapter_destroy(adapter);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_g2_adapter_timeout_late(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);
    signal_log sl;
    memset(&sl, 0, sizeof(sl));
    sl.ts = &st;
    legacy_log lf;
    memset(&lf, 0, sizeof(lf));
    lf.ts = &st;
    fake_backend fb;
    memset(&fb, 0, sizeof(fb));
    fb.rc = 0;
    g_fake = &fb;
    nullarc_native_g2_adapter *adapter = make_g2_adapter(sync, &sl);
    CHECK(adapter != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(8u, 3u);
    nullarc_native_g2_submit_request req = make_g2_request(95u, &res, 1u, 0xA3u, &lf, &st);
    nullarc_native_submission_id id;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_g2_adapter_note_metal_error(adapter, id, 0u,
                                                     NVMTL_CB_METAL_TIMEOUT) == NULLARC_NATIVE_SYNC_OK);
    nullarc_native_submission_info si;
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN);
    CHECK(si.reason == NULLARC_NATIVE_REASON_TIMEOUT);
    CHECK(st.resource_count == 0 && st.plan_count == 0 && st.fence_count == 0);
    CHECK(st.queue_progress_count == 0 && sl.count == 0 && lf.count == 0);
    nullarc_native_fence_info fi;
    CHECK(nullarc_native_sync_fence_query(sync, id, &fi) == NULLARC_NATIVE_SYNC_OK);
    CHECK(fi.state == NULLARC_NATIVE_FENCE_IN_FLIGHT_UNKNOWN);
    CHECK(nullarc_native_g2_adapter_note_metal_error(adapter, id, 0u,
                                                     NVMTL_CB_METAL_TIMEOUT) == NULLARC_NATIVE_SYNC_DUPLICATE);
    CHECK(st.resource_count == 0 && lf.count == 0 && sl.count == 0);

    fb.cb(fb.user, 901u, NVMTL_PM4_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_SUCCESS && si.backend_seqno == 901u);
    CHECK(si.timed_out_before_resolution == 1u);
    CHECK(st.resource_count == 1 && st.plan_count == 1 && st.fence_count == 1);
    CHECK(st.resource[0].info.timed_out_before_resolution == 1u);
    CHECK(st.fence[0].timed_out_before_resolution == 1u);
    CHECK(st.queue_progress_count == 1 && sl.count == 1 && lf.count == 1);
    CHECK(lf.seqno == 901u && lf.status == NVMTL_PM4_OK);
    CHECK(strcmp(st.order, "rpfslq") == 0);
    fb.cb(fb.user, 901u, NVMTL_PM4_OK);
    CHECK(st.resource_count == 1 && lf.count == 1 && sl.count == 1);

    nullarc_native_g2_adapter_destroy(adapter);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void reset_adapter_case(test_state *st, signal_log *sl, legacy_log *lf, fake_backend *fb)
{
    ts_reset_counts(st);
    memset(sl, 0, sizeof(*sl));
    sl->ts = st;
    memset(lf, 0, sizeof(*lf));
    lf->ts = st;
    memset(fb, 0, sizeof(*fb));
    fb->rc = 0;
}

static void test_g2_adapter_fault_mapping(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);
    signal_log sl;
    memset(&sl, 0, sizeof(sl));
    sl.ts = &st;
    legacy_log lf;
    memset(&lf, 0, sizeof(lf));
    lf.ts = &st;
    fake_backend fb;
    memset(&fb, 0, sizeof(fb));
    g_fake = &fb;
    nullarc_native_g2_adapter *adapter = make_g2_adapter(sync, &sl);
    CHECK(adapter != NULL);
    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(9u, 2u);
    nullarc_native_submission_id id;
    nullarc_native_submission_info si;

    /* PAGE_FAULT maps to TERMINATED GPU_ERROR. */
    reset_adapter_case(&st, &sl, &lf, &fb);
    nullarc_native_g2_submit_request req = make_g2_request(96u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_g2_adapter_note_fault(adapter, id, 0u,
                                               NVMTL_CB_FAULT_PAGE_FAULT) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_GPU_ERROR);
    CHECK(st.resource_count == 1 && st.fence_count == 1 && st.queue_progress_count == 1);
    CHECK(sl.count == 0 && lf.count == 1 && lf.status == NVMTL_PM4_ERR_TRANSPORT);
    CHECK(strcmp(st.order, "rflq") == 0);

    /* MTLCommandBufferErrorDeviceRemoved (11) -> LOST -> TERMINATED DEVICE_LOST. */
    reset_adapter_case(&st, &sl, &lf, &fb);
    req = make_g2_request(97u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_g2_adapter_note_metal_error(adapter, id, 0u,
                                                     NVMTL_CB_METAL_DEVICE_REMOVED) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED);
    CHECK(si.reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(st.resource_count == 1 && st.resource[0].info.reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(st.fence[0].state == NULLARC_NATIVE_FENCE_ERROR);
    CHECK(st.fence[0].reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(sl.count == 0 && lf.count == 1 && lf.status == NVMTL_PM4_ERR_TRANSPORT);

    /* Internal (1) and PageFault (7) map to GPU_ERROR termination. */
    reset_adapter_case(&st, &sl, &lf, &fb);
    req = make_g2_request(98u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_g2_adapter_note_metal_error(adapter, id, 0u,
                                                     NVMTL_CB_METAL_INTERNAL) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED && si.reason == NULLARC_NATIVE_REASON_GPU_ERROR);
    CHECK(sl.count == 0 && lf.count == 1);

    reset_adapter_case(&st, &sl, &lf, &fb);
    req = make_g2_request(99u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_g2_adapter_note_metal_error(adapter, id, 0u,
                                                     NVMTL_CB_METAL_PAGE_FAULT) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_TERMINATED && si.reason == NULLARC_NATIVE_REASON_GPU_ERROR);
    CHECK(sl.count == 0 && lf.count == 1);

    /* Error code 0 / NONE means success with the signal + legacy callback. */
    reset_adapter_case(&st, &sl, &lf, &fb);
    req = make_g2_request(100u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_g2_adapter_note_metal_error(adapter, id, 0u,
                                                     NVMTL_CB_METAL_NONE) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(sl.count == 1 && lf.count == 1 && lf.status == NVMTL_PM4_OK);
    CHECK(strcmp(st.order, "rfslq") == 0);

    reset_adapter_case(&st, &sl, &lf, &fb);
    req = make_g2_request(103u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_g2_adapter_note_fault(adapter, id, 0u,
                                               NVMTL_CB_FAULT_NONE) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_SUCCESS);
    CHECK(sl.count == 1 && lf.count == 1 && lf.status == NVMTL_PM4_OK);

    reset_adapter_case(&st, &sl, &lf, &fb);
    req = make_g2_request(104u, &res, 1u, 0u, &lf, &st);
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req, &id) == NULLARC_NATIVE_G2_OK);
    CHECK(nullarc_native_g2_adapter_note_fault(adapter, id, 0u,
                                               (nvmtl_cb_fault)99) == NULLARC_NATIVE_SYNC_ERR_ARG);
    CHECK(nullarc_native_sync_submission_query(sync, id, &si) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si.state == NULLARC_NATIVE_SUBMISSION_IN_FLIGHT);
    CHECK(st.resource_count == 0 && lf.count == 0 && sl.count == 0);

    nullarc_native_g2_adapter_destroy(adapter);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

static void test_g2_adapter_global_device_lost(void)
{
    test_state st;
    memset(&st, 0, sizeof(st));
    nullarc_native_sync_ops ops;
    nullarc_native_sync_config cfg = make_config(&st, &ops);
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    CHECK(sync != NULL);
    signal_log sl;
    memset(&sl, 0, sizeof(sl));
    sl.ts = &st;
    legacy_log lf;
    memset(&lf, 0, sizeof(lf));
    lf.ts = &st;
    fake_backend fb;
    memset(&fb, 0, sizeof(fb));
    g_fake = &fb;
    nullarc_native_g2_adapter *adapter = make_g2_adapter(sync, &sl);
    CHECK(adapter != NULL);

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(10u, 4u);
    nullarc_native_g2_submit_request req1 = make_g2_request(101u, &res, 1u, 0u, &lf, &st);
    nullarc_native_g2_submit_request req2 = make_g2_request(102u, &res, 1u, 0u, &lf, &st);
    nullarc_native_submission_id id1, id2;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req1, &id1) == NULLARC_NATIVE_G2_OK);
    nvmtl_drv_complete_fn cb1 = fb.cb;
    void *user1 = fb.user;
    CHECK(nullarc_native_g2_adapter_submit(adapter, &req2, &id2) == NULLARC_NATIVE_G2_OK);
    nvmtl_drv_complete_fn cb2 = fb.cb;
    void *user2 = fb.user;
    CHECK(cb1 != NULL && cb2 != NULL && user1 != NULL && user2 != NULL);
    CHECK(st.resource_count == 0 && lf.count == 0 && sl.count == 0);

    CHECK(nullarc_native_g2_adapter_note_device_lost(adapter) == NULLARC_NATIVE_SYNC_OK);
    nullarc_native_submission_info si1, si2;
    CHECK(nullarc_native_sync_submission_query(sync, id1, &si1) == NULLARC_NATIVE_SYNC_OK);
    CHECK(nullarc_native_sync_submission_query(sync, id2, &si2) == NULLARC_NATIVE_SYNC_OK);
    CHECK(si1.state == NULLARC_NATIVE_SUBMISSION_TERMINATED &&
          si1.reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(si2.state == NULLARC_NATIVE_SUBMISSION_TERMINATED &&
          si2.reason == NULLARC_NATIVE_REASON_DEVICE_LOST);
    CHECK(st.resource_count == 2 && st.fence_count == 2 && st.queue_progress_count == 2);
    CHECK(lf.count == 2 && lf.status == NVMTL_PM4_ERR_TRANSPORT);
    CHECK(sl.count == 0);
    nullarc_native_sync_stats stats;
    CHECK(nullarc_native_sync_get_stats(sync, &stats) == NULLARC_NATIVE_SYNC_OK);
    CHECK(stats.device_lost_events == 1u);

    CHECK(nullarc_native_g2_adapter_note_device_lost(adapter) == NULLARC_NATIVE_SYNC_OK);
    cb1(user1, 1001u, NVMTL_PM4_OK);
    cb2(user2, 1002u, NVMTL_PM4_OK);
    CHECK(st.resource_count == 2 && st.fence_count == 2 && st.queue_progress_count == 2);
    CHECK(lf.count == 2 && sl.count == 0);

    nullarc_native_g2_adapter_destroy(adapter);
    CHECK(nullarc_native_sync_destroy(sync) == 0);
}

int main(void)
{
    test_handles_and_config();
    test_success_and_duplicates();
    test_unsubmitted();
    test_out_of_order();
    test_timeout_not_released_early();
    test_failure_and_device_lost();
    test_termination();
    test_validation_capacity_errors();
    test_destroy_terminates_unknown();
    test_reentrant_callbacks();
    test_concurrent_duplicate_once();
    test_g2_adapter_config();
    test_g2_adapter_success_and_duplicate();
    test_g2_adapter_unsubmitted();
    test_g2_adapter_synchronous_completion();
    test_g2_adapter_timeout_late();
    test_g2_adapter_fault_mapping();
    test_g2_adapter_global_device_lost();

    printf("Item334 3G native sync: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
