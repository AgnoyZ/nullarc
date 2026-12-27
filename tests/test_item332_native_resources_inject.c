/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * tests/test_item332_native_resources_inject.c - Item 332 (3E) injected-provider
 * and capacity/overflow/fault tests. This suite links the pure resource core
 * and the existing nvmtl_heap module only; the BO/GPUVA provider is a stateful
 * in-memory fault-injecting double (no device module, no transport, no GPU).
 * Real-module + existing nvmtl_native_device link coverage lives in
 * tests/test_item332_native_resources.c.
 */
#define _DARWIN_C_SOURCE 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nullarc_native_resources.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, fmt, ...)                                                   \
    do {                                                                        \
        g_checks++;                                                             \
        if (!(cond)) {                                                          \
            g_failures++;                                                       \
            fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__,     \
                    ##__VA_ARGS__);                                             \
        }                                                                       \
    } while (0)

/* ---- Injected BO/GPUVA provider double ------------------------------------------------------------------------- */

#define FAKE_MAX_BOS 64

typedef struct {
    int live;
    uint64_t gpu_va;
    uint64_t size;
    uint64_t alignment;
    uint32_t flags;
    uint32_t surface_id;
    uint32_t pin_count;
    void *cpu_ptr;
} fake_bo;

typedef struct {
    int fail_alloc;
    int fail_import;
    int fail_unref;
    int fail_va_validate;
    int bad_va;
    uint32_t fail_pin_at;   /* 1-based pin call index; 0 disables */
    uint32_t fail_unpin_at; /* 1-based unpin call index; 0 disables */

    uint64_t alloc_calls;
    uint64_t import_calls;
    uint64_t unref_calls;
    uint64_t pin_calls;
    uint64_t unpin_calls;
    uint64_t va_validate_calls;

    uint64_t next_va;
    fake_bo bos[FAKE_MAX_BOS];
} fake_dev;

static void fake_init(fake_dev *d)
{
    memset(d, 0, sizeof(*d));
    d->next_va = 0x0000000200000000ull;
}

static void fake_clear_live(fake_dev *d)
{
    for (int i = 0; i < FAKE_MAX_BOS; i++) memset(&d->bos[i], 0, sizeof(d->bos[i]));
}

static int fake_live_count(const fake_dev *d)
{
    int n = 0;
    for (int i = 0; i < FAKE_MAX_BOS; i++) if (d->bos[i].live) n++;
    return n;
}

static uint32_t fake_total_pins(const fake_dev *d)
{
    uint32_t n = 0;
    for (int i = 0; i < FAKE_MAX_BOS; i++) if (d->bos[i].live) n += d->bos[i].pin_count;
    return n;
}

static int fake_find(const fake_dev *d, uint64_t handle)
{
    if (handle == 0ull || handle > FAKE_MAX_BOS) return -1;
    uint32_t idx = (uint32_t)handle - 1u;
    if (!d->bos[idx].live) return -1;
    return (int)idx;
}

static int fake_alloc_slot(const fake_dev *d)
{
    for (int i = 0; i < FAKE_MAX_BOS; i++) if (!d->bos[i].live) return i;
    return -1;
}

static uint64_t fake_align_up(uint64_t v, uint64_t a)
{
    if (a <= 1ull) return v;
    return (v + (a - 1ull)) & ~(a - 1ull);
}

