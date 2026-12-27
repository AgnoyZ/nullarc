/*
 * NullArc Item 331 - 2N standalone adapter real production module link test.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Links the runtime core + standalone adapter against the real pure-C
 * production nvmtl_native_device.c + nvmtl_native_cmdsched.c translation units
 * and drives them through the deterministic in-memory mock transport. Zero
 * GPU, IOKit, Vulkan/RADV, LLVM or live-system access; all execution is CPU
 * bookkeeping and simulated fence completion.
 */
#include "nvmtl_n3d_standalone_adapter.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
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

/* Minimal valid GFX11 PM4 Type-3 NOP: header + 1 payload dword. */
static const uint32_t k_nop_ib[2] = { 0xC0001000u, 0x00000000u };
static const uint32_t k_bad_ib[2] = { 0x00000000u, 0x00000000u }; /* type != 3 */

typedef struct {
    int encode_calls;
    int fail_encode;
    int malformed;
    int last_entry_count;
    uint64_t last_payload;
    uint64_t last_plan;
    uint64_t last_queue_id;
    uint64_t last_seq;
    uint64_t bo_handle;
    uint64_t bo_handles[1];
    uint32_t last_resource_count;
} encode_ctx_t;

static int encode_cb(void *ctx, const nvmtl_n3d_submit_request_t *req,
                     nvmtl_native_submit_desc *out_desc, char *err, size_t err_len)
{
    encode_ctx_t *e = (encode_ctx_t *)ctx;
    e->encode_calls++;
    if (req->entries && req->entry_count > 0u) {
        e->last_entry_count = (int)req->entry_count;
        e->last_payload = req->entries[0].payload;
        e->last_plan = req->entries[0].plan;
        e->last_resource_count = req->entries[0].resource_count;
    }
    e->last_queue_id = req->queue_id;
    e->last_seq = req->seq;
    if (e->fail_encode) {
        if (err && err_len > 0u) snprintf(err, err_len, "injected encode failure");
        return NVMTL_N3D_ERR_UNSUPPORTED;
    }
    memset(out_desc, 0, sizeof(*out_desc));
    out_desc->ib = e->malformed ? k_bad_ib : k_nop_ib;
    out_desc->ib_dwords = e->malformed ? 2u : 2u;
    if (e->bo_handle != 0u) {
        e->bo_handles[0] = e->bo_handle;
        out_desc->bo_handles = e->bo_handles;
        out_desc->n_bo_handles = 1u;
    }
    return 0;
}

typedef struct {
    int validate_calls;
    int retain_calls;
    int release_calls;
    int active;
} layer_plan_t;

static int lp_validate(void *ctx, nvmtl_n3d_plan_handle_t plan, nvmtl_native_queue_kind kind,
                       char *err, size_t err_len)
{
    layer_plan_t *p = (layer_plan_t *)ctx;
    (void)plan;
    (void)kind;
    (void)err;
    (void)err_len;
    p->validate_calls++;
    return 0;
}

static int lp_retain(void *ctx, nvmtl_n3d_plan_handle_t plan)
{
    layer_plan_t *p = (layer_plan_t *)ctx;
    (void)plan;
    p->retain_calls++;
    p->active++;
    return 0;
}

static void lp_release(void *ctx, nvmtl_n3d_plan_handle_t plan)
{
    layer_plan_t *p = (layer_plan_t *)ctx;
    (void)plan;
    p->release_calls++;
    p->active--;
}

typedef struct {
    int validate_calls;
    int retain_calls;
    int release_calls;
    int active;
} layer_res_t;

static int lr_validate(void *ctx, nvmtl_n3d_resource_handle_t res)
{
    layer_res_t *r = (layer_res_t *)ctx;
    r->validate_calls++;
    return nvmtl_n3d_resource_handle_is_valid(res) ? 0 : NVMTL_N3D_ERR_STALE;
}

static int lr_retain(void *ctx, nvmtl_n3d_resource_handle_t res)
{
    layer_res_t *r = (layer_res_t *)ctx;
    (void)res;
    r->retain_calls++;
    r->active++;
    return 0;
}

static void lr_release(void *ctx, nvmtl_n3d_resource_handle_t res)
{
    layer_res_t *r = (layer_res_t *)ctx;
    (void)res;
    r->release_calls++;
    r->active--;
}

