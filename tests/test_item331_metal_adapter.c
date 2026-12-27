/*
 * NullArc Item 331 - Metal frontend adapter CPU-only test.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Compiles against the real production strict-capture headers
 * (nvmtl_air_compute_capture.h, nvmtl_air_render_capture.h) and the stage 3A
 * nvmtl_g2_backend_ops.h contract, and verifies production-status mapping,
 * validated-capture recording, error propagation into the runtime state
 * machine and the injected Metal submit callback boundary. No Metal device,
 * Objective-C runtime, GPU, Vulkan/RADV, LLVM or IOKit call occurs.
 */
#include "nvmtl_n3d_metal_adapter.h"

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

typedef struct {
    int calls;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t cmdbuf;
    uint64_t plan;
    uint64_t payload;
    uint64_t res0;
    uint32_t resource_count;
    uint32_t entry_count;
    uint32_t queue_kind;
    int bad_request;
} metal_submit_mock_t;

static int metal_submit_mock(void *ctx, const nvmtl_n3d_submit_request_t *req)
{
    metal_submit_mock_t *m = (metal_submit_mock_t *)ctx;
    m->calls++;
    if (!req || !req->entries || req->entry_count == 0u ||
        req->abi_version != NVMTL_N3D_SUBMIT_REQUEST_ABI_VERSION ||
        req->struct_size != (uint32_t)sizeof(nvmtl_n3d_submit_request_t))
        m->bad_request++;
    m->queue_id = req->queue_id;
    m->seq = req->seq;
    m->cmdbuf = req->cmdbuf;
    m->entry_count = req->entry_count;
    m->queue_kind = (uint32_t)req->queue_kind;
    if (req->entries && req->entry_count > 0u) {
        m->plan = req->entries[0].plan;
        m->payload = req->entries[0].payload;
        m->resource_count = req->entries[0].resource_count;
        m->res0 = (req->entries[0].resources && req->entries[0].resource_count > 0u)
                      ? (uint64_t)req->entries[0].resources[0]
                      : 0u;
    }
    return 0;
}

typedef struct {
    int count;
    uint64_t cb[16];
    uint64_t seq[16];
    nvmtl_n3d_status_t status[16];
} notify_mock_t;

static void notify_mock_cb(void *ctx, nvmtl_n3d_cmdbuf_handle_t cb,
                           const nvmtl_n3d_submission_id_t *id,
                           nvmtl_native_queue_kind kind, nvmtl_n3d_status_t status)
{
    notify_mock_t *n = (notify_mock_t *)ctx;
    (void)kind;
    int i = n->count;
    if (i < 16) {
        n->cb[i] = cb;
        n->seq[i] = id ? id->seq : 0u;
        n->status[i] = status;
    }
    n->count++;
}

