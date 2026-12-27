/*
 * NullArc Item 331 - native 3D runtime core CPU-only test suite.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Exercises the runtime core with injected submit callbacks and mock 3E/3F/3G
 * callback layers only. No GPU, Metal device, Vulkan/RADV, LLVM, IOKit or
 * system mutation is involved: every submission/completion is synthetic.
 */
#include "nvmtl_n3d_runtime.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_INT(a, b) do { \
    long long _a = (long long)(a); \
    long long _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
    } \
} while (0)

#define CHECK_EQ_U64(a, b) do { \
    unsigned long long _a = (unsigned long long)(a); \
    unsigned long long _b = (unsigned long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s (%llu) != %s (%llu)\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
    } \
} while (0)

#define LOG_CAP 512

/* ---- Mock injected submit provider ----------------------------------------------------------------------------- */

enum {
    SUBMIT_MODE_OK = 0,
    SUBMIT_MODE_FAIL = 1,
    SUBMIT_MODE_SYNC_OK = 2,
    SUBMIT_MODE_SYNC_FAIL = 3
};

typedef struct {
    pthread_mutex_t mu;
    int mode;
    int fail_code;
    int sync_status;
    int calls;
    int bad_request;
    int bad_completion_contract;
    uint64_t queue_id[LOG_CAP];
    uint64_t seq[LOG_CAP];
    uint64_t cmdbuf[LOG_CAP];
    uint64_t plan[LOG_CAP];
    uint64_t payload[LOG_CAP];
    uint64_t res0[LOG_CAP];
    uint32_t resource_count[LOG_CAP];
    uint32_t entry_count[LOG_CAP];
    uint32_t queue_kind[LOG_CAP];
} mock_submit_t;

static void mock_submit_init(mock_submit_t *s)
{
    memset(s, 0, sizeof(*s));
    pthread_mutex_init(&s->mu, NULL);
}

static void mock_submit_destroy(mock_submit_t *s)
{
    pthread_mutex_destroy(&s->mu);
}

static void mock_submit_set(mock_submit_t *s, int mode, int code, int sync_status)
{
    pthread_mutex_lock(&s->mu);
    s->mode = mode;
    s->fail_code = code;
    s->sync_status = sync_status;
    pthread_mutex_unlock(&s->mu);
}

static int mock_submit_cb(void *ctx, const nvmtl_n3d_submit_request_t *req)
{
    mock_submit_t *s = (mock_submit_t *)ctx;
    pthread_mutex_lock(&s->mu);
    int idx = s->calls;
    if (idx < LOG_CAP) {
        s->queue_id[idx] = req->queue_id;
        s->seq[idx] = req->seq;
        s->cmdbuf[idx] = req->cmdbuf;
        s->entry_count[idx] = req->entry_count;
        s->queue_kind[idx] = (uint32_t)req->queue_kind;
        if (req->entries && req->entry_count > 0u) {
            s->plan[idx] = req->entries[0].plan;
            s->payload[idx] = req->entries[0].payload;
            s->resource_count[idx] = req->entries[0].resource_count;
            s->res0[idx] = (req->entries[0].resources && req->entries[0].resource_count > 0u)
                               ? (uint64_t)req->entries[0].resources[0]
                               : 0u;
        }
    }
    s->calls++;
    if (!req || req->abi_version != NVMTL_N3D_SUBMIT_REQUEST_ABI_VERSION ||
        req->struct_size != (uint32_t)sizeof(nvmtl_n3d_submit_request_t) ||
        req->reserved[0] != 0u || req->reserved[1] != 0u || req->reserved[2] != 0u ||
        req->reserved[3] != 0u || !req->entries || req->entry_count == 0u ||
        req->queue_id == 0u || req->seq == 0u || !req->completion_cb ||
        req->entries[0].reserved != 0u) {
        s->bad_request++;
    }
    int mode = s->mode;
    int code = s->fail_code;
    int sync_status = s->sync_status;
    uint64_t qid = req ? req->queue_id : 0u;
    uint64_t seq = req ? req->seq : 0u;
    nvmtl_n3d_complete_fn_t cfn = req ? req->completion_cb : NULL;
    void *cctx = req ? req->completion_ctx : NULL;
    pthread_mutex_unlock(&s->mu);

    if (mode == SUBMIT_MODE_FAIL) return code;
    if (mode == SUBMIT_MODE_SYNC_OK) {
        if (cfn) cfn(cctx, qid, seq, 0);
        return 0;
    }
    if (mode == SUBMIT_MODE_SYNC_FAIL) {
        if (cfn) cfn(cctx, qid, seq, sync_status);
        return 0;
    }
    return 0;
}

/* ---- Mock 3F immutable plan layer ------------------------------------------------------------------------------ */

typedef struct {
    int validate_calls;
    int retain_calls;
    int release_calls;
    int validate_fail;
    int retain_fail;
    int active_plans;
    uint64_t last_plan;
    uint32_t last_kind;
} mock_plan_t;

static int mock_plan_validate(void *ctx, nvmtl_n3d_plan_handle_t plan,
                              nvmtl_native_queue_kind kind, char *err, size_t err_len)
{
    mock_plan_t *p = (mock_plan_t *)ctx;
    p->validate_calls++;
    p->last_plan = plan;
    p->last_kind = (uint32_t)kind;
    if (p->validate_fail) {
        if (err && err_len > 0u) snprintf(err, err_len, "plan rejected by mock");
        return -3;
    }
    if (!nvmtl_n3d_plan_handle_is_valid(plan)) return NVMTL_N3D_ERR_INVALID;
    return 0;
}

static int mock_plan_retain(void *ctx, nvmtl_n3d_plan_handle_t plan)
{
    mock_plan_t *p = (mock_plan_t *)ctx;
    p->retain_calls++;
    if (p->retain_fail) return NVMTL_N3D_ERR_INVALID;
    p->active_plans++;
    (void)plan;
    return 0;
}

static void mock_plan_release(void *ctx, nvmtl_n3d_plan_handle_t plan)
{
    mock_plan_t *p = (mock_plan_t *)ctx;
    p->release_calls++;
    p->active_plans--;
    (void)plan;
}

/* ---- Mock 3E resource layer ------------------------------------------------------------------------------------ */

typedef struct {
    int validate_calls;
    int retain_calls;
    int retain_attempts;
    int release_calls;
    int validate_fail;
    int fail_retain_at;
    uint64_t last_resource;
} mock_res_t;

static int mock_res_validate(void *ctx, nvmtl_n3d_resource_handle_t res)
{
    mock_res_t *r = (mock_res_t *)ctx;
    r->validate_calls++;
    r->last_resource = res;
    if (r->validate_fail) return NVMTL_N3D_ERR_STALE;
    if (!nvmtl_n3d_resource_handle_is_valid(res)) return NVMTL_N3D_ERR_STALE;
    return 0;
}

static int mock_res_retain(void *ctx, nvmtl_n3d_resource_handle_t res)
{
    mock_res_t *r = (mock_res_t *)ctx;
    r->retain_attempts++;
    if (r->fail_retain_at > 0 && r->retain_attempts == r->fail_retain_at)
        return NVMTL_N3D_ERR_INVALID;
    r->retain_calls++;
    (void)res;
    return 0;
}