static nvmtl_native_status fake_bo_alloc(void *ctx, uint64_t size, uint64_t align, uint32_t flags,
                                         uint64_t *out_handle, nvmtl_native_bo_info *out_info)
{
    fake_dev *d = (fake_dev *)ctx;
    d->alloc_calls++;
    if (out_handle) *out_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (d->fail_alloc) return NVMTL_NATIVE_ERR_TRANSPORT;
    if (!out_handle || !out_info || size == 0ull || align == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    int slot = fake_alloc_slot(d);
    if (slot < 0) return NVMTL_NATIVE_ERR_NOMEM;
    uint64_t aligned = fake_align_up(size, align);
    if (aligned < size) return NVMTL_NATIVE_ERR_OVERFLOW;
    uint64_t va = fake_align_up(d->next_va, align > 65536ull ? align : 65536ull);
    d->next_va = fake_align_up(va + aligned, align > 65536ull ? align : 65536ull);
    if (d->bad_va) va = 0x123ull;
    fake_bo *bo = &d->bos[slot];
    memset(bo, 0, sizeof(*bo));
    bo->live = 1;
    bo->gpu_va = va;
    bo->size = aligned;
    bo->alignment = align;
    bo->flags = flags;
    uint64_t handle = (uint64_t)slot + 1ull;
    *out_handle = handle;
    out_info->handle = handle;
    out_info->gpu_va = va;
    out_info->size = aligned;
    out_info->alignment = align;
    out_info->flags = flags;
    out_info->refcount = 1u;
    out_info->generation = 1u;
    out_info->transport_handle = (uint32_t)handle;
    return NVMTL_NATIVE_OK;
}

static nvmtl_native_status fake_bo_import(void *ctx, uint32_t surface_id, uint64_t size,
                                          uint64_t align, uint32_t flags, uint64_t *out_handle,
                                          nvmtl_native_bo_info *out_info)
{
    fake_dev *d = (fake_dev *)ctx;
    d->import_calls++;
    if (out_handle) *out_handle = 0ull;
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (d->fail_import) return NVMTL_NATIVE_ERR_TRANSPORT;
    if (!out_handle || !out_info || surface_id == 0u || size == 0ull || align == 0ull)
        return NVMTL_NATIVE_ERR_INVALID;
    int slot = fake_alloc_slot(d);
    if (slot < 0) return NVMTL_NATIVE_ERR_NOMEM;
    uint64_t aligned = fake_align_up(size, align);
    uint64_t va = fake_align_up(d->next_va, align > 65536ull ? align : 65536ull);
    d->next_va = fake_align_up(va + aligned, align > 65536ull ? align : 65536ull);
    if (d->bad_va) va = 0x123ull;
    fake_bo *bo = &d->bos[slot];
    memset(bo, 0, sizeof(*bo));
    bo->live = 1;
    bo->gpu_va = va;
    bo->size = aligned;
    bo->alignment = align;
    bo->flags = flags | NVMTL_NATIVE_BO_IOSURFACE;
    bo->surface_id = surface_id;
    uint64_t handle = (uint64_t)slot + 1ull;
    *out_handle = handle;
    out_info->handle = handle;
    out_info->gpu_va = va;
    out_info->size = aligned;
    out_info->alignment = align;
    out_info->flags = bo->flags;
    out_info->refcount = 1u;
    out_info->generation = 1u;
    out_info->transport_handle = (uint32_t)handle;
    out_info->surface_id = surface_id;
    out_info->cpu_ptr = NULL;
    return NVMTL_NATIVE_OK;
}

static nvmtl_native_status fake_bo_unref(void *ctx, uint64_t handle)
{
    fake_dev *d = (fake_dev *)ctx;
    d->unref_calls++;
    if (d->fail_unref) return NVMTL_NATIVE_ERR_TRANSPORT;
    int idx = fake_find(d, handle);
    if (idx < 0) return NVMTL_NATIVE_ERR_STALE;
    if (d->bos[idx].pin_count != 0u) return NVMTL_NATIVE_ERR_BUSY;
    memset(&d->bos[idx], 0, sizeof(d->bos[idx]));
    return NVMTL_NATIVE_OK;
}

static nvmtl_native_status fake_bo_pin(void *ctx, uint64_t handle)
{
    fake_dev *d = (fake_dev *)ctx;
    d->pin_calls++;
    if (d->fail_pin_at != 0u && d->pin_calls == d->fail_pin_at)
        return NVMTL_NATIVE_ERR_TRANSPORT;
    int idx = fake_find(d, handle);
    if (idx < 0) return NVMTL_NATIVE_ERR_STALE;
    d->bos[idx].pin_count++;
    return NVMTL_NATIVE_OK;
}

static nvmtl_native_status fake_bo_unpin(void *ctx, uint64_t handle)
{
    fake_dev *d = (fake_dev *)ctx;
    d->unpin_calls++;
    if (d->fail_unpin_at != 0u && d->unpin_calls == d->fail_unpin_at)
        return NVMTL_NATIVE_ERR_TRANSPORT;
    int idx = fake_find(d, handle);
    if (idx < 0) return NVMTL_NATIVE_ERR_STALE;
    if (d->bos[idx].pin_count == 0u) return NVMTL_NATIVE_ERR_INVALID;
    d->bos[idx].pin_count--;
    return NVMTL_NATIVE_OK;
}

static nvmtl_native_status fake_va_validate(void *ctx, uint64_t va, uint64_t size,
                                            uint64_t alignment)
{
    fake_dev *d = (fake_dev *)ctx;
    d->va_validate_calls++;
    if (d->fail_va_validate) return NVMTL_NATIVE_ERR_TRANSPORT;
    if (va == 0ull || size == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (alignment == 0ull || (alignment & (alignment - 1ull)) != 0ull)
        return NVMTL_NATIVE_ERR_INVALID;
    if ((va & (alignment - 1ull)) != 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (size > UINT64_MAX - va) return NVMTL_NATIVE_ERR_OVERFLOW;
    return NVMTL_NATIVE_OK;
}

static nullarc_native_res_device_ops fake_ops(fake_dev *d)
{
    nullarc_native_res_device_ops ops;
    ops.ctx = d;
    ops.bo_alloc = fake_bo_alloc;
    ops.bo_import_iosurface = fake_bo_import;
    ops.bo_unref = fake_bo_unref;
    ops.bo_pin = fake_bo_pin;
    ops.bo_unpin = fake_bo_unpin;
    ops.va_validate = fake_va_validate;
    return ops;
}

/* ---- Fixture --------------------------------------------------------------------------------------------------- */

typedef struct {
    fake_dev dev;
    nullarc_native_res_manager *mgr;
    int retain_calls;
    int release_calls;
    int retain_result;
    uint64_t unref_calls_at_release;
    uint32_t last_surface_id;
    uint32_t last_plane;
    int events;
    nullarc_native_res_reclaim_event last_event;
    int event_query_stale;
    uint64_t expected_handle;
} ifx;

static int ifx_retain(void *ctx, uint32_t surface_id, uint32_t plane)
{
    ifx *f = (ifx *)ctx;
    f->retain_calls++;
    f->last_surface_id = surface_id;
    f->last_plane = plane;
    return f->retain_result;
}

static void ifx_release(void *ctx, uint32_t surface_id, uint32_t plane)
{
    ifx *f = (ifx *)ctx;
    f->release_calls++;
    f->last_surface_id = surface_id;
    f->last_plane = plane;
    f->unref_calls_at_release = f->dev.unref_calls;
}

static void ifx_reclaimed(void *ctx, const nullarc_native_res_reclaim_event *ev)
{
    ifx *f = (ifx *)ctx;
    f->events++;
    f->last_event = *ev;
    if (f->expected_handle != 0ull && ev->handle == f->expected_handle) {
        nullarc_native_res_info info;
        if (nullarc_native_res_query(f->mgr, ev->handle, &info) == NULLARC_NATIVE_RES_ERR_STALE)
            f->event_query_stale++;
    }
}

static int ifx_init_ex(ifx *f, uint32_t max_resources, uint32_t max_leases,
                       uint32_t max_usages, uint32_t max_queues, int surface_ops)
{
    memset(f, 0, sizeof(*f));
    fake_init(&f->dev);
    nullarc_native_res_config cfg;
    nullarc_native_res_config_init(&cfg, fake_ops(&f->dev));
    if (surface_ops) {
        cfg.iosurface.ctx = f;
        cfg.iosurface.retain = ifx_retain;
        cfg.iosurface.release = ifx_release;
    }
    cfg.notify.ctx = f;
    cfg.notify.on_reclaimed = ifx_reclaimed;
    cfg.max_resources = max_resources;
    cfg.max_leases = max_leases;
    cfg.max_usage_entries = max_usages;
    cfg.max_queues = max_queues;
    return nullarc_native_res_manager_create(&cfg, &f->mgr) == NULLARC_NATIVE_RES_OK;
}

static int ifx_init(ifx *f) { return ifx_init_ex(f, 0u, 0u, 0u, 0u, 1); }

static void ifx_destroy(ifx *f)
{
    if (f->mgr) nullarc_native_res_manager_destroy(f->mgr);
    f->mgr = NULL;
}

static nullarc_native_res_handle ifx_buffer(ifx *f, uint64_t size)
{
    nullarc_native_res_buffer_desc d;
    memset(&d, 0, sizeof(d));
    d.size = size;
    nullarc_native_res_handle h = 0ull;
    nullarc_native_res_status st = nullarc_native_res_buffer_create(f->mgr, &d, &h);
    CHECK(st == NULLARC_NATIVE_RES_OK, "ifx_buffer create failed: %s", nullarc_native_res_status_name(st));
    return h;
}

/* ---- 1. Config / callback validation -------------------------------------------------------------------------- */

static void test_config_validation(void)
{
    fake_dev dev;
    fake_init(&dev);
    nullarc_native_res_manager *mgr = (nullarc_native_res_manager *)0x1;
    nullarc_native_res_config cfg;
    nullarc_native_res_config_init(&cfg, fake_ops(&dev));
    cfg.iosurface.ctx = NULL;
    cfg.iosurface.retain = NULL;
    cfg.iosurface.release = NULL;
    cfg.notify.ctx = NULL;
    cfg.notify.on_reclaimed = NULL;

    CHECK(nullarc_native_res_manager_create(NULL, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID && mgr == NULL,
          "null config");
    CHECK(nullarc_native_res_manager_create(&cfg, NULL) == NULLARC_NATIVE_RES_ERR_INVALID,
          "null out manager");

    nullarc_native_res_config bad = cfg;
    bad.abi_version = 2u;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "abi mismatch");
    bad = cfg; bad.struct_size = (uint32_t)sizeof(bad) - 1u;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "struct size mismatch");
    bad = cfg; bad.flags = 1u;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "flags nonzero");
    bad = cfg; bad.reserved = 1u;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "reserved nonzero");
    bad = cfg; bad.max_resources = NULLARC_NATIVE_RES_MAX_RESOURCES + 1u;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "max_resources above cap");
    bad = cfg; bad.max_leases = NULLARC_NATIVE_RES_MAX_LEASES + 1u;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "max_leases above cap");
    bad = cfg; bad.max_usage_entries = NULLARC_NATIVE_RES_MAX_USAGES + 1u;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "max_usages above cap");
    bad = cfg; bad.max_queues = NULLARC_NATIVE_RES_MAX_QUEUES + 1u;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "max_queues above cap");

    bad = cfg; bad.device.bo_alloc = NULL;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "missing bo_alloc");
    bad = cfg; bad.device.bo_import_iosurface = NULL;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "missing bo_import_iosurface");
    bad = cfg; bad.device.bo_unref = NULL;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "missing bo_unref");
    bad = cfg; bad.device.bo_pin = NULL;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "missing bo_pin");
    bad = cfg; bad.device.bo_unpin = NULL;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "missing bo_unpin");
    bad = cfg; bad.device.va_validate = NULL;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "missing va_validate");
    bad = cfg; bad.device.ctx = NULL;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_OK && mgr != NULL,
          "null device ctx allowed syntactically");
    if (mgr) nullarc_native_res_manager_destroy(mgr);
    mgr = NULL;
    bad = cfg; bad.iosurface.retain = ifx_retain;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "partial surface ops retain only");
    bad = cfg; bad.iosurface.release = ifx_release;
    CHECK(nullarc_native_res_manager_create(&bad, &mgr) == NULLARC_NATIVE_RES_ERR_INVALID,
          "partial surface ops release only");
    CHECK(dev.alloc_calls == 0 && dev.pin_calls == 0, "config rejects touch no provider");
}