typedef struct {
    int count;
    uint64_t cb[16];
    uint64_t queue_id[16];
    uint64_t seq[16];
    nvmtl_native_queue_kind kind[16];
    nvmtl_n3d_status_t status[16];
} notify_t;

static void notify_cb(void *ctx, nvmtl_n3d_cmdbuf_handle_t cb,
                      const nvmtl_n3d_submission_id_t *id,
                      nvmtl_native_queue_kind kind, nvmtl_n3d_status_t status)
{
    notify_t *n = (notify_t *)ctx;
    int i = n->count;
    if (i < 16) {
        n->cb[i] = cb;
        n->queue_id[i] = id ? id->queue_id : 0u;
        n->seq[i] = id ? id->seq : 0u;
        n->kind[i] = kind;
        n->status[i] = status;
    }
    n->count++;
}

static nvmtl_n3d_status_t make_cb(nvmtl_n3d_queue_handle_t q, nvmtl_n3d_cmdbuf_handle_t *out)
{
    nvmtl_n3d_status_t st = nvmtl_n3d_cmdbuf_create(q, 0u, out, NULL, 0u);
    if (st != NVMTL_N3D_OK) return st;
    st = nvmtl_n3d_cmdbuf_begin(*out);
    if (st != NVMTL_N3D_OK) return st;
    nvmtl_n3d_resource_handle_t res[2];
    res[0] = nvmtl_n3d_resource_handle_make(1u, 10u);
    res[1] = nvmtl_n3d_resource_handle_make(2u, 20u);
    nvmtl_n3d_record_desc_t d;
    memset(&d, 0, sizeof(d));
    d.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    d.struct_size = (uint32_t)sizeof(d);
    d.plan = nvmtl_n3d_resource_handle_make(4u, 40u);
    d.payload = 0xA1B2C3D4ull;
    d.resources = res;
    d.resource_count = 2u;
    st = nvmtl_n3d_cmdbuf_record(*out, &d);
    if (st != NVMTL_N3D_OK) return st;
    return nvmtl_n3d_cmdbuf_end(*out);
}