static void mock_res_release(void *ctx, nvmtl_n3d_resource_handle_t res)
{
    mock_res_t *r = (mock_res_t *)ctx;
    r->release_calls++;
    (void)res;
}

/* ---- Mock 3G completion/notification layer --------------------------------------------------------------------- */

typedef struct {
    int count;
    nvmtl_n3d_cmdbuf_handle_t cb[LOG_CAP];
    nvmtl_n3d_submission_id_t id[LOG_CAP];
    nvmtl_native_queue_kind kind[LOG_CAP];
    nvmtl_n3d_status_t status[LOG_CAP];
} mock_notify_t;

static void mock_notify_cb(void *ctx, nvmtl_n3d_cmdbuf_handle_t cb,
                           const nvmtl_n3d_submission_id_t *id,
                           nvmtl_native_queue_kind kind, nvmtl_n3d_status_t status)
{
    mock_notify_t *n = (mock_notify_t *)ctx;
    int idx = n->count;
    if (idx < LOG_CAP) {
        n->cb[idx] = cb;
        if (id) n->id[idx] = *id; else memset(&n->id[idx], 0, sizeof(n->id[idx]));
        n->kind[idx] = kind;
        n->status[idx] = status;
    }
    n->count++;
}

/* ---- Fixture helpers ------------------------------------------------------------------------------------------- */

typedef struct {
    mock_submit_t sub;
    mock_plan_t plan;
    mock_res_t res;
    mock_notify_t notify;
    nvmtl_n3d_device_handle_t dev;
    nvmtl_n3d_queue_handle_t queue;
} fixture_t;

static void fill_device_cfg(nvmtl_n3d_device_config_t *cfg, mock_submit_t *sub,
                            mock_plan_t *plan, mock_res_t *res, mock_notify_t *notify,
                            int with_layers)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    cfg->struct_size = (uint32_t)sizeof(*cfg);
    cfg->name = "item331-test";
    cfg->submit.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    cfg->submit.struct_size = (uint32_t)sizeof(cfg->submit);
    cfg->submit.name = "mock-submit";
    cfg->submit.ctx = sub;
    cfg->submit.submit = mock_submit_cb;
    if (with_layers) {
        cfg->plan.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
        cfg->plan.struct_size = (uint32_t)sizeof(cfg->plan);
        cfg->plan.name = "mock-plan";
        cfg->plan.ctx = plan;
        cfg->plan.validate = mock_plan_validate;
        cfg->plan.retain = mock_plan_retain;
        cfg->plan.release = mock_plan_release;
        cfg->resource.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
        cfg->resource.struct_size = (uint32_t)sizeof(cfg->resource);
        cfg->resource.name = "mock-resource";
        cfg->resource.ctx = res;
        cfg->resource.validate = mock_res_validate;
        cfg->resource.retain = mock_res_retain;
        cfg->resource.release = mock_res_release;
        cfg->notify.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
        cfg->notify.struct_size = (uint32_t)sizeof(cfg->notify);
        cfg->notify.name = "mock-notify";
        cfg->notify.ctx = notify;
        cfg->notify.on_terminal = mock_notify_cb;
    }
}

static int fixture_init(fixture_t *f, nvmtl_native_queue_kind kind, uint32_t max_in_flight,
                        int with_layers)
{
    memset(f, 0, sizeof(*f));
    mock_submit_init(&f->sub);
    nvmtl_n3d_device_config_t dcfg;
    fill_device_cfg(&dcfg, &f->sub, &f->plan, &f->res, &f->notify, with_layers);
    char err[256];
    nvmtl_n3d_status_t st = nvmtl_n3d_device_create(&dcfg, &f->dev, err, sizeof(err));
    if (st != NVMTL_N3D_OK) {
        mock_submit_destroy(&f->sub);
        return 0;
    }
    nvmtl_n3d_queue_config_t qcfg;
    memset(&qcfg, 0, sizeof(qcfg));
    qcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    qcfg.struct_size = (uint32_t)sizeof(qcfg);
    qcfg.queue_kind = kind;
    qcfg.max_in_flight = max_in_flight;
    st = nvmtl_n3d_queue_create(f->dev, &qcfg, &f->queue, err, sizeof(err));
    if (st != NVMTL_N3D_OK) {
        (void)nvmtl_n3d_device_destroy(f->dev);
        mock_submit_destroy(&f->sub);
        return 0;
    }
    return 1;
}

static void fixture_fini(fixture_t *f)
{
    if (f->queue) (void)nvmtl_n3d_queue_destroy(f->queue);
    if (f->dev) (void)nvmtl_n3d_device_destroy(f->dev);
    mock_submit_destroy(&f->sub);
}

static nvmtl_n3d_cmdbuf_handle_t make_cb(fixture_t *f)
{
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_status_t st = nvmtl_n3d_cmdbuf_create(f->queue, 0u, &cb, NULL, 0u);
    CHECK_EQ_INT(st, NVMTL_N3D_OK);
    CHECK(nvmtl_n3d_handle_is_valid(cb));
    return cb;
}

static void record_one(nvmtl_n3d_cmdbuf_handle_t cb, uint64_t gen, uint64_t slot,
                       uint64_t payload, const nvmtl_n3d_resource_handle_t *res, uint32_t nres)
{
    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = nvmtl_n3d_resource_handle_make((uint32_t)gen, (uint32_t)slot);
    desc.payload = payload;
    desc.resources = res;
    desc.resource_count = nres;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &desc), NVMTL_N3D_OK);
}

/* ---- Test 1: state machine, repeated submit, destruction and handle staleness --------------------------------- */