/* ---- 2. Invalid descriptors make zero provider calls ------------------------------------------------------------ */

static void test_rejects_before_provider(void)
{
    ifx f;
    CHECK(ifx_init(&f), "init");
    nullarc_native_res_handle h = 0ull;
    nullarc_native_res_buffer_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size = 4096u; bd.alignment = 4096u;

    nullarc_native_res_texture_desc td;
    memset(&td, 0, sizeof(td));
    td.width = 16u; td.height = 16u; td.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;

    nullarc_native_res_heap_desc hd;
    memset(&hd, 0, sizeof(hd));
    hd.size_bytes = 4096u; hd.alignment = 4096u; hd.owner_queue_id = 1u;
    hd.type = NVMTL_HEAP_TYPE_AUTOMATIC;

    nullarc_native_res_iosurface_desc id;
    memset(&id, 0, sizeof(id));
    id.surface_id = 1u; id.size = 4096u;

    CHECK(nullarc_native_res_buffer_create(f.mgr, NULL, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "null bdesc");
    bd.reserved = 1u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "bd reserved");
    bd.reserved = 0u; bd.alignment = 3u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "bd align");
    bd.alignment = 4096u; bd.size = 0u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "bd size");
    bd.size = UINT64_MAX;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &h) == NULLARC_NATIVE_RES_ERR_OVERFLOW, "bd overflow");
    bd.size = 4096u; bd.flags = 0x40000000u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "bd flags");
    CHECK(nullarc_native_res_texture_create(f.mgr, NULL, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "null tdesc");
    td.width = 0u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &td, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "td width");
    td.width = 16u; td.reserved = 1u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &td, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "td reserved");
    td.reserved = 0u; td.alignment = 3000u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &td, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "td align");
    CHECK(nullarc_native_res_heap_create(f.mgr, NULL, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "null hdesc");
    hd.owner_queue_id = 0u;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "hd queue0");
    hd.owner_queue_id = 1u; hd.type = (nvmtl_heap_type)5;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "hd type");
    id.flags = NVMTL_NATIVE_BO_CPU_MAPPED;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &id, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "import cpu_mapped");
    CHECK(f.dev.alloc_calls == 0u && f.dev.import_calls == 0u && f.dev.va_validate_calls == 0u,
          "invalid descriptors never reach the provider");
    CHECK(f.dev.alloc_calls == 0u && f.dev.pin_calls == 0u, "no pin either");
    ifx_destroy(&f);
}