static void test_status_mapping(void)
{
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_OK), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_ARG), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_NOMEM), NVMTL_N3D_ERR_NOMEM);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_NVSC_MAGIC), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_NVSC_ISA), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_PIPELINE), NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_NO_PIPELINE), NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_RESOURCE), NVMTL_N3D_ERR_STALE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME), NVMTL_N3D_ERR_STALE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIMIT), NVMTL_N3D_ERR_OVERFLOW);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME), NVMTL_N3D_ERR_STALE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP), NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_DISPATCH_LIMIT), NVMTL_N3D_ERR_OVERFLOW);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL), NVMTL_N3D_ERR_OVERFLOW);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_CAPTURE_EMPTY), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute(NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute((nvmtl_air_compute_status_t)5), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_compute((nvmtl_air_compute_status_t)-500), NVMTL_N3D_ERR_UNSUPPORTED);

    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_OK), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_ARG), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_NOMEM), NVMTL_N3D_ERR_NOMEM);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE), NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME), NVMTL_N3D_ERR_STALE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_RESOURCE_LIMIT), NVMTL_N3D_ERR_OVERFLOW);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_BIND_UNBOUND), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_PASS_INVALID), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_PASS_STATE), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_TARGET_PITCH), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_DRAW_PREP), NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_DRAW_LIMIT), NVMTL_N3D_ERR_OVERFLOW);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_ORDER), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_ENDED), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_CAPTURE_FULL), NVMTL_N3D_ERR_OVERFLOW);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render(NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_render((nvmtl_air_render_status_t)5), NVMTL_N3D_ERR_INVALID);

    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_g2_backend(NVMTL_G2_BACKEND_OK), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_g2_backend(NVMTL_G2_BACKEND_ERR_ARG), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_g2_backend(NVMTL_G2_BACKEND_ERR_OPS), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_g2_backend(NVMTL_G2_BACKEND_ERR_REJECTED), NVMTL_N3D_ERR_UNSUPPORTED);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_g2_backend(NVMTL_G2_BACKEND_ERR_SHAPE), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_g2_backend(NVMTL_G2_BACKEND_ERR_BACKEND), NVMTL_N3D_ERR_TRANSPORT);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_from_g2_backend((nvmtl_g2_backend_status)77), NVMTL_N3D_ERR_UNSUPPORTED);

    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_OK), NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_INVALID), NVMTL_AIR_COMPUTE_ERR_ARG);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_NOMEM), NVMTL_AIR_COMPUTE_ERR_NOMEM);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_STALE), NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_OVERFLOW), NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_STATE), NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_UNSUPPORTED), NVMTL_AIR_COMPUTE_ERR_PIPELINE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_TRANSPORT), NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_DEVICE_LOST), NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_BUSY), NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute(NVMTL_N3D_ERR_TIMEOUT), NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_compute((nvmtl_n3d_status_t)123), NVMTL_AIR_COMPUTE_ERR_ARG);

    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_OK), NVMTL_AIR_RENDER_OK);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_INVALID), NVMTL_AIR_RENDER_ERR_ARG);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_NOMEM), NVMTL_AIR_RENDER_ERR_NOMEM);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_STALE), NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_OVERFLOW), NVMTL_AIR_RENDER_ERR_CAPTURE_FULL);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_STATE), NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_UNSUPPORTED), NVMTL_AIR_RENDER_ERR_PIPELINE);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_TRANSPORT), NVMTL_AIR_RENDER_ERR_DRAW_PREP);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_DEVICE_LOST), NVMTL_AIR_RENDER_ERR_PASS_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_BUSY), NVMTL_AIR_RENDER_ERR_CAPTURE_FULL);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render(NVMTL_N3D_ERR_TIMEOUT), NVMTL_AIR_RENDER_ERR_DRAW_PREP);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_render((nvmtl_n3d_status_t)123), NVMTL_AIR_RENDER_ERR_ARG);

    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_g2_backend(NVMTL_N3D_OK), NVMTL_G2_BACKEND_OK);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_g2_backend(NVMTL_N3D_ERR_INVALID), NVMTL_G2_BACKEND_ERR_ARG);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_g2_backend(NVMTL_N3D_ERR_UNSUPPORTED), NVMTL_G2_BACKEND_ERR_REJECTED);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_g2_backend(NVMTL_N3D_ERR_TRANSPORT), NVMTL_G2_BACKEND_ERR_BACKEND);
    CHECK_EQ_INT(nvmtl_n3d_metal_status_to_g2_backend(NVMTL_N3D_ERR_STATE), NVMTL_G2_BACKEND_ERR_SHAPE);

    /* Production stage 3A status-name symbol is linked to prove real contract linkage. */
    CHECK(nvmtl_g2_backend_status_name(NVMTL_G2_BACKEND_ERR_REJECTED) != NULL);
    CHECK(strlen(nvmtl_g2_backend_status_name(NVMTL_G2_BACKEND_ERR_REJECTED)) > 0u);
}