static void test_state_machine_repeated_submit(void)
{
    fixture_t f;
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_GFX, 0u, 1));
    nvmtl_n3d_queue_id_t qid = 0;
    CHECK_EQ_INT(nvmtl_n3d_queue_get_id(f.queue, &qid), NVMTL_N3D_OK);
    CHECK_EQ_U64(qid, f.queue);
    CHECK(qid != 0u);

    nvmtl_n3d_queue_info_t qi;
    CHECK_EQ_INT(nvmtl_n3d_queue_info(f.queue, &qi), NVMTL_N3D_OK);
    CHECK_EQ_U64(qi.queue_id, qid);
    CHECK_EQ_U64(qi.max_in_flight, NVMTL_N3D_DEFAULT_MAX_IN_FLIGHT);
    CHECK_EQ_INT(qi.queue_kind, NVMTL_NATIVE_QUEUE_GFX);
    CHECK_EQ_U64(qi.last_submitted_seq, 0u);
    CHECK_EQ_U64(qi.last_completed_seq, 0u);

    /* Commit before recording is a state error and consumes nothing. */
    nvmtl_n3d_cmdbuf_handle_t cb0 = make_cb(&f);
    nvmtl_n3d_submission_id_t id0;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb0, &id0), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_U64(id0.seq, 0u);
    nvmtl_n3d_cmdbuf_state_t state = NVMTL_N3D_CMDBUF_STATE_ERROR;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb0, &state), NVMTL_N3D_OK);
    CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_CREATED);
    CHECK_EQ_INT(f.sub.calls, 0);
    CHECK_EQ_U64(f.notify.count, 0u);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb0), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb0), NVMTL_N3D_ERR_STALE);

    /* begin / record / end state errors and sticky encoding error propagation. */
    nvmtl_n3d_cmdbuf_handle_t cb1 = make_cb(&f);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb1), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb1), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb1), NVMTL_N3D_ERR_STATE); /* empty buffer rejected */
    nvmtl_n3d_cmdbuf_state_t st1;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb1, &st1), NVMTL_N3D_OK);
    CHECK_EQ_INT(st1, NVMTL_N3D_CMDBUF_STATE_RECORDING);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb1, NULL), NVMTL_N3D_ERR_INVALID);
    nvmtl_n3d_record_desc_t good;
    memset(&good, 0, sizeof(good));
    good.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    good.struct_size = (uint32_t)sizeof(good);
    good.plan = nvmtl_n3d_resource_handle_make(1u, 0u);
    /* Sticky error blocks subsequent record and propagates through end/commit. */
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb1, &good), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb1), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb1, &state), NVMTL_N3D_OK);
    CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_RECORDED);
    nvmtl_n3d_submission_id_t id1;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb1, &id1), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_U64(id1.seq, 0u);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb1, &state), NVMTL_N3D_OK);
    CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_ERROR);
    nvmtl_n3d_status_t cst;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_status(cb1, &cst), NVMTL_N3D_OK);
    CHECK_EQ_INT(cst, NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(f.sub.calls, 0);
    CHECK_EQ_INT(f.notify.count, 1);
    CHECK_EQ_INT(f.notify.status[0], NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_U64(f.notify.id[0].queue_id, qid);
    CHECK_EQ_U64(f.notify.id[0].seq, 0u);
    /* Repeated commit after terminal error is rejected without another notification. */
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb1, &id1), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(f.notify.count, 1);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb1), NVMTL_N3D_OK);

    /* Real accepted submission with 3E/3F callbacks and strict FIFO completion. */
    nvmtl_n3d_cmdbuf_handle_t cb2 = make_cb(&f);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb2), NVMTL_N3D_OK);
    nvmtl_n3d_resource_handle_t res[2];
    res[0] = nvmtl_n3d_resource_handle_make(3u, 4u);
    res[1] = nvmtl_n3d_resource_handle_make(5u, 6u);
    record_one(cb2, 7u, 8u, 0x1122334455667788ull, res, 2u);
    CHECK_EQ_INT(f.plan.validate_calls, 1);
    CHECK_EQ_INT(f.plan.retain_calls, 1);
    CHECK_EQ_INT(f.res.validate_calls, 2);
    CHECK_EQ_INT(f.res.retain_calls, 2);
    CHECK_EQ_INT(f.plan.active_plans, 1);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb2), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb2), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb2, &good), NVMTL_N3D_ERR_STATE); /* not RECORDING */
    nvmtl_n3d_submission_id_t id2;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb2, &id2), NVMTL_N3D_OK);
    CHECK_EQ_U64(id2.queue_id, qid);
    CHECK_EQ_U64(id2.seq, 1u);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb2, &state), NVMTL_N3D_OK);
    CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_COMMITTED);
    CHECK_EQ_INT(f.sub.calls, 1);
    CHECK_EQ_INT(f.sub.bad_request, 0);
    CHECK_EQ_U64(f.sub.queue_id[0], qid);
    CHECK_EQ_U64(f.sub.seq[0], 1u);
    CHECK_EQ_U64(f.sub.cmdbuf[0], cb2);
    CHECK_EQ_U64(f.sub.plan[0], nvmtl_n3d_resource_handle_make(7u, 8u));
    CHECK_EQ_U64(f.sub.payload[0], 0x1122334455667788ull);
    CHECK_EQ_U64(f.sub.resource_count[0], 2u);
    CHECK_EQ_U64(f.sub.res0[0], res[0]);
    CHECK_EQ_INT(f.sub.queue_kind[0], NVMTL_NATIVE_QUEUE_GFX);
    CHECK_EQ_INT(f.notify.count, 1); /* no terminal notification yet */

    /* Repeated submit: rejected, no callback, no new sequence. */
    nvmtl_n3d_submission_id_t dup;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb2, &dup), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_U64(dup.seq, 0u);
    CHECK_EQ_INT(f.sub.calls, 1);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb2, &state), NVMTL_N3D_OK);
    CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_COMMITTED);
    CHECK_EQ_INT(nvmtl_n3d_queue_info(f.queue, &qi), NVMTL_N3D_OK);
    CHECK_EQ_U64(qi.last_submitted_seq, 1u);
    CHECK_EQ_U64(qi.in_flight, 1u);
    CHECK_EQ_U64(qi.submitted_count, 1u);
    CHECK_EQ_U64(qi.rejected_commit_count, 3u); /* CREATED commit + post-error retry + repeated commit */

    /* Ordering negatives: duplicate/out-of-order/invalid status. */
    CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 2u, NVMTL_N3D_OK), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 0u, NVMTL_N3D_OK), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 1u, (nvmtl_n3d_status_t)7), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(f.notify.count, 1);
    CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 1u, NVMTL_N3D_OK), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb2, &state), NVMTL_N3D_OK);
    CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_COMPLETED);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_status(cb2, &cst), NVMTL_N3D_OK);
    CHECK_EQ_INT(cst, NVMTL_N3D_OK);
    CHECK_EQ_INT(f.plan.release_calls, 1);
    CHECK_EQ_INT(f.plan.active_plans, 0);
    CHECK_EQ_INT(f.res.release_calls, 2);
    CHECK_EQ_INT(f.notify.count, 2);
    CHECK_EQ_INT(f.notify.status[1], NVMTL_N3D_OK);
    CHECK_EQ_U64(f.notify.id[1].queue_id, qid);
    CHECK_EQ_U64(f.notify.id[1].seq, 1u);
    CHECK_EQ_U64(f.notify.cb[1], cb2);
    CHECK_EQ_INT(f.notify.kind[1], NVMTL_NATIVE_QUEUE_GFX);
    CHECK_EQ_INT(nvmtl_n3d_queue_info(f.queue, &qi), NVMTL_N3D_OK);
    CHECK_EQ_U64(qi.last_completed_seq, 1u);
    CHECK_EQ_U64(qi.in_flight, 0u);
    CHECK_EQ_U64(qi.completed_count, 1u);
    CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 1u, NVMTL_N3D_OK), NVMTL_N3D_ERR_STATE); /* duplicate */
    CHECK_EQ_INT(f.notify.count, 2);
    nvmtl_n3d_stats_t stats;
    CHECK_EQ_INT(nvmtl_n3d_device_stats(f.dev, &stats), NVMTL_N3D_OK);
    CHECK_EQ_U64(stats.submit_calls, 1u);
    CHECK_EQ_U64(stats.commits_accepted, 1u);
    CHECK_EQ_U64(stats.plans_retained, 1u);
    CHECK_EQ_U64(stats.plans_released, 1u);
    CHECK_EQ_U64(stats.resources_retained, 2u);
    CHECK_EQ_U64(stats.resources_released, 2u);
    CHECK_EQ_U64(stats.completions_rejected, 3u); /* seq2 OOO, seq0 invalid, duplicate */
    /* Repeated commit after completion still rejected. */
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb2, &dup), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(f.sub.calls, 1);
    CHECK_EQ_INT(f.notify.count, 2);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb2), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb2), NVMTL_N3D_ERR_STALE);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb2, &state), NVMTL_N3D_ERR_STALE);

    /* Second submission completes with an error status. */
    nvmtl_n3d_cmdbuf_handle_t cb3 = make_cb(&f);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb3), NVMTL_N3D_OK);
    record_one(cb3, 1u, 0u, 0x22ull, NULL, 0u);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb3), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t id3;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb3, &id3), NVMTL_N3D_OK);
    CHECK_EQ_U64(id3.seq, 2u);
    CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 2u, NVMTL_N3D_ERR_TIMEOUT), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb3, &state), NVMTL_N3D_OK);
    CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_ERROR);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_status(cb3, &cst), NVMTL_N3D_OK);
    CHECK_EQ_INT(cst, NVMTL_N3D_ERR_TIMEOUT);
    CHECK_EQ_INT(f.notify.count, 3);
    CHECK_EQ_INT(f.notify.status[2], NVMTL_N3D_ERR_TIMEOUT);
    CHECK_EQ_U64(f.notify.id[2].seq, 2u);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb3), NVMTL_N3D_OK);

    /* Destruction order and staleness. */
    nvmtl_n3d_cmdbuf_handle_t cb4 = make_cb(&f);
    CHECK_EQ_INT(nvmtl_n3d_queue_destroy(f.queue), NVMTL_N3D_ERR_BUSY);
    CHECK_EQ_INT(nvmtl_n3d_device_destroy(f.dev), NVMTL_N3D_ERR_BUSY);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb4), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_queue_destroy(f.queue), NVMTL_N3D_OK);
    f.queue = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_device_destroy(f.dev), NVMTL_N3D_OK);
    f.dev = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_device_destroy(f.dev), NVMTL_N3D_ERR_INVALID); /* zero handle */
    fixture_fini(&f); /* destroys only mock mutex */
}