/* ---- 3. Capacity limits and slot/lease/usage/queue reuse -------------------------------------------------------- */

static void test_capacity_limits(void)
{
    /* max_resources = 2 */
    ifx f;
    CHECK(ifx_init_ex(&f, 2u, 0u, 0u, 0u, 0), "init max_resources=2");
    nullarc_native_res_handle a = ifx_buffer(&f, 4096u);
    nullarc_native_res_handle b = ifx_buffer(&f, 4096u);
    nullarc_native_res_handle c = 0ull;
    nullarc_native_res_buffer_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size = 4096u;
    uint64_t allocs = f.dev.alloc_calls;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &c) == NULLARC_NATIVE_RES_ERR_CAPACITY &&
              c == 0ull, "resource table capacity");
    CHECK(f.dev.alloc_calls == allocs, "capacity reject does not allocate");
    CHECK(nullarc_native_res_release(f.mgr, a) == NULLARC_NATIVE_RES_OK, "release a");
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &c) == NULLARC_NATIVE_RES_OK, "reuse slot");
    CHECK(nullarc_native_res_handle_index(c) == nullarc_native_res_handle_index(a) &&
              nullarc_native_res_handle_generation(c) ==
                  nullarc_native_res_handle_generation(a) + 1u,
          "slot reused with bumped generation");
    CHECK(nullarc_native_res_validate(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE, "old handle stale");
    CHECK(nullarc_native_res_release(f.mgr, b) == NULLARC_NATIVE_RES_OK &&
              nullarc_native_res_release(f.mgr, c) == NULLARC_NATIVE_RES_OK, "cleanup resources");
    ifx_destroy(&f);
    CHECK(fake_live_count(&f.dev) == 0, "no BO leak");

    /* max_leases = 1 */
    CHECK(ifx_init_ex(&f, 0u, 1u, 0u, 0u, 0), "init max_leases=1");
    nullarc_native_res_handle lh = ifx_buffer(&f, 1024u);
    nullarc_native_res_lease l1 = 0ull, l2 = 0ull;
    CHECK(nullarc_native_res_lease_acquire(f.mgr, lh, &l1) == NULLARC_NATIVE_RES_OK && l1 != 0ull,
          "lease 1");
    CHECK(nullarc_native_res_lease_acquire(f.mgr, lh, &l2) == NULLARC_NATIVE_RES_ERR_CAPACITY &&
              l2 == 0ull, "lease capacity");
    CHECK(nullarc_native_res_lease_release(f.mgr, l1) == NULLARC_NATIVE_RES_OK, "lease 1 release");
    CHECK(nullarc_native_res_lease_acquire(f.mgr, lh, &l2) == NULLARC_NATIVE_RES_OK && l2 != l1,
          "lease slot reuse");
    CHECK(nullarc_native_res_lease_release(f.mgr, l1) == NULLARC_NATIVE_RES_ERR_STALE,
          "old lease handle stale after reuse");
    CHECK(nullarc_native_res_lease_release(f.mgr, l2) == NULLARC_NATIVE_RES_OK, "lease 2 release");
    CHECK(nullarc_native_res_release(f.mgr, lh) == NULLARC_NATIVE_RES_OK, "release lh");
    ifx_destroy(&f);

    /* max_usages = 2 */
    CHECK(ifx_init_ex(&f, 0u, 0u, 2u, 0u, 0), "init max_usages=2");
    nullarc_native_res_handle uh = ifx_buffer(&f, 4096u);
    nullarc_native_res_binding ub = {uh, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 10u, 1u, &ub, 1u) == NULLARC_NATIVE_RES_OK,
          "usage 1");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 10u, 2u, &ub, 1u) == NULLARC_NATIVE_RES_OK,
          "usage 2");
    uint64_t pins = f.dev.pin_calls;
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 10u, 3u, &ub, 1u) ==
              NULLARC_NATIVE_RES_ERR_CAPACITY, "usage capacity");
    CHECK(f.dev.pin_calls == pins && fake_total_pins(&f.dev) == 2u, "usage capacity pins nothing");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 10u, 1u) == NULLARC_NATIVE_RES_OK,
          "complete seq1 frees usage");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 10u, 3u, &ub, 1u) == NULLARC_NATIVE_RES_OK,
          "usage after completion");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 10u, 3u) == NULLARC_NATIVE_RES_OK,
          "complete seq3");
    CHECK(nullarc_native_res_release(f.mgr, uh) == NULLARC_NATIVE_RES_OK, "release uh");
    ifx_destroy(&f);
    CHECK(fake_live_count(&f.dev) == 0 && fake_total_pins(&f.dev) == 0u, "usage cleanup");

    /* max_queues = 1 */
    CHECK(ifx_init_ex(&f, 0u, 0u, 0u, 1u, 0), "init max_queues=1");
    nullarc_native_res_handle qh = ifx_buffer(&f, 4096u);
    nullarc_native_res_binding qb = {qh, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 1u, 1u, &qb, 1u) == NULLARC_NATIVE_RES_OK,
          "queue 1 registered");
    uint64_t alloc_before = f.dev.alloc_calls;
    uint64_t unref_before = f.dev.unref_calls;
    nullarc_native_res_heap_desc hd;
    memset(&hd, 0, sizeof(hd));
    hd.size_bytes = 4096u; hd.alignment = 4096u; hd.owner_queue_id = 2u;
    hd.type = NVMTL_HEAP_TYPE_AUTOMATIC;
    nullarc_native_res_handle hh = 0ull;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &hh) == NULLARC_NATIVE_RES_ERR_CAPACITY &&
              hh == 0ull, "queue table capacity on heap owner queue");
    CHECK(f.dev.alloc_calls == alloc_before + 1u && f.dev.unref_calls == unref_before + 1u,
          "heap create rolls its BO back on queue capacity");
    CHECK(fake_live_count(&f.dev) == 1, "only qh BO remains live");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 10u, 1u) == NULLARC_NATIVE_RES_ERR_CAPACITY,
          "new queue completion capacity");
    CHECK(nullarc_native_res_release(f.mgr, qh) == NULLARC_NATIVE_RES_OK, "release qh");
    ifx_destroy(&f);
    CHECK(fake_live_count(&f.dev) == 0, "queue test cleanup");
}