int main(void)
{
    test_status_mapping();

    metal_submit_mock_t submit;
    notify_mock_t notify;
    memset(&submit, 0, sizeof(submit));
    memset(&notify, 0, sizeof(notify));

    char err[256];
    nvmtl_n3d_metal_adapter_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.abi_version = NVMTL_N3D_METAL_ADAPTER_ABI_VERSION;
    cfg.struct_size = (uint32_t)sizeof(cfg);
    cfg.name = "item331-metal-test";
    cfg.submit_ctx = &submit;
    cfg.submit = metal_submit_mock;
    cfg.notify.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    cfg.notify.struct_size = (uint32_t)sizeof(cfg.notify);
    cfg.notify.name = "test-notify";
    cfg.notify.ctx = &notify;
    cfg.notify.on_terminal = notify_mock_cb;

    nvmtl_n3d_metal_adapter_t *bad = NULL;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_create(NULL, &bad, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    nvmtl_n3d_metal_adapter_config_t badcfg = cfg;
    badcfg.abi_version = 2u;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_create(&badcfg, &bad, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    badcfg = cfg;
    badcfg.struct_size = 4u;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_create(&badcfg, &bad, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    badcfg = cfg;
    badcfg.flags = 1u;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_create(&badcfg, &bad, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    badcfg = cfg;
    badcfg.reserved[0] = 1u;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_create(&badcfg, &bad, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    badcfg = cfg;
    badcfg.submit = NULL;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_create(&badcfg, &bad, err, sizeof(err)), NVMTL_N3D_ERR_INVALID);
    CHECK(bad == NULL);

    nvmtl_n3d_metal_adapter_t *ad = NULL;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_create(&cfg, &ad, err, sizeof(err)), NVMTL_N3D_OK);
    CHECK(ad != NULL);
    if (!ad) return 1;
    nvmtl_n3d_device_handle_t dev = nvmtl_n3d_metal_adapter_device(ad);
    CHECK(nvmtl_n3d_handle_is_valid(dev));

    nvmtl_n3d_queue_config_t qcfg;
    memset(&qcfg, 0, sizeof(qcfg));
    qcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    qcfg.struct_size = (uint32_t)sizeof(qcfg);
    qcfg.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    nvmtl_n3d_queue_handle_t q = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_queue_create(dev, &qcfg, &q, err, sizeof(err)), NVMTL_N3D_OK);

    /* Validated strict render capture records immutable plan/resources and submits through injected callback. */
    nvmtl_n3d_cmdbuf_handle_t cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof(err)), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    nvmtl_n3d_resource_handle_t res[1];
    res[0] = nvmtl_n3d_resource_handle_make(9u, 1u);
    nvmtl_n3d_metal_capture_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.abi_version = NVMTL_N3D_METAL_ADAPTER_ABI_VERSION;
    rec.struct_size = (uint32_t)sizeof(rec);
    rec.kind = NVMTL_N3D_METAL_CAPTURE_RENDER;
    rec.frontend_token = 0xFACEFEEDull;
    rec.plan = nvmtl_n3d_resource_handle_make(5u, 2u);
    rec.resources = res;
    rec.resource_count = 1u;
    rec.capture_status = NVMTL_AIR_RENDER_OK;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &rec), NVMTL_N3D_OK);

    /* Malformed capture record shapes are rejected without poisoning. */
    nvmtl_n3d_metal_capture_record_t badrec = rec;
    badrec.abi_version = 7u;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &badrec), NVMTL_N3D_ERR_INVALID);
    badrec = rec;
    badrec.kind = NVMTL_N3D_METAL_CAPTURE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &badrec), NVMTL_N3D_ERR_INVALID);
    badrec = rec;
    badrec.reserved[3] = 1u;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &badrec), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, NULL), NVMTL_N3D_ERR_INVALID);

    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_OK);
    nvmtl_n3d_submission_id_t id;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_OK);
    CHECK_EQ_U64(id.queue_id, (uint64_t)q);
    CHECK_EQ_U64(id.seq, 1u);
    CHECK_EQ_INT(submit.calls, 1);
    CHECK_EQ_INT(submit.bad_request, 0);
    CHECK_EQ_U64(submit.queue_id, (uint64_t)q);
    CHECK_EQ_U64(submit.seq, 1u);
    CHECK_EQ_U64(submit.plan, rec.plan);
    CHECK_EQ_U64(submit.payload, rec.frontend_token);
    CHECK_EQ_U64(submit.resource_count, 1u);
    CHECK_EQ_U64(submit.res0, res[0]);
    CHECK_EQ_INT(submit.queue_kind, NVMTL_NATIVE_QUEUE_GFX);
    CHECK_EQ_U64(submit.cmdbuf, cb);
    CHECK_EQ_INT(notify.count, 0);
    CHECK_EQ_INT(nvmtl_n3d_queue_complete(q, 1u, NVMTL_N3D_OK), NVMTL_N3D_OK);
    CHECK_EQ_INT(notify.count, 1);
    CHECK_EQ_INT(notify.status[0], NVMTL_N3D_OK);
    CHECK_EQ_U64(notify.seq[0], 1u);
    nvmtl_n3d_cmdbuf_state_t state = NVMTL_N3D_CMDBUF_STATE_ERROR;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_state(cb, &state), NVMTL_N3D_OK);
    CHECK_EQ_INT(state, NVMTL_N3D_CMDBUF_STATE_COMPLETED);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);

    /* Production render capture error poisons -> commit propagates, no submit, seq 0 notification. */
    cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof(err)), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    rec.kind = NVMTL_N3D_METAL_CAPTURE_RENDER;
    rec.capture_status = NVMTL_AIR_RENDER_ERR_TARGET_PITCH;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &rec), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_U64(id.seq, 0u);
    CHECK_EQ_INT(submit.calls, 1);
    CHECK_EQ_INT(notify.count, 2);
    CHECK_EQ_INT(notify.status[1], NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_U64(notify.seq[1], 0u);
    CHECK_EQ_U64(notify.cb[1], cb);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);

    /* Production compute capture error maps to STATE and propagates. */
    cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof(err)), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    rec.kind = NVMTL_N3D_METAL_CAPTURE_COMPUTE;
    rec.capture_status = NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &rec), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(submit.calls, 1);
    CHECK_EQ_INT(notify.count, 3);
    CHECK_EQ_INT(notify.status[2], NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);

    /* Bad plan handle with capture_status == 0 flows through core record validation and poisons. */
    cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof(err)), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    rec.kind = NVMTL_N3D_METAL_CAPTURE_COMPUTE;
    rec.capture_status = NVMTL_AIR_COMPUTE_OK;
    rec.plan = 0u;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &rec), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(notify.count, 4);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);

    /* Error record before begin is allowed (CREATED state) and propagates once recording/commit runs. */
    cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof(err)), NVMTL_N3D_OK);
    rec.plan = nvmtl_n3d_resource_handle_make(5u, 2u);
    rec.capture_status = NVMTL_AIR_COMPUTE_ERR_ARG;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &rec), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_ERR_INVALID);
    CHECK_EQ_INT(notify.count, 5);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);

    /* Error record against a committed/pending command buffer returns the state error unchanged. */
    cb = NVMTL_N3D_HANDLE_NONE;
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_create(q, 0u, &cb, err, sizeof(err)), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_begin(cb), NVMTL_N3D_OK);
    rec.capture_status = NVMTL_AIR_COMPUTE_OK;
    rec.plan = nvmtl_n3d_resource_handle_make(5u, 2u);
    rec.resources = NULL;
    rec.resource_count = 0u;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &rec), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_end(cb), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_commit(cb, &id), NVMTL_N3D_OK);
    CHECK_EQ_U64(id.seq, 2u);
    rec.capture_status = NVMTL_AIR_COMPUTE_ERR_ARG;
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_record_capture(cb, &rec), NVMTL_N3D_ERR_STATE);
    CHECK_EQ_INT(nvmtl_n3d_queue_complete(q, 2u, NVMTL_N3D_OK), NVMTL_N3D_OK);
    CHECK_EQ_INT(notify.count, 6);
    CHECK_EQ_INT(nvmtl_n3d_cmdbuf_destroy(cb), NVMTL_N3D_OK);

    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_destroy(ad), NVMTL_N3D_ERR_BUSY);
    CHECK_EQ_INT(nvmtl_n3d_queue_destroy(q), NVMTL_N3D_OK);
    CHECK_EQ_INT(nvmtl_n3d_metal_adapter_destroy(ad), NVMTL_N3D_OK);

    printf("Item331 metal adapter: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