/* ---- Test 2: 3E/3F validation failures, capacity, retain rollback --------------------------------------------- */

static void test_validation_and_capacity(void)
{
    fixture_t f;
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_COMPUTE, 0u, 1));
    nvmtl_n3d_cmdbuf_state_t state;

    /* Plan validate rejection propagates as UNSUPPORTED and never retains. */
    {
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        f.plan.validate_fail = 1;
        nvmtl_n3d_record_desc_t d;
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        d.plan = nvmtl_n3d_resource_handle_make(1u, 1u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_ERR_UNSUPPORTED);
        f.plan.validate_fail = 0;
        CHECK_EQ_INT(f.plan.retain_calls, 0);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_UNSUPPORTED);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_UNSUPPORTED);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb, &state), NVMTL_N3D_OK);
        CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_ERROR);
        CHECK_EQ_INT(f.sub.calls, 0);
        CHECK_EQ_INT(f.notify.count, 1);
        CHECK_EQ_INT(f.notify.status[0], NVMTL_N3D_ERR_UNSUPPORTED);
        CHECK_EQ_U64(f.plan.last_kind, NVMTL_NATIVE_QUEUE_COMPUTE);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }

    /* Resource validate rejection propagates its status and never retains. */
    {
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        f.res.validate_fail = 1;
        nvmtl_n3d_resource_handle_t res = nvmtl_n3d_resource_handle_make(2u, 2u);
        nvmtl_n3d_record_desc_t d;
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        d.plan = nvmtl_n3d_resource_handle_make(1u, 1u);
        d.resources = &res;
        d.resource_count = 1u;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_ERR_STALE);
        f.res.validate_fail = 0;
        CHECK_EQ_INT(f.plan.retain_calls, 0);
        CHECK_EQ_INT(f.res.retain_calls, 0);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_STALE);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_STALE);
        CHECK_EQ_INT(f.sub.calls, 0);
        CHECK_EQ_INT(f.notify.count, 2);
        CHECK_EQ_INT(f.notify.status[1], NVMTL_N3D_ERR_STALE);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }

    /* Malformed plan/resource handles poison the command buffer. */
    {
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        nvmtl_n3d_record_desc_t d;
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        d.plan = 0u;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_ERR_INVALID);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_INVALID);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_INVALID);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);

        cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        nvmtl_n3d_resource_handle_t bad_res = 0x0000000100000000ull; /* index == 0 */
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        d.plan = nvmtl_n3d_resource_handle_make(1u, 0u);
        d.resources = &bad_res;
        d.resource_count = 1u;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_ERR_INVALID);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_INVALID);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_INVALID);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }

    /* Resource retain rollback releases earlier resources and the retained plan exactly once. */
    {
        int plan_ret_before = f.plan.retain_calls;
        int plan_rel_before = f.plan.release_calls;
        int res_rel_before = f.res.release_calls;
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        f.res.fail_retain_at = f.res.retain_attempts + 2; /* second resource in this record fails */
        nvmtl_n3d_resource_handle_t res[3];
        res[0] = nvmtl_n3d_resource_handle_make(3u, 1u);
        res[1] = nvmtl_n3d_resource_handle_make(3u, 2u);
        res[2] = nvmtl_n3d_resource_handle_make(3u, 3u);
        nvmtl_n3d_record_desc_t d;
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        d.plan = nvmtl_n3d_resource_handle_make(4u, 4u);
        d.resources = res;
        d.resource_count = 3u;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_ERR_INVALID);
        f.res.fail_retain_at = 0;
        CHECK_EQ_INT(f.plan.retain_calls, plan_ret_before + 1);
        CHECK_EQ_INT(f.plan.release_calls, plan_rel_before + 1);
        CHECK_EQ_INT(f.res.release_calls, res_rel_before + 1);
        CHECK_EQ_INT(f.plan.active_plans, 0);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_INVALID);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_INVALID);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }

    /* Record capacity overflow and per-cmdbuf resource capacity overflow. */
    {
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        nvmtl_n3d_resource_handle_t res[NVMTL_N3D_MAX_RESOURCES + 1u];
        for (uint32_t i = 0u; i < NVMTL_N3D_MAX_RESOURCES + 1u; i++)
            res[i] = nvmtl_n3d_resource_handle_make(1u, i);
        nvmtl_n3d_record_desc_t d;
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        d.plan = nvmtl_n3d_resource_handle_make(1u, 100u);
        d.resources = res;
        d.resource_count = NVMTL_N3D_MAX_RESOURCES + 1u;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_ERR_OVERFLOW);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_OVERFLOW);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_OVERFLOW);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }
    {
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        nvmtl_n3d_record_desc_t d;
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        for (uint32_t i = 0u; i < NVMTL_N3D_MAX_RECORDS; i++) {
            d.plan = nvmtl_n3d_resource_handle_make(1u, i);
            CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_OK);
        }
        d.plan = nvmtl_n3d_resource_handle_make(1u, NVMTL_N3D_MAX_RECORDS);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_ERR_OVERFLOW);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_OVERFLOW);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_OVERFLOW);
        CHECK_EQ_INT(f.plan.active_plans, 0); /* released on terminal error */
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }

    fixture_fini(&f);
}

/* ---- Test 3: injected provider failures, backpressure, device loss, sync completion --------------------------- */