/* ---- 4. Provider fault injection & rollback -------------------------------------------------------------------- */

static void test_provider_faults(void)
{
    ifx f;
    CHECK(ifx_init(&f), "init");
    nullarc_native_res_buffer_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size = 8192u;
    nullarc_native_res_handle h = 0ull;

    f.dev.fail_alloc = 1;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &h) == NULLARC_NATIVE_RES_ERR_TRANSPORT &&
              h == 0ull, "alloc failure");
    CHECK(f.dev.alloc_calls == 1u && f.dev.unref_calls == 0u && fake_live_count(&f.dev) == 0,
          "alloc failure rollback");
    f.dev.fail_alloc = 0;

    f.dev.fail_va_validate = 1;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &h) == NULLARC_NATIVE_RES_ERR_TRANSPORT &&
              h == 0ull, "va_validate failure");
    CHECK(f.dev.alloc_calls == 2u && f.dev.unref_calls == 1u && fake_live_count(&f.dev) == 0,
          "va_validate failure unrefs BO");
    f.dev.fail_va_validate = 0;

    f.dev.bad_va = 1;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &bd, &h) == NULLARC_NATIVE_RES_ERR_TRANSPORT &&
              h == 0ull, "misaligned GPUVA rejected");
    CHECK(f.dev.unref_calls == 2u && fake_live_count(&f.dev) == 0, "bad VA rollback");
    f.dev.bad_va = 0;

    nullarc_native_res_texture_desc td;
    memset(&td, 0, sizeof(td));
    td.width = 8u; td.height = 8u; td.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    f.dev.fail_va_validate = 1;
    CHECK(nullarc_native_res_texture_create(f.mgr, &td, &h) == NULLARC_NATIVE_RES_ERR_TRANSPORT,
          "texture va_validate failure");
    CHECK(f.dev.unref_calls == 3u && fake_live_count(&f.dev) == 0, "texture rollback");
    f.dev.fail_va_validate = 0;

    nullarc_native_res_heap_desc hd;
    memset(&hd, 0, sizeof(hd));
    hd.size_bytes = 8192u; hd.alignment = 4096u; hd.owner_queue_id = 5u;
    hd.type = NVMTL_HEAP_TYPE_AUTOMATIC;
    f.dev.fail_va_validate = 1;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &h) == NULLARC_NATIVE_RES_ERR_TRANSPORT,
          "heap va_validate failure");
    CHECK(f.dev.unref_calls == 4u && fake_live_count(&f.dev) == 0, "heap rollback");
    f.dev.fail_va_validate = 0;

    nullarc_native_res_stats st;
    nullarc_native_res_get_stats(f.mgr, &st);
    CHECK(st.reject_transport >= 5u && st.active_resources == 0u, "fault telemetry");

    /* Surface retain refusal and unref failure boundary. */
    nullarc_native_res_iosurface_desc id;
    memset(&id, 0, sizeof(id));
    id.surface_id = 9u; id.size = 1u << 20; id.plane = 0u;
    f.retain_result = 1;
    uint64_t unrefs = f.dev.unref_calls;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &id, &h) == NULLARC_NATIVE_RES_ERR_SURFACE &&
              h == 0ull, "surface retain refusal");
    CHECK(f.retain_calls == 1 && f.release_calls == 0 && f.dev.unref_calls == unrefs + 1u &&
              fake_live_count(&f.dev) == 0,
          "retain refusal unrefs imported BO without release");
    f.retain_result = 0;

    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &id, &h) == NULLARC_NATIVE_RES_OK,
          "import ok");
    CHECK(f.retain_calls == 2 && f.dev.import_calls == 2u && fake_live_count(&f.dev) == 1,
          "import state");
    CHECK(nullarc_native_res_release(f.mgr, h) == NULLARC_NATIVE_RES_OK, "release imported");
    CHECK(f.release_calls == 1 && f.dev.unref_calls == unrefs + 2u &&
              f.unref_calls_at_release == unrefs + 2u,
          "surface release runs strictly after BO unref");

    /* Unref failure: fail closed, skip the caller surface release. */
    f.dev.fail_unref = 1;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &id, &h) == NULLARC_NATIVE_RES_OK,
          "import before unref failure");
    CHECK(nullarc_native_res_release(f.mgr, h) == NULLARC_NATIVE_RES_OK, "release with unref failure");
    CHECK(f.release_calls == 1, "surface release skipped when BO unref fails");
    nullarc_native_res_get_stats(f.mgr, &st);
    CHECK(st.bo_release_errors >= 1u && st.iosurface_release_skipped >= 1u,
          "unref failure telemetry");
    f.dev.fail_unref = 0;
    fake_clear_live(&f.dev);
    ifx_destroy(&f);
}