int main(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    nvmtl_native_transport_ops tops = nvmtl_native_mock_ops(&mock);
    nvmtl_native_device_config dcfg;
    nvmtl_native_device_config_init(&dcfg, tops);
    nvmtl_native_device *ndev = NULL;
    CHECK_EQ_INT(nvmtl_native_device_create(&dcfg, &ndev), NVMTL_NATIVE_OK);
    CHECK(ndev != NULL);
    if (!ndev) return 1;

    nvmtl_native_cmdsched_config scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.device = ndev;
    scfg.ring_slot_count = 8u;
    scfg.max_ib_dwords = 64u;
    scfg.max_pinned_bos = 8u;
    nvmtl_native_cmdsched *sched = NULL;
    CHECK_EQ_INT(nvmtl_native_cmdsched_create(&scfg, &sched), NVMTL_NATIVE_OK);
    CHECK(sched != NULL);
    if (!sched) return 1;

    /* One real device BO referenced by every encoded IB to exercise production pin/unpin. */
    uint64_t bo_handle = 0u;
    nvmtl_native_bo_info bo_info;
    CHECK_EQ_INT(nvmtl_native_device_bo_alloc(ndev, 4096u, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED,
                                              &bo_handle, &bo_info), NVMTL_NATIVE_OK);
    CHECK(bo_handle != 0u);
    CHECK(nvmtl_n3d_resource_handle_is_valid(bo_handle)); /* shared generation-tagged encoding */

    encode_ctx_t enc;
    memset(&enc, 0, sizeof(enc));
    enc.bo_handle = bo_handle;
    layer_plan_t lplan;
    layer_res_t lres;
    notify_t notify;
    memset(&lplan, 0, sizeof(lplan));
    memset(&lres, 0, sizeof(lres));
    memset(&notify, 0, sizeof(notify));

    nvmtl_n3d_standalone_adapter_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.abi_version = NVMTL_N3D_STANDALONE_ADAPTER_ABI_VERSION;
    acfg.struct_size = (uint32_t)sizeof(acfg);
    acfg.name = "item331-2n-test";
    acfg.cmdsched = sched;
    acfg.encode_ctx = &enc;
    acfg.encode = encode_cb;
    acfg.plan.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    acfg.plan.struct_size = (uint32_t)sizeof(acfg.plan);
    acfg.plan.name = "test-plan";
    acfg.plan.ctx = &lplan;
    acfg.plan.validate = lp_validate;
    acfg.plan.retain = lp_retain;
    acfg.plan.release = lp_release;
    acfg.resource.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    acfg.resource.struct_size = (uint32_t)sizeof(acfg.resource);
    acfg.resource.name = "test-resource";
    acfg.resource.ctx = &lres;
    acfg.resource.validate = lr_validate;
    acfg.resource.retain = lr_retain;
    acfg.resource.release = lr_release;
    acfg.notify.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    acfg.notify.struct_size = (uint32_t)sizeof(acfg.notify);
    acfg.notify.name = "test-notify";
    acfg.notify.ctx = &notify;
    acfg.notify.on_terminal = notify_cb;

    nvmtl_n3d_standalone_adapter_t *adapter = NULL;
    char err[256];
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_create(&acfg, &adapter, err, sizeof(err)),
                 NVMTL_N3D_OK);
    CHECK(adapter != NULL);
    if (!adapter) return 1;
    nvmtl_n3d_device_handle_t rdev = nvmtl_n3d_standalone_adapter_device(adapter);
    CHECK(nvmtl_n3d_handle_is_valid(rdev));

    /* Null/negative adapter config checks. */
    nvmtl_n3d_standalone_adapter_t *bad = NULL;
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_create(NULL, &bad, err, sizeof(err)),
                 NVMTL_N3D_ERR_INVALID);
    acfg.cmdsched = NULL;
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_create(&acfg, &bad, err, sizeof(err)),
                 NVMTL_N3D_ERR_INVALID);
    acfg.cmdsched = sched;
    acfg.encode = NULL;
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_create(&acfg, &bad, err, sizeof(err)),
                 NVMTL_N3D_ERR_INVALID);
    acfg.encode = encode_cb;
    acfg.abi_version = 99u;
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_create(&acfg, &bad, err, sizeof(err)),
                 NVMTL_N3D_ERR_INVALID);
    acfg.abi_version = NVMTL_N3D_STANDALONE_ADAPTER_ABI_VERSION;

    /* Queue create on the adapter device (GFX) and end-to-end commit -> production cmdsched submit -> poll. */
    nvmtl_n3d_queue_config_t qcfg;
    memset(&qcfg, 0, sizeof(qcfg));
    qcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    qcfg.struct_size = (uint32_t)sizeof(qcfg);
    qcfg.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    nvmtl_n3d_queue_handle_t gfxq = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(rdev, &qcfg, &gfxq, err, sizeof(err)), NVMTL_N3D_OK);
    nvmtl_n3d_cmdbuf_handle_t cb1 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(make_cb(gfxq, &cb1), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t id1;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb1, &id1), NVMTL_N3D_OK);
    CHECK_EQ_U64(id1.queue_id, (uint64_t)gfxq);
    CHECK_EQ_U64(id1.seq, 1u);
    CHECK_EQ_INT(enc.encode_calls, 1);
    CHECK_EQ_U64(enc.last_queue_id, id1.queue_id);
    CHECK_EQ_U64(enc.last_seq, 1u);
    CHECK_EQ_U64(enc.last_plan, nvmtl_n3d_resource_handle_make(4u, 40u));
    CHECK_EQ_U64(enc.last_payload, 0xA1B2C3D4ull);
    CHECK_EQ_INT(enc.last_entry_count, 1);
    CHECK_EQ_INT(enc.last_resource_count, 2);
    CHECK_EQ_INT(lplan.validate_calls, 1);
    CHECK_EQ_INT(lplan.retain_calls, 1);
    CHECK_EQ_INT(lplan.active, 1);
    CHECK_EQ_INT(lres.validate_calls, 2);
    CHECK_EQ_INT(lres.retain_calls, 2);
    CHECK_EQ_INT(lres.active, 2);
    CHECK_EQ_INT(notify.count, 0);

    nvmtl_native_cmdsched_stats sstats;
    nvmtl_native_cmdsched_get_stats(sched, &sstats);
    CHECK_EQ_U64(sstats.submits_ok, 1u);
    CHECK_EQ_U64(sstats.submits_rejected, 0u);
    CHECK_EQ_U64(sstats.pins_acquired, 1u);
    CHECK_EQ_U64(mock.total_submits, 1u);
    const nvmtl_native_mock_submit *ms = nvmtl_native_mock_submit_nth(&mock, 0u);
    CHECK(ms != NULL);
    if (ms) {
        CHECK_EQ_INT(ms->queue_kind, NVMTL_NATIVE_QUEUE_GFX);
        CHECK_EQ_U64(ms->ib_dwords, 10u); /* 2 user dwords + 8-dword EOP RELEASE_MEM */
        CHECK_EQ_U64(ms->fence_seq, 1u);
    }
    nvmtl_n3d_cmdbuf_state_t st1 = NVMTL_N3D_CMDBUF_STATE_CREATED;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb1, &st1), NVMTL_N3D_OK);
    CHECK_EQ_INT(st1, NVMTL_N3D_CMDBUF_STATE_COMMITTED);

    CHECK_EQ_INT(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_GFX, 1u),
                 NVMTL_NATIVE_OK);
    nvmtl_native_poll_result pres;
    memset(&pres, 0, sizeof(pres));
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_poll(adapter, &pres), NVMTL_N3D_OK);
    CHECK_EQ_INT(pres.gfx_retired, 1);
    CHECK_EQ_INT(pres.callbacks_invoked, 1);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb1, &st1), NVMTL_N3D_OK);
    CHECK_EQ_INT(st1, NVMTL_N3D_CMDBUF_STATE_COMPLETED);
    CHECK_EQ_INT(notify.count, 1);
    CHECK_EQ_INT(notify.status[0], NVMTL_N3D_OK);
    CHECK_EQ_U64(notify.cb[0], cb1);
    CHECK_EQ_U64(notify.seq[0], 1u);
    CHECK_EQ_INT(notify.kind[0], NVMTL_NATIVE_QUEUE_GFX);
    CHECK_EQ_INT(lplan.active, 0);
    CHECK_EQ_INT(lplan.release_calls, 1);
    CHECK_EQ_INT(lres.active, 0);
    CHECK_EQ_INT(lres.release_calls, 2);
    nvmtl_native_cmdsched_get_stats(sched, &sstats);
    CHECK_EQ_U64(sstats.completed_submissions, 1u);
    CHECK_EQ_U64(sstats.callbacks_invoked, 1u);
    CHECK_EQ_U64(sstats.pins_released, 1u);

    /* Repeated commit on completed cb: rejected, no second production submit. */
    nvmtl_n3d_submission_id_t dup;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb1, &dup), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(enc.encode_calls, 1);
    CHECK_EQ_U64(mock.total_submits, 1u);

    /* Compute queue path + adapter poll. */
    qcfg.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
    nvmtl_n3d_queue_handle_t compq = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(rdev, &qcfg, &compq, err, sizeof(err)), NVMTL_N3D_OK);
    nvmtl_n3d_cmdbuf_handle_t cb2 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(make_cb(compq, &cb2), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t id2;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb2, &id2), NVMTL_N3D_OK);
    CHECK_EQ_U64(id2.seq, 1u);
    CHECK_EQ_U64(mock.total_submits, 2u);
    CHECK_EQ_INT(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_COMPUTE, 1u),
                 NVMTL_NATIVE_OK);
    memset(&pres, 0, sizeof(pres));
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_poll(adapter, &pres), NVMTL_N3D_OK);
    CHECK_EQ_INT(pres.compute_retired, 1);
    CHECK_EQ_INT(notify.count, 2);
    CHECK_EQ_U64(notify.seq[1], 1u);
    CHECK_EQ_INT(notify.kind[1], NVMTL_NATIVE_QUEUE_COMPUTE);
    nvmtl_n3d_cmdbuf_state_t st2 = NVMTL_N3D_CMDBUF_STATE_CREATED;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb2, &st2), NVMTL_N3D_OK);
    CHECK_EQ_INT(st2, NVMTL_N3D_CMDBUF_STATE_COMPLETED);

    /* Injected encode failure propagates without a production submit or sequence. */
    enc.fail_encode = 1;
    nvmtl_n3d_cmdbuf_handle_t cb3 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(make_cb(gfxq, &cb3), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t id3;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb3, &id3), NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ_U64(id3.seq, 0u);
    enc.fail_encode = 0;
    CHECK_EQ_INT(notify.count, 3);
    CHECK_EQ_INT(notify.status[2], NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ_U64(notify.seq[2], 0u);
    CHECK_EQ_U64(mock.total_submits, 2u);
    nvmtl_n3d_queue_info_t qinfo;
    CHECK_EQ_INT(nvmtl_n3d_queue_info(gfxq, &qinfo), NVMTL_N3D_OK);
    CHECK_EQ_U64(qinfo.last_submitted_seq, 1u);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb3), NVMTL_N3D_OK);

    /* Malformed PM4 IB is rejected by the real production cmdsched validator and propagates. */
    enc.malformed = 1;
    nvmtl_n3d_cmdbuf_handle_t cb4 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(make_cb(gfxq, &cb4), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t id4;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb4, &id4), NVMTL_N3D_ERR_INVALID);
    enc.malformed = 0;
    CHECK_EQ_U64(id4.seq, 0u);
    CHECK_EQ_INT(notify.count, 4);
    CHECK_EQ_INT(notify.status[3], NVMTL_N3D_ERR_INVALID);
    nvmtl_native_cmdsched_get_stats(sched, &sstats);
    CHECK_EQ_U64(sstats.reject_malformed_ib, 1u);
    CHECK_EQ_U64(mock.total_submits, 2u);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb4), NVMTL_N3D_OK);

    /* Next accepted submission reuses the rolled-back GFX sequence 2. */
    nvmtl_n3d_cmdbuf_handle_t cb5 = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(make_cb(gfxq, &cb5), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t id5;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb5, &id5), NVMTL_N3D_OK);
    CHECK_EQ_U64(id5.seq, 2u);
    CHECK_EQ_U64(mock.total_submits, 3u);

    /* Production quarantine reported by poll latches runtime device loss and fails pending cb. */
    CHECK_EQ_INT(nvmtl_native_device_quarantine(ndev, NVMTL_NATIVE_QUEUE_GFX,
                                                NVMTL_NATIVE_FAULT_REASON_TRANSPORT),
                 NVMTL_NATIVE_OK);
    memset(&pres, 0, sizeof(pres));
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_poll(adapter, &pres), NVMTL_N3D_ERR_DEVICE_LOST);
    CHECK_EQ_INT(notify.count, 5);
    CHECK_EQ_INT(notify.status[4], NVMTL_N3D_ERR_DEVICE_LOST);
    CHECK_EQ_U64(notify.seq[4], 2u);
    nvmtl_n3d_cmdbuf_state_t st5 = NVMTL_N3D_CMDBUF_STATE_CREATED;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb5, &st5), NVMTL_N3D_OK);
    CHECK_EQ_INT(st5, NVMTL_N3D_CMDBUF_STATE_ERROR);
    nvmtl_n3d_status_t lost = NVMTL_N3D_OK;
    CHECK_EQ_INT(nvmtl_n3d_device_lost_status(rdev, &lost), NVMTL_N3D_OK);
    CHECK_EQ_INT(lost, NVMTL_N3D_ERR_DEVICE_LOST);

    /* Lifecycle: adapter destroy is BUSY until runtime queues/cbs are gone. */
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb1), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb2), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb5), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_destroy(adapter), NVMTL_N3D_ERR_BUSY);
    CHECK_EQ_INT(nvmtl_n3d_queue_destroy(gfxq), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_queue_destroy(compq), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_standalone_adapter_destroy(adapter), NVMTL_N3D_OK);

    CHECK_EQ_INT(nvmtl_native_device_bo_unref(ndev, bo_handle), NVMTL_NATIVE_OK);
    nvmtl_native_cmdsched_destroy(sched);
    nvmtl_native_device_destroy(ndev);
    nvmtl_native_mock_cleanup(&mock);
    CHECK_EQ_U64(mock.live_bos, 0u);

    printf("Item331 standalone production link: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