static void test_submit_failures_backpressure_loss(void)
{
    fixture_t f;
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_GFX, 0u, 1));
    nvmtl_n3d_cmdbuf_state_t state;

    /* Provider failure rolls back the sequence and notifies with seq 0. */
    {
        mock_submit_set(&f.sub, SUBMIT_MODE_FAIL, (int)NVMTL_N3D_ERR_TRANSPORT, 0);
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        record_one(cb, 2u, 1u, 55u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_TRANSPORT);
        CHECK_EQ_U64(id.seq, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb, &state), NVMTL_N3D_OK);
        CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_ERROR);
        nvmtl_n3d_status_t cst;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_status(cb, &cst), NVMTL_N3D_OK);
        CHECK_EQ_INT(cst, NVMTL_N3D_ERR_TRANSPORT);
        CHECK_EQ_INT(f.notify.count, 1);
        CHECK_EQ_INT(f.notify.status[0], NVMTL_N3D_ERR_TRANSPORT);
        CHECK_EQ_U64(f.notify.id[0].seq, 0u);
        CHECK_EQ_U64(f.notify.id[0].queue_id, f.queue);
        CHECK_EQ_INT(f.plan.active_plans, 0);
        nvmtl_n3d_queue_info_t qi;
        CHECK_EQ_INT(nvmtl_n3d_queue_info(f.queue, &qi), NVMTL_N3D_OK);
        CHECK_EQ_U64(qi.last_submitted_seq, 0u);
        CHECK_EQ_U64(qi.in_flight, 0u);
        CHECK_EQ_U64(qi.submitted_count, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }

    /* Sequence is reusable after rejection; unknown positive provider code normalizes to TRANSPORT. */
    {
        mock_submit_set(&f.sub, SUBMIT_MODE_FAIL, 9, 0);
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        record_one(cb, 2u, 1u, 56u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_TRANSPORT);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
        mock_submit_set(&f.sub, SUBMIT_MODE_OK, 0, 0);
        cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        record_one(cb, 2u, 2u, 57u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_OK);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_OK);
        CHECK_EQ_U64(id.seq, 1u); /* sequence 1 after two rejected attempts */
        CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, id.seq, NVMTL_N3D_OK), NVMTL_N3D_OK);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }

    fixture_fini(&f);

    /* Backpressure: max_in_flight=1 keeps a rejected commit RECORDED and retryable. */
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_GFX, 1u, 1));
    {
        nvmtl_n3d_cmdbuf_handle_t a = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(a), NVMTL_N3D_OK);
        record_one(a, 1u, 1u, 1u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(a), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t ida;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(a, &ida), NVMTL_N3D_OK);
        CHECK_EQ_U64(ida.seq, 1u);

        nvmtl_n3d_cmdbuf_handle_t b = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(b), NVMTL_N3D_OK);
        record_one(b, 1u, 2u, 2u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(b), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t idb;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(b, &idb), NVMTL_N3D_ERR_BUSY);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(b, &state), NVMTL_N3D_OK);
        CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_RECORDED);
        CHECK_EQ_INT(f.sub.calls, 1);
        CHECK_EQ_INT(f.notify.count, 0);

        /* Destroying pending cb defers release and keeps queue busy. */
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(a), NVMTL_N3D_OK);
        CHECK_EQ_INT(nvmtl_n3d_queue_destroy(f.queue), NVMTL_N3D_ERR_BUSY);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(a), NVMTL_N3D_ERR_STALE);
        mock_submit_set(&f.sub, SUBMIT_MODE_OK, 0, 0);
        CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 1u, NVMTL_N3D_OK), NVMTL_N3D_OK);
        CHECK_EQ_INT(f.notify.count, 1);
        CHECK_EQ_U64(f.notify.cb[0], a); /* original handle reported even though stale */
        CHECK_EQ_INT(f.notify.id[0].seq, 1u);

        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(b, &idb), NVMTL_N3D_OK);
        CHECK_EQ_U64(idb.seq, 2u);
        CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 2u, NVMTL_N3D_OK), NVMTL_N3D_OK);
        CHECK_EQ_INT(f.notify.count, 2);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(b), NVMTL_N3D_OK);
    }
    fixture_fini(&f);

    /* Synchronous completion inside submit callback (success and failure). */
    for (int variant = 0; variant < 2; variant++) {
        CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_COMPUTE, 0u, 1));
        if (variant == 0) mock_submit_set(&f.sub, SUBMIT_MODE_SYNC_OK, 0, 0);
        else mock_submit_set(&f.sub, SUBMIT_MODE_SYNC_FAIL, 0, (int)NVMTL_N3D_ERR_TIMEOUT);
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        record_one(cb, 6u, 6u, 66u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t id;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_OK);
        CHECK_EQ_U64(id.seq, 1u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb, &state), NVMTL_N3D_OK);
        CHECK_EQ_INT(state, variant == 0 ? NVMTL_N3D_CMDBUF_STATE_COMPLETED
                                         : NVMTL_N3D_CMDBUF_STATE_ERROR);
        CHECK_EQ_INT(f.notify.count, 1);
        CHECK_EQ_INT(f.notify.status[0], variant == 0 ? NVMTL_N3D_OK : NVMTL_N3D_ERR_TIMEOUT);
        CHECK_EQ_U64(f.notify.id[0].seq, 1u);
        CHECK_EQ_INT(f.plan.active_plans, 0);
        nvmtl_n3d_submission_id_t dup;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &dup), NVMTL_N3D_ERR_STATE);
        CHECK_EQ_INT(f.sub.calls, 1);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
        fixture_fini(&f);
    }

    /* Provider returning DEVICE_LOST rolls back current submit, latches device loss and fails earlier pending. */
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_GFX, 0u, 1));
    {
        nvmtl_n3d_cmdbuf_handle_t a = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(a), NVMTL_N3D_OK);
        record_one(a, 1u, 1u, 1u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(a), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t ida;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(a, &ida), NVMTL_N3D_OK);
        CHECK_EQ_U64(ida.seq, 1u);

        nvmtl_n3d_cmdbuf_handle_t c = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(c), NVMTL_N3D_OK);
        record_one(c, 1u, 2u, 2u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(c), NVMTL_N3D_OK);

        mock_submit_set(&f.sub, SUBMIT_MODE_FAIL, (int)NVMTL_N3D_ERR_DEVICE_LOST, 0);
        nvmtl_n3d_cmdbuf_handle_t b = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(b), NVMTL_N3D_OK);
        record_one(b, 1u, 3u, 3u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(b), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t idb;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(b, &idb), NVMTL_N3D_ERR_DEVICE_LOST);
        CHECK_EQ_U64(idb.seq, 0u);
        /* b failed first (seq 0), then pending a failed on latch (seq 1). */
        CHECK_EQ_INT(f.notify.count, 2);
        CHECK_EQ_INT(f.notify.status[0], NVMTL_N3D_ERR_DEVICE_LOST);
        CHECK_EQ_U64(f.notify.id[0].seq, 0u);
        CHECK_EQ_U64(f.notify.cb[0], b);
        CHECK_EQ_INT(f.notify.status[1], NVMTL_N3D_ERR_DEVICE_LOST);
        CHECK_EQ_U64(f.notify.id[1].seq, 1u);
        CHECK_EQ_U64(f.notify.cb[1], a);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(a, &state), NVMTL_N3D_OK);
        CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_ERROR);
        nvmtl_n3d_status_t lost = NVMTL_N3D_OK;
        CHECK_EQ_INT(nvmtl_n3d_device_lost_status(f.dev, &lost), NVMTL_N3D_OK);
        CHECK_EQ_INT(lost, NVMTL_N3D_ERR_DEVICE_LOST);
        CHECK_EQ_INT(nvmtl_n3d_device_latch_lost(f.dev, NVMTL_N3D_ERR_DEVICE_LOST), NVMTL_N3D_OK);
        CHECK_EQ_INT(f.notify.count, 2); /* idempotent */
        /* Pre-existing recorded cb commits into lost device without provider call. */
        int calls_before = f.sub.calls;
        nvmtl_n3d_submission_id_t idc;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(c, &idc), NVMTL_N3D_ERR_DEVICE_LOST);
        CHECK_EQ_INT(f.sub.calls, calls_before);
        CHECK_EQ_INT(f.notify.count, 3);
        CHECK_EQ_U64(f.notify.id[2].seq, 0u);
        /* New work is refused on the lost device. */
        nvmtl_n3d_queue_handle_t q2 = NVMTL_N3D_HANDLE_NONE;
        nvmtl_n3d_queue_config_t qcfg;
        memset(&qcfg, 0, sizeof(qcfg));
        qcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
        qcfg.struct_size = (uint32_t)sizeof(qcfg);
        qcfg.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
        CHECK_EQ_INT(nvmtl_n3d_queue_create(f.dev, &qcfg, &q2, NULL, 0u), NVMTL_N3D_ERR_DEVICE_LOST);
        nvmtl_n3d_cmdbuf_handle_t c2 = NVMTL_N3D_HANDLE_NONE;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(f.queue, 0u, &c2, NULL, 0u), NVMTL_N3D_ERR_DEVICE_LOST);
        CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 2u, NVMTL_N3D_OK), NVMTL_N3D_ERR_STATE);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(a), NVMTL_N3D_OK);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(b), NVMTL_N3D_OK);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(c), NVMTL_N3D_OK);
        nvmtl_n3d_stats_t stats;
        CHECK_EQ_INT(nvmtl_n3d_device_stats(f.dev, &stats), NVMTL_N3D_OK);
        CHECK_EQ_U64(stats.failed_on_lost, 1u);
        CHECK_EQ_U64(stats.device_lost_latches, 1u);
    }
    fixture_fini(&f);

    /* Completion reporting DEVICE_LOST latches and fails remaining pending in FIFO order. */
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_GFX, 0u, 1));
    {
        nvmtl_n3d_cmdbuf_handle_t a = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(a), NVMTL_N3D_OK);
        record_one(a, 1u, 1u, 1u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(a), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t ida;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(a, &ida), NVMTL_N3D_OK);
        nvmtl_n3d_cmdbuf_handle_t b = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(b), NVMTL_N3D_OK);
        record_one(b, 1u, 2u, 2u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(b), NVMTL_N3D_OK);
        nvmtl_n3d_submission_id_t idb;
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(b, &idb), NVMTL_N3D_OK);
        CHECK_EQ_U64(idb.seq, 2u);
        CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 1u, NVMTL_N3D_ERR_DEVICE_LOST), NVMTL_N3D_OK);
        CHECK_EQ_INT(f.notify.count, 2);
        CHECK_EQ_INT(f.notify.status[0], NVMTL_N3D_ERR_DEVICE_LOST);
        CHECK_EQ_U64(f.notify.id[0].seq, 1u);
        CHECK_EQ_INT(f.notify.status[1], NVMTL_N3D_ERR_DEVICE_LOST);
        CHECK_EQ_U64(f.notify.id[1].seq, 2u);
        CHECK_EQ_U64(f.notify.cb[1], b);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(b, &state), NVMTL_N3D_OK);
        CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_ERROR);
        nvmtl_n3d_queue_info_t qi;
        CHECK_EQ_INT(nvmtl_n3d_queue_info(f.queue, &qi), NVMTL_N3D_OK);
        CHECK_EQ_U64(qi.in_flight, 0u);
        CHECK_EQ_U64(qi.last_completed_seq, 2u);
        CHECK_EQ_U64(qi.failed_count, 2u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(a), NVMTL_N3D_OK);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(b), NVMTL_N3D_OK);
    }
    fixture_fini(&f);
}