/* ---- 5. Atomic submission pin rollback & unpin failure --------------------------------------------------------- */

static void test_pin_rollback_and_unpin_failure(void)
{
    ifx f;
    CHECK(ifx_init(&f), "init");
    nullarc_native_res_handle a = ifx_buffer(&f, 4096u);
    nullarc_native_res_handle b = ifx_buffer(&f, 4096u);
    nullarc_native_res_binding batch[2] = {{a, 0u, 0u}, {b, 0u, 0u}};

    f.dev.fail_pin_at = 2u; /* first pin succeeds, second fails */
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 20u, 1u, batch, 2u) ==
              NULLARC_NATIVE_RES_ERR_TRANSPORT, "second pin failure");
    CHECK(f.dev.pin_calls == 2u && f.dev.unpin_calls == 1u, "first pin rolled back");
    CHECK(fake_total_pins(&f.dev) == 0u, "no pin left after rollback");
    nullarc_native_res_info info;
    CHECK(nullarc_native_res_query(f.mgr, a, &info) == NULLARC_NATIVE_RES_OK &&
              info.in_flight_count == 0u && info.state == NULLARC_NATIVE_RES_STATE_LIVE,
          "resource A rolled back");
    CHECK(nullarc_native_res_query(f.mgr, b, &info) == NULLARC_NATIVE_RES_OK &&
              info.in_flight_count == 0u, "resource B rolled back");
    nullarc_native_res_stats st;
    nullarc_native_res_get_stats(f.mgr, &st);
    CHECK(st.active_usages == 0u && st.pins_failed == 1u && st.pins_ok == 1u,
          "pin telemetry and no active usage");

    /* Retry succeeds once fault is cleared; unpin failure still retires the usage. */
    f.dev.fail_pin_at = 0u;
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 20u, 1u, batch, 2u) == NULLARC_NATIVE_RES_OK,
          "acquire retry");
    CHECK(fake_total_pins(&f.dev) == 2u, "both pin applied");
    CHECK(nullarc_native_res_release(f.mgr, a) == NULLARC_NATIVE_RES_OK, "release a");
    f.dev.fail_unpin_at = f.dev.unpin_calls + 1u; /* unpin of a fails */
    CHECK(nullarc_native_res_notify_completion(f.mgr, 20u, 1u) == NULLARC_NATIVE_RES_OK,
          "completion despite unpin failure");
    nullarc_native_res_get_stats(f.mgr, &st);
    CHECK(st.unpins_failed == 1u && st.active_usages == 0u, "unpin failure telemetry");
    CHECK(nullarc_native_res_validate(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE,
          "resource still reclaimed on completion");
    f.dev.fail_unpin_at = 0u;
    fake_clear_live(&f.dev);
    ifx_destroy(&f);
}