/* ---- Test 4: config validation, optional layers disabled, cmdbuf_fail, lost before commit ---------------------- */

static void test_config_and_fail_api(void)
{
    mock_submit_t sub;
    mock_plan_t plan;
    mock_res_t res;
    mock_notify_t notify;
    mock_submit_init(&sub);
    memset(&plan, 0, sizeof(plan));
    memset(&res, 0, sizeof(res));
    memset(&notify, 0, sizeof(notify));
    char err[256];
    nvmtl_n3d_device_handle_t dev = NVMTL_N3D_HANDLE_NONE;

    nvmtl_n3d_device_config_t cfg;
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    CHECK_EQ_INT(nvmtl_n3d_device_create(NULL, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, NULL, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    cfg.abi_version = 2u;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    cfg.struct_size = 4u;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    cfg.flags = 1u;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    cfg.reserved[2] = 1u;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    cfg.submit.submit = NULL;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    cfg.submit.abi_version = 3u;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    cfg.submit.struct_size = 8u;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    cfg.submit.reserved[0] = 1u;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    /* Optional plan table malformed: retain without release. */
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 1);
    cfg.plan.release = NULL;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 1);
    cfg.plan.validate = NULL;
    cfg.plan.retain = NULL;
    cfg.plan.release = NULL;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 1);
    cfg.plan.abi_version = 9u;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 1);
    cfg.resource.retain = NULL;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 1);
    cfg.notify.on_terminal = NULL;
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    CHECK(err[0] != '\0');
    CHECK_EQ_U64(dev, 0u);

    /* Optional layers disabled: record/commit still work with shape-only handle validation. */
    fill_device_cfg(&cfg, &sub, &plan, &res, &notify, 0);
    CHECK_EQ_INT(nvmtl_n3d_device_create(&cfg, &dev, err, sizeof(err)), NVMTL_N3D_OK);
    CHECK(nvmtl_n3d_handle_is_valid(dev));
    nvmtl_n3d_queue_config_t qcfg;
    memset(&qcfg, 0, sizeof(qcfg));
    qcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    qcfg.struct_size = (uint32_t)sizeof(qcfg);
    qcfg.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    qcfg.max_in_flight = NVMTL_N3D_MAX_IN_FLIGHT_LIMIT + 1u;
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(dev, &qcfg, &q, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    qcfg.max_in_flight = 8u;
    qcfg.queue_kind = NVMTL_NATIVE_QUEUE_COUNT;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(dev, &qcfg, &q, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    qcfg.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
    qcfg.flags = 1u;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(dev, &qcfg, &q, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    qcfg.flags = 0u;
    qcfg.abi_version = 2u;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(dev, &qcfg, &q, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    qcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    qcfg.struct_size = 4u;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(dev, &qcfg, &q, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    qcfg.struct_size = (uint32_t)sizeof(qcfg);
    qcfg.reserved[1] = 1u;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(dev, &qcfg, &q, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    qcfg.reserved[1] = 0u;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(dev, &qcfg, &q, err, sizeof(err)), NVMTL_N3D_OK);
    CHECK(nvmtl_n3d_handle_is_valid(q));

    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 1u, &cb, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 0u, NULL, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(dev, 0u, &cb, err, sizeof(err)), NVMTL_N3D_ERR_STALE); /* wrong kind */
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof(err)), NVMTL_N3D_OK);

    /* fail() API validation and early propagation. */
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_fail(cb, NVMTL_N3D_OK), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_fail(cb, (nvmtl_n3d_status_t)99), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_fail(cb, NVMTL_N3D_ERR_TIMEOUT), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_fail(cb, NVMTL_N3D_ERR_TRANSPORT), NVMTL_N3D_OK); /* first error wins */
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    nvmtl_n3d_record_desc_t d;
    memset(&d, 0, sizeof(d));
    d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    d.struct_size = (uint32_t)sizeof(d);
    d.plan = nvmtl_n3d_resource_handle_make(1u, 0u);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_record(cb, &d), NVMTL_N3D_ERR_TIMEOUT);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_TIMEOUT);
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_TIMEOUT);
    nvmtl_n3d_cmdbuf_state_t fail_state = NVMTL_N3D_CMDBUF_STATE_CREATED;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb, &fail_state), NVMTL_N3D_OK);
    CHECK_EQ_INT(fail_state, NVMTL_N3D_CMDBUF_STATE_ERROR);
    CHECK_EQ_INT(sub.calls, 0);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_fail(cb, NVMTL_N3D_ERR_TRANSPORT), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_queue_destroy(q), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_device_destroy(dev), NVMTL_N3D_OK);
    mock_submit_destroy(&sub);
}

/* ---- Test 5: concurrency (shared queue FIFO, repeated commit race, destroy race, create/destroy churn) --------- */

static _Atomic int g_start_flag;

static void wait_start(void)
{
    while (atomic_load(&g_start_flag) == 0) sched_yield();
}

typedef struct {
    fixture_t *f;
    nvmtl_n3d_cmdbuf_handle_t cb;
    nvmtl_n3d_status_t result;
    nvmtl_n3d_submission_id_t id;
} commit_race_arg_t;

static void *commit_race_thread(void *arg)
{
    commit_race_arg_t *a = (commit_race_arg_t *)arg;
    wait_start();
    a->result = nvmtl_n3d_cmdbuf_commit(a->cb, &a->id);
    return NULL;
}

typedef struct {
    nvmtl_n3d_cmdbuf_handle_t cb;
    nvmtl_n3d_status_t result;
} destroy_race_arg_t;

static void *destroy_race_thread(void *arg)
{
    destroy_race_arg_t *a = (destroy_race_arg_t *)arg;
    wait_start();
    a->result = nvmtl_n3d_cmdbuf_destroy(a->cb);
    return NULL;
}

typedef struct {
    fixture_t *f;
    int thread_index;
    int iterations;
    nvmtl_n3d_cmdbuf_handle_t cbs[24];
    int failures;
} shared_commit_arg_t;

static void *shared_commit_thread(void *arg)
{
    shared_commit_arg_t *a = (shared_commit_arg_t *)arg;
    wait_start();
    for (int i = 0; i < a->iterations; i++) {
        nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
        if (nvmtl_n3d_cmdbuf_create(a->f->queue, 0u, &cb, NULL, 0u) != NVMTL_N3D_OK) {
            a->failures++; continue;
        }
        nvmtl_n3d_record_desc_t d;
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        d.plan = nvmtl_n3d_resource_handle_make((uint32_t)(a->thread_index + 1),
                                                (uint32_t)(i + 1));
        d.payload = ((uint64_t)(uint32_t)a->thread_index << 32) | (uint64_t)(uint32_t)i;
        nvmtl_n3d_submission_id_t id;
        if (nvmtl_n3d_cmdbuf_begin(cb) != NVMTL_N3D_OK ||
            nvmtl_n3d_cmdbuf_record(cb, &d) != NVMTL_N3D_OK ||
            nvmtl_n3d_cmdbuf_end(cb) != NVMTL_N3D_OK ||
            nvmtl_n3d_cmdbuf_commit(cb, &id) != NVMTL_N3D_OK || id.seq == 0u || id.queue_id == 0u) {
            a->failures++;
            (void)nvmtl_n3d_cmdbuf_destroy(cb);
            continue;
        }
        a->cbs[i] = cb;
    }
    return NULL;
}

typedef struct {
    fixture_t *f;
    int thread_index;
    int iterations;
    int failures;
} churn_arg_t;

static void *churn_thread(void *arg)
{
    churn_arg_t *a = (churn_arg_t *)arg;
    wait_start();
    for (int i = 0; i < a->iterations; i++) {
        nvmtl_n3d_queue_config_t qcfg;
        memset(&qcfg, 0, sizeof(qcfg));
        qcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
        qcfg.struct_size = (uint32_t)sizeof(qcfg);
        qcfg.queue_kind = (i % 2 == 0) ? NVMTL_NATIVE_QUEUE_GFX : NVMTL_NATIVE_QUEUE_COMPUTE;
        nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
        if (nvmtl_n3d_queue_create(a->f->dev, &qcfg, &q, NULL, 0u) != NVMTL_N3D_OK) {
            a->failures++; continue;
        }
        nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
        nvmtl_n3d_record_desc_t d;
        memset(&d, 0, sizeof(d));
        d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
        d.struct_size = (uint32_t)sizeof(d);
        d.plan = nvmtl_n3d_resource_handle_make((uint32_t)(a->thread_index + 1),
                                                (uint32_t)(i + 1));
        nvmtl_n3d_submission_id_t id;
        if (nvmtl_n3d_cmdbuf_create(q, 0u, &cb, NULL, 0u) != NVMTL_N3D_OK ||
            nvmtl_n3d_cmdbuf_begin(cb) != NVMTL_N3D_OK ||
            nvmtl_n3d_cmdbuf_record(cb, &d) != NVMTL_N3D_OK ||
            nvmtl_n3d_cmdbuf_end(cb) != NVMTL_N3D_OK ||
            nvmtl_n3d_cmdbuf_commit(cb, &id) != NVMTL_N3D_OK || id.seq != 1u) {
            a->failures++;
            (void)nvmtl_n3d_cmdbuf_destroy(cb);
            (void)nvmtl_n3d_queue_destroy(q);
            continue;
        }
        if (nvmtl_n3d_queue_destroy(q) != NVMTL_N3D_ERR_BUSY) a->failures++;
        if (nvmtl_n3d_queue_complete(q, 1u, NVMTL_N3D_OK) != NVMTL_N3D_OK) a->failures++;
        if (nvmtl_n3d_cmdbuf_destroy(cb) != NVMTL_N3D_OK) a->failures++;
        if (nvmtl_n3d_queue_destroy(q) != NVMTL_N3D_OK) a->failures++;
    }
    return NULL;
}