/* ---- 6. Overflow edge cases: placement fence, ranges, shared queue capacity ------------------------------------- */

static void test_overflow_edges(void)
{
    ifx f;
    CHECK(ifx_init(&f), "init");
    nullarc_native_res_heap_desc hd;
    memset(&hd, 0, sizeof(hd));
    hd.size_bytes = 64ull * 1024ull;
    hd.alignment = 4096u;
    hd.owner_queue_id = 0x91u;
    hd.type = NVMTL_HEAP_TYPE_PLACEMENT;
    nullarc_native_res_handle heap = 0ull;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_OK, "heap");

    nullarc_native_res_handle b = ifx_buffer(&f, 1024u);
    nullarc_native_res_binding bb = {b, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0x91u, UINT64_MAX, &bb, 1u) ==
              NULLARC_NATIVE_RES_OK, "queue at UINT64_MAX seq");

    nullarc_native_res_buffer_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.size = 4096u;
    nullarc_native_res_handle placed = 0ull;
    uint64_t allocs = f.dev.alloc_calls;
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap, 0u, &pd, NVMTL_HEAP_HAZARD_TRACKED,
                                               &placed) == NULLARC_NATIVE_RES_ERR_OVERFLOW,
          "placement next-fence overflow rejected");
    CHECK(placed == 0ull && f.dev.alloc_calls == allocs, "placement overflow allocates nothing");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 0x91u, UINT64_MAX) == NULLARC_NATIVE_RES_OK,
          "complete max seq");
    CHECK(nullarc_native_res_release(f.mgr, b) == NULLARC_NATIVE_RES_OK, "release b");
    CHECK(nullarc_native_res_release(f.mgr, heap) == NULLARC_NATIVE_RES_OK, "release heap");
    CHECK(fake_live_count(&f.dev) == 0, "overflow fixture cleanup");

    /* Range arithmetic overflow and bitmap/atomic rejection. */
    nullarc_native_res_handle r = ifx_buffer(&f, 4096u);
    nullarc_native_res_binding rb = {r, UINT64_MAX - 7u, 16u};
    uint64_t pins = f.dev.pin_calls;
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0x92u, 1u, &rb, 1u) ==
              NULLARC_NATIVE_RES_ERR_OVERFLOW, "binding range overflow");
    CHECK(f.dev.pin_calls == pins, "overflow binding pins nothing");
    rb.offset = 0u; rb.size = 4097u;
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0x92u, 1u, &rb, 1u) ==
              NULLARC_NATIVE_RES_ERR_OOB, "binding range OOB");
    rb.offset = 1u; rb.size = 0u;
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0x92u, 1u, &rb, 1u) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "size==0 requires offset 0");
    rb.offset = 0u;
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0x92u, 1u, &rb, 1u) == NULLARC_NATIVE_RES_OK,
          "valid binding after rejects");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 0x92u, 1u) == NULLARC_NATIVE_RES_OK, "complete");
    CHECK(nullarc_native_res_release(f.mgr, r) == NULLARC_NATIVE_RES_OK, "release r");

    /* Heap child on wrong queue rejected before any pin/use. */
    nullarc_native_res_buffer_desc cd;
    memset(&cd, 0, sizeof(cd));
    cd.size = 4096u;
    nullarc_native_res_handle child = 0ull;
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &cd, NVMTL_HEAP_HAZARD_TRACKED, &child) ==
              NULLARC_NATIVE_RES_ERR_STALE, "heap closed rejects child");
    ifx_destroy(&f);

    /* Heap child wrong-queue acquisition on a live heap. */
    CHECK(ifx_init(&f), "init 2");
    hd.owner_queue_id = 0x93u;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_OK, "heap2");
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &cd, NVMTL_HEAP_HAZARD_TRACKED, &child) ==
              NULLARC_NATIVE_RES_OK, "child2");
    nullarc_native_res_binding cb = {child, 0u, 0u};
    pins = f.dev.pin_calls;
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0x99u, 1u, &cb, 1u) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "heap child wrong queue rejected");
    CHECK(f.dev.pin_calls == pins && fake_total_pins(&f.dev) == 0u, "wrong queue pins nothing");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0x93u, 1u, &cb, 1u) == NULLARC_NATIVE_RES_OK,
          "heap child owner queue ok");
    CHECK(fake_total_pins(&f.dev) == 1u, "heap child pins parent backing BO");
    CHECK(nullarc_native_res_release(f.mgr, child) == NULLARC_NATIVE_RES_OK, "release child2");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 0x93u, 1u) == NULLARC_NATIVE_RES_OK,
          "complete child2");
    CHECK(nullarc_native_res_release(f.mgr, heap) == NULLARC_NATIVE_RES_OK, "release heap2");
    CHECK(fake_live_count(&f.dev) == 0 && fake_total_pins(&f.dev) == 0u, "final cleanup");

    /* Reclaim callback sees the handle already stale. */
    f.expected_handle = 0ull;
    nullarc_native_res_handle cr = ifx_buffer(&f, 512u);
    f.expected_handle = cr;
    f.event_query_stale = 0;
    CHECK(nullarc_native_res_release(f.mgr, cr) == NULLARC_NATIVE_RES_OK, "release cr");
    CHECK(f.event_query_stale == 1, "reclaim callback sees stale handle");
    ifx_destroy(&f);
}

int main(void)
{
    test_config_validation();
    test_rejects_before_provider();
    test_capacity_limits();
    test_provider_faults();
    test_pin_rollback_and_unpin_failure();
    test_overflow_edges();
    printf("Item332 native resources (injected provider faults): %d checks, %d failures\n",
           g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