static void test_concurrency(void)
{
    /* Shared queue concurrent commits: unique strictly increasing sequences, FIFO completion/notification. */
    fixture_t f;
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_GFX, 256u, 1));
    enum { NTHREADS = 4, NITER = 20, TOTAL = NTHREADS * NITER };
    shared_commit_arg_t args[NTHREADS];
    pthread_t threads[NTHREADS];
    memset(args, 0, sizeof(args));
    atomic_store(&g_start_flag, 0);
    for (int t = 0; t < NTHREADS; t++) {
        args[t].f = &f;
        args[t].thread_index = t;
        args[t].iterations = NITER;
        CHECK_EQ_INT(pthread_create(&threads[t], NULL, shared_commit_thread, &args[t]), 0);
    }
    atomic_store(&g_start_flag, 1);
    for (int t = 0; t < NTHREADS; t++) {
        CHECK_EQ_INT(pthread_join(threads[t], NULL), 0);
        CHECK_EQ_INT(args[t].failures, 0);
    }
    CHECK_EQ_INT(f.sub.calls, TOTAL);
    CHECK_EQ_INT(f.notify.count, 0);
    CHECK_EQ_INT(f.plan.active_plans, TOTAL);
    for (int i = 0; i < TOTAL; i++) {
        CHECK_EQ_U64(f.sub.seq[i], (uint64_t)(i + 1));
        CHECK_EQ_U64(f.sub.queue_id[i], (uint64_t)f.queue);
        if (i > 0) CHECK(f.sub.seq[i] > f.sub.seq[i - 1]);
    }
    for (int s = 1; s <= TOTAL; s++) {
        CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, (uint64_t)s, NVMTL_N3D_OK), NVMTL_N3D_OK);
        CHECK_EQ_INT(f.notify.count, s);
        CHECK_EQ_U64(f.notify.id[s - 1].seq, (uint64_t)s);
        CHECK_EQ_INT(f.notify.status[s - 1], NVMTL_N3D_OK);
    }
    CHECK_EQ_INT(f.plan.active_plans, 0);
    for (int t = 0; t < NTHREADS; t++) {
        for (int i = 0; i < NITER; i++) {
            nvmtl_n3d_cmdbuf_state_t st;
            CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(args[t].cbs[i], &st), NVMTL_N3D_OK);
            CHECK_EQ_INT(st, NVMTL_N3D_CMDBUF_STATE_COMPLETED);
            CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(args[t].cbs[i]), NVMTL_N3D_OK);
        }
    }
    CHECK_EQ_INT(f.notify.count, TOTAL);
    fixture_fini(&f);

    /* Concurrent repeated commit of a single command buffer: exactly one wins. */
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_COMPUTE, 0u, 1));
    {
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
        record_one(cb, 2u, 2u, 77u, NULL, 0u);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_OK);
        commit_race_arg_t ra[NTHREADS];
        pthread_t th[NTHREADS];
        atomic_store(&g_start_flag, 0);
        for (int t = 0; t < NTHREADS; t++) {
            memset(&ra[t], 0, sizeof(ra[t]));
            ra[t].f = &f;
            ra[t].cb = cb;
            ra[t].result = NVMTL_N3D_ERR_INVALID;
            CHECK_EQ_INT(pthread_create(&th[t], NULL, commit_race_thread, &ra[t]), 0);
        }
        atomic_store(&g_start_flag, 1);
        int ok = 0, state_err = 0;
        uint64_t winning_seq = 0;
        for (int t = 0; t < NTHREADS; t++) {
            CHECK_EQ_INT(pthread_join(th[t], NULL), 0);
            if (ra[t].result == NVMTL_N3D_OK) {
                ok++;
                winning_seq = ra[t].id.seq;
                CHECK_EQ_U64(ra[t].id.queue_id, f.queue);
            } else if (ra[t].result == NVMTL_N3D_ERR_STATE) {
                state_err++;
            }
        }
        CHECK_EQ_INT(ok, 1);
        CHECK_EQ_INT(state_err, NTHREADS - 1);
        CHECK_EQ_U64(winning_seq, 1u);
        CHECK_EQ_INT(f.sub.calls, 1);
        CHECK_EQ_U64(f.notify.count, 0u);
        CHECK_EQ_INT(nvmtl_n3d_queue_complete(f.queue, 1u, NVMTL_N3D_OK), NVMTL_N3D_OK);
        CHECK_EQ_INT(f.notify.count, 1);
        CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);
    }
    fixture_fini(&f);

    /* Concurrent destroy of the same command buffer: exactly one OK. */
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_GFX, 0u, 1));
    {
        nvmtl_n3d_cmdbuf_handle_t cb = make_cb(&f);
        destroy_race_arg_t da[NTHREADS];
        pthread_t th[NTHREADS];
        atomic_store(&g_start_flag, 0);
        for (int t = 0; t < NTHREADS; t++) {
            da[t].cb = cb;
            da[t].result = NVMTL_N3D_OK;
            CHECK_EQ_INT(pthread_create(&th[t], NULL, destroy_race_thread, &da[t]), 0);
        }
        atomic_store(&g_start_flag, 1);
        int ok = 0, stale = 0;
        for (int t = 0; t < NTHREADS; t++) {
            CHECK_EQ_INT(pthread_join(th[t], NULL), 0);
            if (da[t].result == NVMTL_N3D_OK) ok++;
            else if (da[t].result == NVMTL_N3D_ERR_STALE) stale++;
        }
        CHECK_EQ_INT(ok, 1);
        CHECK_EQ_INT(stale, NTHREADS - 1);
    }
    fixture_fini(&f);

    /* Concurrent queue/cmdbuf create -> commit -> complete -> destroy churn on one device. */
    CHECK(fixture_init(&f, NVMTL_NATIVE_QUEUE_GFX, 0u, 1));
    {
        /* Drop fixture's own queue so only workers use the device. */
        CHECK_EQ_INT(nvmtl_n3d_queue_destroy(f.queue), NVMTL_N3D_OK);
        f.queue = NVMTL_N3D_HANDLE_NONE;
        churn_arg_t ca[NTHREADS];
        pthread_t th[NTHREADS];
        atomic_store(&g_start_flag, 0);
        for (int t = 0; t < NTHREADS; t++) {
            memset(&ca[t], 0, sizeof(ca[t]));
            ca[t].f = &f;
            ca[t].thread_index = t;
            ca[t].iterations = 25;
            CHECK_EQ_INT(pthread_create(&th[t], NULL, churn_thread, &ca[t]), 0);
        }
        atomic_store(&g_start_flag, 1);
        for (int t = 0; t < NTHREADS; t++) {
            CHECK_EQ_INT(pthread_join(th[t], NULL), 0);
            CHECK_EQ_INT(ca[t].failures, 0);
        }
        CHECK_EQ_INT(f.sub.calls, 100);
        CHECK_EQ_INT(f.notify.count, 100);
        CHECK_EQ_INT(f.plan.active_plans, 0);
        for (int i = 0; i < 100; i++) {
            CHECK_EQ_INT(f.notify.status[i], NVMTL_N3D_OK);
            CHECK_EQ_U64(f.notify.id[i].seq, 1u);
            CHECK(nvmtl_n3d_handle_is_valid(f.notify.id[i].queue_id));
        }
    }
    fixture_fini(&f);
}

int main(void)
{
    test_state_machine_repeated_submit();
    test_validation_and_capacity();
    test_submit_failures_backpressure_loss();
    test_config_and_fail_api();
    test_concurrency();

    printf("Item331 native runtime core: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
