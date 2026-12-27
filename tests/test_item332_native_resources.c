/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * tests/test_item332_native_resources.c - Item 332 (3E) offline tests against
 * the real resource module + real device adapter linked with the existing
 * nvmtl_native_device.c (mock in-memory transport) and nvmtl_native_heap.c.
 *
 * Real-module scope: nvmtl_native_device_bo_alloc/import/unref/pin/unpin and
 * nvmtl_native_va_validate_range are exercised through
 * nullarc_native_res_device_ops_native_device(); heap sub-allocation/aliasing
 * and deferred fences are exercised through the existing nvmtl_heap. The GPU
 * transport is the existing offline mock only: zero IOKit, zero GPU submits,
 * zero Vulkan/RADV/LLVM/Metal. Injected provider faults are in the separate
 * tests/test_item332_native_resources_inject.c suite.
 */
#define _DARWIN_C_SOURCE 1

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nullarc_native_resources.h"
#include "nvmtl_native_device.h"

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

typedef struct {
    nvmtl_native_mock_transport mock;
    nvmtl_native_device *dev;
    nullarc_native_res_manager *mgr;

    int surface_retain_calls;
    int surface_release_calls;
    uint32_t surface_last_id;
    uint32_t surface_last_plane;
    int surface_retain_result;
    int surface_live_bos_at_release;

    nullarc_native_res_reclaim_event events[128];
    int event_count;
    int callback_query_stale_ok;
    uint64_t expected_reclaim_handle;
} fixture;

static int fx_surface_retain(void *ctx, uint32_t surface_id, uint32_t plane)
{
    fixture *f = (fixture *)ctx;
    f->surface_retain_calls++;
    f->surface_last_id = surface_id;
    f->surface_last_plane = plane;
    return f->surface_retain_result;
}

static void fx_surface_release(void *ctx, uint32_t surface_id, uint32_t plane)
{
    fixture *f = (fixture *)ctx;
    f->surface_release_calls++;
    f->surface_last_id = surface_id;
    f->surface_last_plane = plane;
    f->surface_live_bos_at_release = f->mock.live_bos;
}

static void fx_reclaimed(void *ctx, const nullarc_native_res_reclaim_event *ev)
{
    fixture *f = (fixture *)ctx;
    if (f->event_count < (int)(sizeof(f->events) / sizeof(f->events[0])))
        f->events[f->event_count] = *ev;
    f->event_count++;
    if (f->expected_reclaim_handle != 0ull && ev->handle == f->expected_reclaim_handle) {
        nullarc_native_res_info info;
        nullarc_native_res_status st = nullarc_native_res_query(f->mgr, ev->handle, &info);
        if (st == NULLARC_NATIVE_RES_ERR_STALE) f->callback_query_stale_ok++;
    }
}

static const nullarc_native_res_reclaim_event *fx_last_event(const fixture *f)
{
    if (f->event_count <= 0) return NULL;
    int idx = f->event_count - 1;
    if (idx >= (int)(sizeof(f->events) / sizeof(f->events[0])))
        idx = (int)(sizeof(f->events) / sizeof(f->events[0])) - 1;
    return &f->events[idx];
}

static int fixture_init_ex(fixture *f, uint32_t max_resources, uint32_t max_leases,
                           uint32_t max_usages, uint32_t max_queues, int with_surface_ops)
{
    memset(f, 0, sizeof(*f));
    nvmtl_native_mock_init(&f->mock);
    nvmtl_native_device_config dcfg;
    nvmtl_native_device_config_init(&dcfg, nvmtl_native_mock_ops(&f->mock));
    if (nvmtl_native_device_create(&dcfg, &f->dev) != NVMTL_NATIVE_OK) return 0;

    nullarc_native_res_config cfg;
    nullarc_native_res_config_init(&cfg, nullarc_native_res_device_ops_native_device(f->dev));
    if (with_surface_ops) {
        cfg.iosurface.ctx = f;
        cfg.iosurface.retain = fx_surface_retain;
        cfg.iosurface.release = fx_surface_release;
    }
    cfg.notify.ctx = f;
    cfg.notify.on_reclaimed = fx_reclaimed;
    cfg.max_resources = max_resources;
    cfg.max_leases = max_leases;
    cfg.max_usage_entries = max_usages;
    cfg.max_queues = max_queues;
    if (nullarc_native_res_manager_create(&cfg, &f->mgr) != NULLARC_NATIVE_RES_OK) {
        nvmtl_native_device_destroy(f->dev);
        nvmtl_native_mock_cleanup(&f->mock);
        return 0;
    }
    return 1;
}

static int fixture_init(fixture *f)
{
    return fixture_init_ex(f, 0u, 0u, 0u, 0u, 1);
}

static void fixture_destroy(fixture *f)
{
    if (f->mgr) nullarc_native_res_manager_destroy(f->mgr);
    f->mgr = NULL;
    if (f->dev) nvmtl_native_device_destroy(f->dev);
    f->dev = NULL;
    nvmtl_native_mock_cleanup(&f->mock);
}

static nullarc_native_res_handle make_buffer(fixture *f, uint64_t size, uint32_t flags)
{
    nullarc_native_res_buffer_desc d;
    memset(&d, 0, sizeof(d));
    d.size = size;
    d.flags = flags;
    nullarc_native_res_handle h = 0ull;
    nullarc_native_res_status st = nullarc_native_res_buffer_create(f->mgr, &d, &h);
    CHECK(st == NULLARC_NATIVE_RES_OK, "make_buffer(%llu) failed: %s",
          (unsigned long long)size, nullarc_native_res_status_name(st));
    return h;
}

static uint32_t device_pin_count(fixture *f)
{
    nvmtl_native_device_stats st;
    nvmtl_native_device_get_stats(f->dev, &st);
    return st.total_pins;
}

/* ---- 1. Handle generation, stale handles, wrong kind, ownership refs ------------------------------------------- */

static void test_handle_lifecycle(void)
{
    fixture f;
    CHECK(fixture_init(&f), "fixture init");
    CHECK(nullarc_native_res_abi_version() == 1u, "abi version");
    CHECK(strcmp(nullarc_native_res_status_name(NULLARC_NATIVE_RES_ERR_STALE), "STALE") == 0,
          "status name");
    CHECK(strcmp(nullarc_native_res_kind_name(NULLARC_NATIVE_RES_KIND_TEXTURE), "TEXTURE") == 0,
          "kind name");
    CHECK(strcmp(nullarc_native_res_state_name(NULLARC_NATIVE_RES_STATE_CLOSING), "CLOSING") == 0,
          "state name");

    CHECK(nullarc_native_res_handle_make(0, 1) == 0x0000000100000000ull, "handle make idx0 gen1");
    CHECK(nullarc_native_res_handle_make(5, 2) == 0x0000000200000005ull, "handle make idx5 gen2");
    CHECK(nullarc_native_res_handle_make(7, 0) == 0ull, "handle make gen0 is zero");
    CHECK(nullarc_native_res_handle_index(0x0000000200000005ull) == 5u, "handle index");
    CHECK(nullarc_native_res_handle_generation(0x0000000200000005ull) == 2u, "handle generation");
    CHECK(nullarc_native_res_handle_is_valid(0ull) == 0, "zero handle invalid");
    CHECK(nullarc_native_res_handle_is_valid(5ull) == 0, "gen0 handle invalid");
    CHECK(nullarc_native_res_handle_is_valid(0x0000000100000000ull) == 1, "idx0 gen1 valid");

    CHECK(nullarc_native_res_validate(NULL, 0ull) == NULLARC_NATIVE_RES_ERR_INVALID, "null mgr");
    CHECK(nullarc_native_res_validate(f.mgr, 0ull) == NULLARC_NATIVE_RES_ERR_INVALID, "zero handle invalid");
    CHECK(nullarc_native_res_validate(f.mgr, 5ull) == NULLARC_NATIVE_RES_ERR_INVALID, "gen0 invalid");
    CHECK(nullarc_native_res_validate(f.mgr, nullarc_native_res_handle_make(2000u, 1u)) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "index beyond max_resources invalid");
    CHECK(nullarc_native_res_validate(f.mgr, nullarc_native_res_handle_make(10u, 1u)) ==
              NULLARC_NATIVE_RES_ERR_STALE, "unused slot stale");

    nullarc_native_res_buffer_desc d;
    memset(&d, 0, sizeof(d));
    d.size = 4096u;
    nullarc_native_res_handle a = 0ull;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &a) == NULLARC_NATIVE_RES_OK, "create A");
    CHECK(a != 0ull && nullarc_native_res_handle_is_valid(a), "A handle valid");
    CHECK(nullarc_native_res_handle_index(a) == 0u, "A index 0");
    CHECK(nullarc_native_res_handle_generation(a) == 1u, "A generation 1");
    CHECK(f.mock.live_bos == 1u && f.mock.total_bo_allocs == 1u, "A owns one device BO");
    CHECK(device_pin_count(&f) == 0u, "A not pinned");

    nullarc_native_res_info info;
    CHECK(nullarc_native_res_query(f.mgr, a, &info) == NULLARC_NATIVE_RES_OK, "query A");
    CHECK(info.abi_version == 1u && info.struct_size == (uint32_t)sizeof(info), "info header");
    CHECK(info.kind == NULLARC_NATIVE_RES_KIND_BUFFER, "A kind");
    CHECK(info.state == NULLARC_NATIVE_RES_STATE_LIVE, "A live");
    CHECK(info.user_refs == 1u && info.lease_count == 0u && info.in_flight_count == 0u, "A refs");
    CHECK(info.gpu_va != 0ull && info.size_bytes == 4096u && info.backing_size == 4096u, "A geometry");
    CHECK(info.alignment == 4096u && info.heap_handle == 0ull && info.imported == 0u, "A defaults");
    CHECK(info.cpu_ptr == NULL, "A unmapped");
    CHECK(nullarc_native_res_validate(f.mgr, a) == NULLARC_NATIVE_RES_OK, "validate A");

    CHECK(nullarc_native_res_retain(f.mgr, a) == NULLARC_NATIVE_RES_OK, "retain A");
    CHECK(nullarc_native_res_query(f.mgr, a, &info) == NULLARC_NATIVE_RES_OK && info.user_refs == 2u,
          "A refs 2");
    CHECK(nullarc_native_res_release(f.mgr, a) == NULLARC_NATIVE_RES_OK, "release A once");
    CHECK(f.mock.live_bos == 1u, "A still alive with one ref");
    CHECK(f.event_count == 0, "no reclaim with live ref");
    CHECK(nullarc_native_res_release(f.mgr, a) == NULLARC_NATIVE_RES_OK, "release A final");
    CHECK(f.mock.live_bos == 0u && f.mock.total_bo_frees == 1u, "A freed BO");
    CHECK(f.event_count == 1, "one reclaim event");
    const nullarc_native_res_reclaim_event *ev = fx_last_event(&f);
    CHECK(ev && ev->handle == a && ev->kind == NULLARC_NATIVE_RES_KIND_BUFFER &&
              ev->reclaim_kind == NULLARC_NATIVE_RES_RECLAIM_IMMEDIATE &&
              ev->queue_id == 0ull && ev->seq == 0ull,
          "immediate reclaim event fields");

    /* Stale handle after reclaim. */
    CHECK(nullarc_native_res_validate(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE, "A stale validate");
    CHECK(nullarc_native_res_query(f.mgr, a, &info) == NULLARC_NATIVE_RES_ERR_STALE, "A stale query");
    CHECK(nullarc_native_res_retain(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE, "A stale retain");
    CHECK(nullarc_native_res_release(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE, "A stale release");
    nullarc_native_res_lease lease = 0ull;
    CHECK(nullarc_native_res_lease_acquire(f.mgr, a, &lease) == NULLARC_NATIVE_RES_ERR_STALE,
          "A stale lease");
    nullarc_native_res_binding binding = {a, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 7u, 1u, &binding, 1u) ==
              NULLARC_NATIVE_RES_ERR_STALE, "A stale submit");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, a, 0u, 1u, NULL) ==
              NULLARC_NATIVE_RES_ERR_STALE, "A stale range");

    /* Slot reuse bumps generation; old handle stays stale. */
    nullarc_native_res_handle a2 = 0ull;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &a2) == NULLARC_NATIVE_RES_OK, "create A2");
    CHECK(nullarc_native_res_handle_index(a2) == 0u, "A2 reuses slot 0");
    CHECK(nullarc_native_res_handle_generation(a2) == 2u, "A2 generation 2");
    CHECK(a2 != a, "A2 handle differs");
    CHECK(nullarc_native_res_validate(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE, "A still stale");
    CHECK(nullarc_native_res_validate(f.mgr, a2) == NULLARC_NATIVE_RES_OK, "A2 valid");

    /* Wrong-kind handle rejected by typed APIs. */
    nullarc_native_res_texture_desc td;
    memset(&td, 0, sizeof(td));
    td.width = 8u;
    td.height = 8u;
    td.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    nullarc_native_res_handle tex = 0ull;
    CHECK(nullarc_native_res_texture_create(f.mgr, &td, &tex) == NULLARC_NATIVE_RES_OK, "create tex");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, tex, 0u, 4u, NULL) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "texture handle rejected by buffer API");
    CHECK(nullarc_native_res_texture_subresource(f.mgr, a2, 0u, 0u, 0u, NULL) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "buffer handle rejected by texture API");
    CHECK(nullarc_native_res_heap_query(f.mgr, a2, NULL) == NULLARC_NATIVE_RES_ERR_INVALID,
          "buffer handle rejected by heap API");
    CHECK(nullarc_native_res_release(f.mgr, tex) == NULLARC_NATIVE_RES_OK, "release tex");
    CHECK(nullarc_native_res_release(f.mgr, a2) == NULLARC_NATIVE_RES_OK, "release A2");

    /* CPU mapped standalone buffer exposes the device CPU pointer. */
    nullarc_native_res_buffer_desc mapped = d;
    mapped.size = 8192u;
    mapped.flags = NVMTL_NATIVE_BO_CPU_MAPPED;
    nullarc_native_res_handle m = 0ull;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &mapped, &m) == NULLARC_NATIVE_RES_OK, "mapped create");
    CHECK(nullarc_native_res_query(f.mgr, m, &info) == NULLARC_NATIVE_RES_OK &&
              info.cpu_ptr != NULL && info.flags == NVMTL_NATIVE_BO_CPU_MAPPED,
          "mapped cpu_ptr");
    if (info.cpu_ptr) {
        memset(info.cpu_ptr, 0x5A, 64);
        CHECK(((unsigned char *)info.cpu_ptr)[63] == 0x5Au, "mapped memory writable");
    }
    CHECK(nullarc_native_res_release(f.mgr, m) == NULLARC_NATIVE_RES_OK, "release mapped");
    CHECK(f.mock.live_bos == 0u && device_pin_count(&f) == 0u, "no BO leak after lifecycle");

    fixture_destroy(&f);
    CHECK(f.mock.live_bos == 0u, "fixture cleanup live_bos 0");
}

/* ---- 2. Buffer descriptor, overflow, out-of-bounds and provider failures --------------------------------------- */

static void test_buffer_bounds_and_errors(void)
{
    fixture f;
    CHECK(fixture_init(&f), "fixture init");
    uint32_t allocs_before = (uint32_t)f.mock.total_bo_allocs;
    nullarc_native_res_handle h = 0ull;
    nullarc_native_res_buffer_desc d;
    memset(&d, 0, sizeof(d));

    CHECK(nullarc_native_res_buffer_create(f.mgr, NULL, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "null desc");
    d.size = 0u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_INVALID, "zero size");
    d.size = 4096u;
    d.flags = NVMTL_NATIVE_BO_IOSURFACE;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "IOSURFACE flag rejected by create");
    d.flags = NVMTL_NATIVE_BO_RING;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "RING flag rejected");
    d.flags = 0x80000000u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "unknown flag rejected");
    d.flags = 0u;
    d.alignment = 1000u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "non-pow2 alignment");
    d.alignment = 2048u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "alignment below page");
    d.alignment = 8192u;
    d.reserved = 1u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "reserved nonzero");
    d.reserved = 0u;
    d.alignment = 0u;
    d.flags = NVMTL_NATIVE_BO_TILED;
    d.alignment = 4096u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "tiled needs 64KiB alignment");
    d.flags = 0u;
    d.alignment = 0u;
    d.size = NULLARC_NATIVE_RES_MAX_BO_BYTES + 1ull;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_OVERFLOW,
          "oversize buffer overflow");
    d.size = UINT64_MAX;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_OVERFLOW,
          "UINT64_MAX buffer overflow");
    CHECK(f.mock.total_bo_allocs == allocs_before, "rejected descriptors never call BO provider");
    CHECK(f.mock.live_bos == 0u, "no BO leaked by rejects");

    /* Valid odd logical size (page-rounded backing). */
    d.size = 1000u;
    d.alignment = 0u;
    CHECK(nullarc_native_res_buffer_create(f.mgr, &d, &h) == NULLARC_NATIVE_RES_OK, "1000B create");
    nullarc_native_res_info info;
    CHECK(nullarc_native_res_query(f.mgr, h, &info) == NULLARC_NATIVE_RES_OK, "query 1000B");
    CHECK(info.size_bytes == 1000u && info.backing_size == 4096u && info.alignment == 4096u,
          "logical vs backing size");

    nullarc_native_res_byte_range r;
    memset(&r, 0xEE, sizeof(r));
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, 0u, 1000u, &r) == NULLARC_NATIVE_RES_OK,
          "full range ok");
    CHECK(r.offset == 0u && r.size == 1000u && r.gpu_va == info.gpu_va, "full range fields");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, 999u, 1u, &r) == NULLARC_NATIVE_RES_OK &&
              r.gpu_va == info.gpu_va + 999u, "last byte range");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, 1000u, 1u, &r) ==
              NULLARC_NATIVE_RES_ERR_OOB, "one past logical end OOB");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, 0u, 1001u, &r) ==
              NULLARC_NATIVE_RES_ERR_OOB, "range longer than logical size OOB");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, UINT64_MAX, 1u, &r) ==
              NULLARC_NATIVE_RES_ERR_OVERFLOW, "huge offset wraps to overflow");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, 5000u, 1u, &r) ==
              NULLARC_NATIVE_RES_ERR_OOB, "large offset OOB");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, 1u, UINT64_MAX, &r) ==
              NULLARC_NATIVE_RES_ERR_OVERFLOW, "offset+size overflow");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, UINT64_MAX - 3u, 8u, &r) ==
              NULLARC_NATIVE_RES_ERR_OVERFLOW, "wrapping range overflow");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, 0u, 0u, &r) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "zero size invalid");

    /* Tiled default alignment path. */
    nullarc_native_res_handle tiled = 0ull;
    nullarc_native_res_buffer_desc td = {.size = 4096u, .alignment = 0u, .flags = NVMTL_NATIVE_BO_TILED};
    CHECK(nullarc_native_res_buffer_create(f.mgr, &td, &tiled) == NULLARC_NATIVE_RES_OK, "tiled create");
    CHECK(nullarc_native_res_query(f.mgr, tiled, &info) == NULLARC_NATIVE_RES_OK &&
              info.alignment == 65536u && info.backing_size == 65536u,
          "tiled 64KiB alignment");

    /* Provider failure propagates and exposes no BO. */
    f.mock.fail_bo_alloc = 1;
    nullarc_native_res_handle failed = 0ull;
    nullarc_native_res_buffer_desc fd = {.size = 4096u};
    CHECK(nullarc_native_res_buffer_create(f.mgr, &fd, &failed) == NULLARC_NATIVE_RES_ERR_TRANSPORT,
          "provider failure maps to TRANSPORT");
    CHECK(failed == 0ull && f.mock.live_bos == 2u, "provider failure leaks nothing");
    f.mock.fail_bo_alloc = 0;

    CHECK(nullarc_native_res_release(f.mgr, h) == NULLARC_NATIVE_RES_OK, "release 1000B");
    CHECK(nullarc_native_res_release(f.mgr, tiled) == NULLARC_NATIVE_RES_OK, "release tiled");

    nullarc_native_res_stats st;
    nullarc_native_res_get_stats(f.mgr, &st);
    CHECK(st.reject_invalid > 0u && st.reject_overflow > 0u && st.reject_oob > 0u &&
              st.reject_transport > 0u,
          "reject telemetry populated");
    CHECK(st.active_resources == 0u, "no active resources");
    fixture_destroy(&f);
    CHECK(f.mock.live_bos == 0u, "cleanup live_bos 0");
}

/* ---- 3. Texture layout, subresources, regions, overflow -------------------------------------------------------- */

static void test_texture_layout_and_bounds(void)
{
    fixture f;
    CHECK(fixture_init(&f), "fixture init");
    nullarc_native_res_pixel_format_info fi;
    CHECK(nullarc_native_res_pixel_format_query(NULLARC_NATIVE_RES_FMT_RGBA8_UNORM, &fi) ==
              NULLARC_NATIVE_RES_OK && fi.bytes_per_texel == 4u && fi.is_depth == 0u,
          "RGBA8 format query");
    CHECK(nullarc_native_res_pixel_format_query(NULLARC_NATIVE_RES_FMT_D32_FLOAT, &fi) ==
              NULLARC_NATIVE_RES_OK && fi.bytes_per_texel == 4u && fi.is_depth == 1u,
          "D32F format query");
    CHECK(nullarc_native_res_pixel_format_query(999u, &fi) == NULLARC_NATIVE_RES_ERR_INVALID,
          "bad format query");

    uint32_t allocs_before = (uint32_t)f.mock.total_bo_allocs;
    nullarc_native_res_handle t = 0ull;
    nullarc_native_res_texture_desc d;
    memset(&d, 0, sizeof(d));
    d.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    d.width = 0u; d.height = 8u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_INVALID, "zero width");
    d.width = 16385u; d.height = 8u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_INVALID, "width > max");
    d.width = 8u; d.height = 8u; d.pixel_format = 0u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_INVALID, "bad format");
    d.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM; d.depth = 2049u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_INVALID, "depth > max");
    d.depth = 0u; d.array_layers = 2049u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_INVALID, "layers > max");
    d.array_layers = 0u; d.mip_levels = 17u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_INVALID, "mips > max");
    d.width = 3u; d.height = 3u; d.mip_levels = 3u;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_INVALID,
          "mips exceed floor(log2(maxdim))+1");
    d.mip_levels = 1u; d.flags = NVMTL_NATIVE_BO_RING;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_INVALID,
          "texture RING rejected");
    d.flags = 0u; d.width = 16384u; d.height = 16384u; d.depth = 2048u; d.array_layers = 2048u;
    d.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA32_FLOAT;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_ERR_OVERFLOW,
          "huge texture total overflow");
    CHECK(f.mock.total_bo_allocs == allocs_before, "rejected textures never allocate");

    /* 256x256 RGBA8, 3 mips. */
    memset(&d, 0, sizeof(d));
    d.width = 256u; d.height = 256u; d.mip_levels = 3u;
    d.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_OK, "256 mip3 create");
    nullarc_native_res_info info;
    CHECK(nullarc_native_res_query(f.mgr, t, &info) == NULLARC_NATIVE_RES_OK, "query texture");
    CHECK(info.kind == NULLARC_NATIVE_RES_KIND_TEXTURE &&
              info.tex_width == 256u && info.tex_height == 256u &&
              info.tex_depth == 1u && info.tex_layers == 1u && info.tex_mips == 3u &&
              info.tex_pixel_format == NULLARC_NATIVE_RES_FMT_RGBA8_UNORM,
          "texture metadata");
    CHECK(info.size_bytes == 344064u && info.backing_size == 344064u, "texture total bytes");

    nullarc_native_res_texture_subresource_info sub;
    CHECK(nullarc_native_res_texture_subresource(f.mgr, t, 0u, 0u, 0u, &sub) == NULLARC_NATIVE_RES_OK,
          "mip0 sub");
    CHECK(sub.offset == 0u && sub.size == 262144u && sub.row_pitch == 1024u &&
              sub.width == 256u && sub.height == 256u && sub.gpu_va == info.gpu_va,
          "mip0 layout");
    CHECK(nullarc_native_res_texture_subresource(f.mgr, t, 1u, 0u, 0u, &sub) == NULLARC_NATIVE_RES_OK,
          "mip1 sub");
    CHECK(sub.offset == 262144u && sub.size == 65536u && sub.row_pitch == 512u &&
              sub.width == 128u && sub.height == 128u && sub.gpu_va == info.gpu_va + 262144u,
          "mip1 layout");
    CHECK(nullarc_native_res_texture_subresource(f.mgr, t, 2u, 0u, 0u, &sub) == NULLARC_NATIVE_RES_OK,
          "mip2 sub");
    CHECK(sub.offset == 327680u && sub.size == 16384u && sub.row_pitch == 256u &&
              sub.width == 64u && sub.height == 64u,
          "mip2 layout");
    CHECK(nullarc_native_res_texture_subresource(f.mgr, t, 3u, 0u, 0u, &sub) ==
              NULLARC_NATIVE_RES_ERR_OOB, "mip OOB");
    CHECK(nullarc_native_res_texture_subresource(f.mgr, t, 0u, 1u, 0u, &sub) ==
              NULLARC_NATIVE_RES_ERR_OOB, "layer OOB");
    CHECK(nullarc_native_res_texture_subresource(f.mgr, t, 0u, 0u, 1u, &sub) ==
              NULLARC_NATIVE_RES_ERR_OOB, "slice OOB");

    nullarc_native_res_texture_region rg;
    memset(&rg, 0, sizeof(rg));
    rg.mip_level = 0u; rg.array_layer = 0u; rg.depth_slice = 0u;
    rg.x = 10u; rg.y = 20u; rg.width = 100u; rg.height = 50u; rg.depth = 1u;
    nullarc_native_res_byte_range br;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) == NULLARC_NATIVE_RES_OK,
          "region ok");
    CHECK(br.offset == 20ull * 1024ull + 10ull * 4ull &&
              br.size == 49ull * 1024ull + 100ull * 4ull &&
              br.gpu_va == info.gpu_va + br.offset,
          "region byte range");
    rg.x = 250u; rg.width = 10u;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) ==
              NULLARC_NATIVE_RES_ERR_OOB, "region x+width OOB");
    rg.x = UINT32_MAX; rg.width = 2u;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) ==
              NULLARC_NATIVE_RES_ERR_OOB, "region x wrap OOB");
    rg.x = 0u; rg.width = 0u;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "zero region width");
    rg.width = 4u; rg.depth = 2u;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "region depth must be 1");
    rg.depth = 1u; rg.mip_level = 2u; rg.x = 0u; rg.y = 0u; rg.width = 64u; rg.height = 64u;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) == NULLARC_NATIVE_RES_OK,
          "mip2 full region");
    rg.array_layer = 1u;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) ==
              NULLARC_NATIVE_RES_ERR_OOB, "region layer OOB");
    CHECK(nullarc_native_res_release(f.mgr, t) == NULLARC_NATIVE_RES_OK, "release 256 mip3");

    /* Odd dimensions, depth slices and array layers, row alignment to 256 B. */
    memset(&d, 0, sizeof(d));
    d.width = 3u; d.height = 5u; d.depth = 4u; d.array_layers = 2u;
    d.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_OK, "odd texture create");
    CHECK(nullarc_native_res_query(f.mgr, t, &info) == NULLARC_NATIVE_RES_OK &&
              info.size_bytes == 10240u && info.backing_size == 12288u,
          "odd texture total/backing");
    CHECK(nullarc_native_res_texture_subresource(f.mgr, t, 0u, 1u, 3u, &sub) == NULLARC_NATIVE_RES_OK,
          "odd subresource");
    CHECK(sub.offset == 1ull * 5120ull + 3ull * 1280ull && sub.size == 1280u &&
              sub.row_pitch == 256u && sub.width == 3u && sub.height == 5u &&
              sub.gpu_va == info.gpu_va + 8960u,
          "odd subresource layout");
    memset(&rg, 0, sizeof(rg));
    rg.x = 2u; rg.y = 4u; rg.width = 1u; rg.height = 1u; rg.depth = 1u;
    rg.array_layer = 1u; rg.depth_slice = 3u;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) == NULLARC_NATIVE_RES_OK,
          "odd region ok");
    CHECK(br.offset == 8960u + 4ull * 256ull + 2ull * 4ull && br.size == 4u,
          "odd region range");
    rg.depth_slice = 4u;
    CHECK(nullarc_native_res_texture_validate_region(f.mgr, t, &rg, &br) ==
              NULLARC_NATIVE_RES_ERR_OOB, "odd region slice OOB");
    CHECK(nullarc_native_res_release(f.mgr, t) == NULLARC_NATIVE_RES_OK, "release odd");

    /* Tiled alignment and depth format. */
    memset(&d, 0, sizeof(d));
    d.width = 64u; d.height = 64u; d.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    d.flags = NVMTL_NATIVE_BO_TILED;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_OK, "tiled texture create");
    CHECK(nullarc_native_res_query(f.mgr, t, &info) == NULLARC_NATIVE_RES_OK &&
              info.alignment == 65536u && info.size_bytes == 16384u && info.backing_size == 65536u,
          "tiled texture alignment");
    CHECK(nullarc_native_res_release(f.mgr, t) == NULLARC_NATIVE_RES_OK, "release tiled texture");

    d.flags = 0u; d.pixel_format = NULLARC_NATIVE_RES_FMT_D32_FLOAT;
    CHECK(nullarc_native_res_texture_create(f.mgr, &d, &t) == NULLARC_NATIVE_RES_OK, "D32F create");
    CHECK(nullarc_native_res_query(f.mgr, t, &info) == NULLARC_NATIVE_RES_OK &&
              info.size_bytes == 16384u && info.tex_pixel_format == NULLARC_NATIVE_RES_FMT_D32_FLOAT,
          "D32F layout");
    CHECK(nullarc_native_res_release(f.mgr, t) == NULLARC_NATIVE_RES_OK, "release D32F");

    fixture_destroy(&f);
    CHECK(f.mock.live_bos == 0u, "cleanup live_bos 0");
}

/* ---- 4. Heap ownership, sub-allocation, aliasing and deferred ranges ------------------------------------------ */

/* helper used by test_heap_and_aliasing to read a heap base VA */
static uint64_t hi2_base(nullarc_native_res_manager *mgr, nullarc_native_res_handle heap)
{
    nullarc_native_res_heap_info hi;
    if (nullarc_native_res_heap_query(mgr, heap, &hi) == NULLARC_NATIVE_RES_OK) return hi.base_va;
    return 0ull;
}

static void test_heap_and_aliasing(void)
{
    fixture f;
    CHECK(fixture_init(&f), "fixture init");
    nullarc_native_res_handle heap = 0ull;
    nullarc_native_res_heap_desc hd;
    memset(&hd, 0, sizeof(hd));
    hd.size_bytes = 256ull * 1024ull;
    hd.alignment = 4096u;
    hd.owner_queue_id = 0x33u;
    hd.type = NVMTL_HEAP_TYPE_PLACEMENT;

    uint32_t allocs_before = (uint32_t)f.mock.total_bo_allocs;
    hd.reserved = 1u;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_ERR_INVALID,
          "heap reserved rejected");
    hd.reserved = 0u; hd.size_bytes = 1000u;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_ERR_INVALID,
          "heap size not multiple 256");
    hd.size_bytes = 256ull * 1024ull; hd.alignment = 1024u;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_ERR_INVALID,
          "heap alignment below page");
    hd.alignment = 4096u; hd.owner_queue_id = 0u;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_ERR_INVALID,
          "heap owner queue zero");
    hd.owner_queue_id = 0x33u; hd.type = (nvmtl_heap_type)7;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_ERR_INVALID,
          "heap bad type");
    hd.type = NVMTL_HEAP_TYPE_PLACEMENT; hd.flags = NVMTL_NATIVE_BO_IOSURFACE;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_ERR_INVALID,
          "heap IOSURFACE flag rejected");
    hd.flags = 0u; hd.size_bytes = NULLARC_NATIVE_RES_MAX_BO_BYTES + 256ull;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_ERR_OVERFLOW,
          "heap oversize overflow");
    CHECK(f.mock.total_bo_allocs == allocs_before, "invalid heaps never allocate");

    hd.size_bytes = 256ull * 1024ull;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_OK, "heap create");
    CHECK(f.mock.live_bos == 1u, "heap backing BO allocated");
    nullarc_native_res_heap_info hi;
    CHECK(nullarc_native_res_heap_query(f.mgr, heap, &hi) == NULLARC_NATIVE_RES_OK, "heap query");
    CHECK(hi.state == NULLARC_NATIVE_RES_STATE_LIVE && hi.total_bytes == 256ull * 1024ull &&
              hi.base_va != 0ull && (hi.base_va & 255ull) == 0ull &&
              hi.owner_queue_id == 0x33u && hi.heap_type == NVMTL_HEAP_TYPE_PLACEMENT &&
              hi.backing_bo_handle != 0ull && hi.child_count == 0u &&
              hi.stats.total_bytes == 256ull * 1024ull && hi.stats.free_bytes == 256ull * 1024ull,
          "heap info fields");

    nullarc_native_res_byte_range br;
    CHECK(nullarc_native_res_heap_validate_range(f.mgr, heap, 0u, 256ull * 1024ull, &br) ==
              NULLARC_NATIVE_RES_OK && br.gpu_va == hi.base_va, "heap full range");
    CHECK(nullarc_native_res_heap_validate_range(f.mgr, heap, 256ull * 1024ull, 1u, &br) ==
              NULLARC_NATIVE_RES_ERR_OOB, "heap range OOB");
    CHECK(nullarc_native_res_heap_validate_range(f.mgr, heap, 1u, UINT64_MAX, &br) ==
              NULLARC_NATIVE_RES_ERR_OVERFLOW, "heap range overflow");
    CHECK(nullarc_native_res_heap_validate_range(f.mgr, heap, 0u, 0u, &br) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "heap range zero size");

    nullarc_native_res_buffer_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size = 4096u;
    nullarc_native_res_handle a = 0ull, b = 0ull, c = 0ull, d = 0ull;
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &bd, NVMTL_HEAP_HAZARD_TRACKED, &a) ==
              NULLARC_NATIVE_RES_OK, "heap auto A");
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &bd, NVMTL_HEAP_HAZARD_TRACKED, &b) ==
              NULLARC_NATIVE_RES_OK, "heap auto B");
    nullarc_native_res_info ia, ib, id;
    CHECK(nullarc_native_res_query(f.mgr, a, &ia) == NULLARC_NATIVE_RES_OK &&
              nullarc_native_res_query(f.mgr, b, &ib) == NULLARC_NATIVE_RES_OK,
          "query heap children");
    CHECK(ia.heap_handle == heap && ia.heap_offset == 0u && ia.gpu_va == hi.base_va &&
              ib.heap_offset == 4096u && ib.gpu_va == hi.base_va + 4096u &&
              ia.size_bytes == 4096u && ia.owner_queue_id == 0x33u &&
              ia.heap_alloc_id != 0u && ib.heap_alloc_id != ia.heap_alloc_id,
          "auto suballocation layout");
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, a, 0u, 4096u, &br) == NULLARC_NATIVE_RES_OK &&
              br.gpu_va == ia.gpu_va, "suballoc buffer range");

    nullarc_native_res_buffer_desc bad;
    memset(&bad, 0, sizeof(bad));
    bad.size = 4096u; bad.flags = NVMTL_NATIVE_BO_CPU_MAPPED;
    nullarc_native_res_handle tmp = 0ull;
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &bad, NVMTL_HEAP_HAZARD_TRACKED, &tmp) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "heap child rejects CPU_MAPPED flag");
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &bd, (nvmtl_heap_hazard_mode)9, &tmp) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "heap child rejects bad hazard");

    /* Non-aliasable overlap rejected. */
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap, 0u, &bd, NVMTL_HEAP_HAZARD_TRACKED, &c) ==
              NULLARC_NATIVE_RES_ERR_ALIAS, "overlap non-aliasable rejected");
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap, 128u, &bd, NVMTL_HEAP_HAZARD_TRACKED, &c) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "misaligned placement rejected");
    nullarc_native_res_buffer_desc big = bd;
    big.size = 128ull * 1024ull * 1024ull;
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &big, NVMTL_HEAP_HAZARD_TRACKED, &c) ==
              NULLARC_NATIVE_RES_ERR_NOMEM, "heap OOM mapped to NOMEM");

    /* Aliasable tracked overlay: A made aliasable, D placed with next owner fence. */
    CHECK(nullarc_native_res_heap_make_aliasable(f.mgr, a) == NULLARC_NATIVE_RES_OK, "make A aliasable");
    CHECK(nullarc_native_res_heap_make_aliasable(f.mgr, a) == NULLARC_NATIVE_RES_OK, "aliasable idempotent");
    CHECK(nullarc_native_res_heap_make_aliasable(f.mgr, heap) == NULLARC_NATIVE_RES_ERR_INVALID,
          "heap handle not aliasable");
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap, 0u, &bd, NVMTL_HEAP_HAZARD_TRACKED, &d) ==
              NULLARC_NATIVE_RES_OK, "tracked alias placement over aliasable A");
    CHECK(nullarc_native_res_query(f.mgr, d, &id) == NULLARC_NATIVE_RES_OK, "query alias D");
    CHECK(id.heap_offset == 0u && id.gpu_va == ia.gpu_va && id.heap_handle == heap &&
              id.hazard == NVMTL_HEAP_HAZARD_TRACKED,
          "alias D shares A range");
    CHECK(nullarc_native_res_heap_query(f.mgr, heap, &hi) == NULLARC_NATIVE_RES_OK, "heap query alias");
    CHECK(hi.child_count == 3u && hi.stats.live_alloc_count == 3u &&
              hi.stats.used_bytes == 8192u && hi.stats.alias_count >= 1u &&
              hi.stats.alias_tracked_count >= 1u,
          "heap alias accounting");

    /* Untracked direct placement overlay allowed on a Placement heap. */
    nullarc_native_res_handle e = 0ull, g = 0ull, h = 0ull;
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap, 16384u, &bd, NVMTL_HEAP_HAZARD_UNTRACKED, &e) ==
              NULLARC_NATIVE_RES_OK, "untracked placement E");
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap, 16384u, &bd, NVMTL_HEAP_HAZARD_UNTRACKED, &g) ==
              NULLARC_NATIVE_RES_OK, "untracked direct alias G");
    nullarc_native_res_info ie, ig;
    CHECK(nullarc_native_res_query(f.mgr, e, &ie) == NULLARC_NATIVE_RES_OK &&
              nullarc_native_res_query(f.mgr, g, &ig) == NULLARC_NATIVE_RES_OK &&
              ie.gpu_va == ig.gpu_va && ie.heap_offset == 16384u,
          "untracked alias shares range");
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap, 16384u, &bd, NVMTL_HEAP_HAZARD_TRACKED, &h) ==
              NULLARC_NATIVE_RES_ERR_ALIAS, "tracked overlay over untracked alias rejected");

    /* Release all children: placement children with fence 1 defer until owner queue completes seq 1. */
    CHECK(nullarc_native_res_release(f.mgr, a) == NULLARC_NATIVE_RES_OK, "release A");
    CHECK(nullarc_native_res_release(f.mgr, b) == NULLARC_NATIVE_RES_OK, "release B");
    CHECK(nullarc_native_res_release(f.mgr, d) == NULLARC_NATIVE_RES_OK, "release D");
    CHECK(nullarc_native_res_release(f.mgr, e) == NULLARC_NATIVE_RES_OK, "release E");
    CHECK(nullarc_native_res_release(f.mgr, g) == NULLARC_NATIVE_RES_OK, "release G");
    CHECK(nullarc_native_res_heap_query(f.mgr, heap, &hi) == NULLARC_NATIVE_RES_OK, "heap query deferred");
    CHECK(hi.child_count == 0u && hi.stats.live_alloc_count == 0u && hi.stats.deferred_count == 3u,
          "three placement ranges deferred in heap");
    CHECK(f.mock.live_bos == 1u, "heap backing BO still alive while deferred");
    const nullarc_native_res_reclaim_event *ev = fx_last_event(&f);
    CHECK(ev && ev->reclaim_kind == NULLARC_NATIVE_RES_RECLAIM_DEFERRED &&
              ev->queue_id == 0x33u && ev->seq == 1u,
          "deferred placement reclaim event carries owner queue/seq");

    /* Heap release while deferred: CLOSING, then auto-reclaim on owner completion. */
    CHECK(nullarc_native_res_release(f.mgr, heap) == NULLARC_NATIVE_RES_OK, "release heap");
    CHECK(nullarc_native_res_validate(f.mgr, heap) == NULLARC_NATIVE_RES_ERR_STALE,
          "closing heap without lease rejects validate");
    CHECK(nullarc_native_res_heap_query(f.mgr, heap, &hi) == NULLARC_NATIVE_RES_OK &&
              hi.state == NULLARC_NATIVE_RES_STATE_CLOSING,
          "heap closing while deferred");
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &bd, NVMTL_HEAP_HAZARD_TRACKED, &tmp) ==
              NULLARC_NATIVE_RES_ERR_STALE, "closing heap rejects new children");
    CHECK(f.mock.live_bos == 1u, "heap not reclaimed before completion");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 0x33u, 1u) == NULLARC_NATIVE_RES_OK,
          "notify heap owner queue seq 1");
    CHECK(f.mock.live_bos == 0u, "heap reclaimed after deferred retirement");
    CHECK(nullarc_native_res_validate(f.mgr, heap) == NULLARC_NATIVE_RES_ERR_STALE,
          "reclaimed heap handle stale");

    /* Placement alias deferred BUSY + reclaim; heap released with children auto-reclaims. */
    nullarc_native_res_handle heap2 = 0ull;
    hd.owner_queue_id = 0x44u;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap2) == NULLARC_NATIVE_RES_OK, "heap2 create");
    nullarc_native_res_handle c2 = 0ull, c3 = 0ull;
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap2, 0u, &bd, NVMTL_HEAP_HAZARD_TRACKED, &c2) ==
              NULLARC_NATIVE_RES_OK, "heap2 place c2");
    CHECK(nullarc_native_res_release(f.mgr, c2) == NULLARC_NATIVE_RES_OK, "release c2");
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap2, 0u, &bd, NVMTL_HEAP_HAZARD_TRACKED, &c3) ==
              NULLARC_NATIVE_RES_ERR_BUSY, "overlapping deferred range returns BUSY");
    CHECK(nullarc_native_res_heap_query(f.mgr, heap2, &hi) == NULLARC_NATIVE_RES_OK &&
              hi.stats.deferred_count == 1u && hi.stats.deferred_bytes == 4096u,
          "heap2 deferred accounting");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 0x44u, 1u) == NULLARC_NATIVE_RES_OK,
          "heap2 complete seq 1");
    CHECK(nullarc_native_res_heap_place_buffer(f.mgr, heap2, 0u, &bd, NVMTL_HEAP_HAZARD_TRACKED, &c3) ==
              NULLARC_NATIVE_RES_OK, "reuse range after deferred retirement");
    CHECK(nullarc_native_res_release(f.mgr, heap2) == NULLARC_NATIVE_RES_OK, "release heap2 with child");
    CHECK(nullarc_native_res_heap_query(f.mgr, heap2, &hi) == NULLARC_NATIVE_RES_OK &&
              hi.state == NULLARC_NATIVE_RES_STATE_CLOSING && hi.child_count == 1u,
          "heap2 closing with live child");
    CHECK(f.mock.live_bos == 1u, "heap2 backing BO held by child");
    CHECK(nullarc_native_res_release(f.mgr, c3) == NULLARC_NATIVE_RES_OK, "release c3");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 0x44u, 2u) == NULLARC_NATIVE_RES_OK,
          "heap2 complete seq 2");
    CHECK(f.mock.live_bos == 0u, "heap2 auto-reclaimed after last child");
    CHECK(nullarc_native_res_validate(f.mgr, heap2) == NULLARC_NATIVE_RES_ERR_STALE, "heap2 stale");

    /* Heap texture sub-allocation. */
    nullarc_native_res_handle heap3 = 0ull, tex_in_heap = 0ull;
    hd.owner_queue_id = 0x55u;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap3) == NULLARC_NATIVE_RES_OK, "heap3 create");
    nullarc_native_res_texture_desc td;
    memset(&td, 0, sizeof(td));
    td.width = 32u; td.height = 32u; td.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    CHECK(nullarc_native_res_heap_alloc_texture(f.mgr, heap3, &td, NVMTL_HEAP_HAZARD_TRACKED,
                                                &tex_in_heap) == NULLARC_NATIVE_RES_OK,
          "heap texture alloc");
    nullarc_native_res_info it;
    CHECK(nullarc_native_res_query(f.mgr, tex_in_heap, &it) == NULLARC_NATIVE_RES_OK &&
              it.kind == NULLARC_NATIVE_RES_KIND_TEXTURE && it.size_bytes == 8192u &&
              it.heap_handle == heap3 && it.gpu_va == hi2_base(f.mgr, heap3) + it.heap_offset,
          "heap texture info");
    nullarc_native_res_texture_subresource_info sub;
    CHECK(nullarc_native_res_texture_subresource(f.mgr, tex_in_heap, 0u, 0u, 0u, &sub) ==
              NULLARC_NATIVE_RES_OK && sub.offset == 0u && sub.size == 8192u && sub.row_pitch == 256u,
          "heap texture subresource");
    CHECK(nullarc_native_res_release(f.mgr, tex_in_heap) == NULLARC_NATIVE_RES_OK, "release heap texture");
    CHECK(nullarc_native_res_release(f.mgr, heap3) == NULLARC_NATIVE_RES_OK, "release heap3");
    CHECK(f.mock.live_bos == 0u, "heap3 reclaimed with no children");

    fixture_destroy(&f);
    CHECK(f.mock.live_bos == 0u, "cleanup live_bos 0");
}

/* ---- 5. Submission references, leases, deferred release, 3G bridge -------------------------------------------- */

static void test_submissions_and_leases(void)
{
    fixture f;
    CHECK(fixture_init(&f), "fixture init");
    nullarc_native_res_handle a = make_buffer(&f, 8192u, 0u);
    nullarc_native_res_handle b = make_buffer(&f, 4096u, 0u);
    CHECK(f.mock.live_bos == 2u, "two BOs");

    /* Whole-resource binding. */
    nullarc_native_res_binding bind = {a, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 1u, &bind, 1u) == NULLARC_NATIVE_RES_OK,
          "acquire A seq1");
    CHECK(device_pin_count(&f) == 1u, "A pinned once");
    nullarc_native_res_info info;
    CHECK(nullarc_native_res_query(f.mgr, a, &info) == NULLARC_NATIVE_RES_OK &&
              info.in_flight_count == 1u && info.state == NULLARC_NATIVE_RES_STATE_LIVE,
          "A in flight");
    CHECK(nullarc_native_res_release(f.mgr, a) == NULLARC_NATIVE_RES_OK, "release A while in flight");
    CHECK(f.mock.live_bos == 2u, "A not physically freed while in flight");
    CHECK(nullarc_native_res_query(f.mgr, a, &info) == NULLARC_NATIVE_RES_OK &&
              info.state == NULLARC_NATIVE_RES_STATE_CLOSING && info.user_refs == 0u &&
              info.in_flight_count == 1u,
          "A closing with in-flight reference");
    CHECK(nullarc_native_res_validate(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE,
          "closing without lease rejects validate");
    CHECK(nullarc_native_res_retain(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE, "closing rejects retain");
    nullarc_native_res_binding bind2 = {a, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 2u, &bind2, 1u) ==
              NULLARC_NATIVE_RES_ERR_STALE, "closing without lease rejects new submit");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 1u) == NULLARC_NATIVE_RES_OK,
          "complete seq1");
    CHECK(device_pin_count(&f) == 0u, "A unpinned on completion");
    CHECK(f.mock.live_bos == 1u, "A reclaimed on completion");
    CHECK(nullarc_native_res_validate(f.mgr, a) == NULLARC_NATIVE_RES_ERR_STALE, "A stale after reclaim");
    const nullarc_native_res_reclaim_event *ev = fx_last_event(&f);
    CHECK(ev && ev->handle == a && ev->reclaim_kind == NULLARC_NATIVE_RES_RECLAIM_DEFERRED &&
              ev->queue_id == 100u && ev->seq == 1u &&
              ev->terminal_state == (uint32_t)NULLARC_NATIVE_RES_TERMINAL_SUCCESS,
          "deferred reclaim event fields");

    /* Multiple submissions on the same resource; partial completion. */
    nullarc_native_res_binding bb = {b, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 2u, &bb, 1u) == NULLARC_NATIVE_RES_OK,
          "acquire B seq2");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 3u, &bb, 1u) == NULLARC_NATIVE_RES_OK,
          "acquire B seq3");
    CHECK(device_pin_count(&f) == 2u, "B pinned per submission");
    CHECK(nullarc_native_res_release(f.mgr, b) == NULLARC_NATIVE_RES_OK, "release B closing");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 2u) == NULLARC_NATIVE_RES_OK,
          "complete through seq2");
    CHECK(device_pin_count(&f) == 1u && f.mock.live_bos == 1u, "B still protected by seq3");
    CHECK(nullarc_native_res_query(f.mgr, b, &info) == NULLARC_NATIVE_RES_OK &&
              info.in_flight_count == 1u && info.state == NULLARC_NATIVE_RES_STATE_CLOSING,
          "B in flight 1");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 3u) == NULLARC_NATIVE_RES_OK,
          "complete seq3");
    CHECK(device_pin_count(&f) == 0u && f.mock.live_bos == 0u, "B reclaimed at seq3");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 3u) == NULLARC_NATIVE_RES_OK,
          "duplicate completion idempotent");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 2u) == NULLARC_NATIVE_RES_ERR_ORDER,
          "regressing completion ORDER");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 0u, 4u) == NULLARC_NATIVE_RES_ERR_INVALID,
          "zero queue invalid");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 0u) == NULLARC_NATIVE_RES_ERR_INVALID,
          "zero seq invalid");

    /* Sequence ordering, duplicates and atomic batch semantics. */
    nullarc_native_res_handle c = make_buffer(&f, 4096u, 0u);
    nullarc_native_res_handle d = make_buffer(&f, 4096u, 0u);
    nullarc_native_res_handle e = make_buffer(&f, 4096u, 0u);
    nullarc_native_res_binding bc = {c, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 5u, &bc, 1u) == NULLARC_NATIVE_RES_OK,
          "acquire C seq5");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 4u, &bc, 1u) == NULLARC_NATIVE_RES_ERR_ORDER,
          "decreasing seq ORDER");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 5u, &bc, 1u) == NULLARC_NATIVE_RES_ERR_INVALID,
          "duplicate resource+queue+seq invalid");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0u, 6u, &bc, 1u) == NULLARC_NATIVE_RES_ERR_INVALID,
          "zero queue invalid");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 0u, &bc, 1u) == NULLARC_NATIVE_RES_ERR_INVALID,
          "zero seq invalid");
    CHECK(nullarc_native_res_release(f.mgr, c) == NULLARC_NATIVE_RES_OK, "release C while in flight");
    nullarc_native_res_binding mixed[2] = {{d, 0u, 0u}, {e, 4000u, 200u}};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 6u, mixed, 2u) == NULLARC_NATIVE_RES_ERR_OOB,
          "batch OOB rejected");
    CHECK(device_pin_count(&f) == 1u, "batch rejection pins nothing");
    nullarc_native_res_binding dup[2] = {{d, 0u, 0u}, {d, 0u, 0u}};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 6u, dup, 2u) == NULLARC_NATIVE_RES_ERR_INVALID,
          "duplicate handle in batch rejected");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 6u, mixed, 0u) == NULLARC_NATIVE_RES_ERR_INVALID,
          "empty batch invalid");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 6u, NULL, 1u) == NULLARC_NATIVE_RES_ERR_INVALID,
          "null bindings invalid");
    nullarc_native_res_binding ok2[2] = {{d, 100u, 512u}, {e, 0u, 4096u}};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 6u, ok2, 2u) == NULLARC_NATIVE_RES_OK,
          "valid batch of two with subrange");
    CHECK(device_pin_count(&f) == 3u, "two more pins");
    CHECK(nullarc_native_res_release(f.mgr, d) == NULLARC_NATIVE_RES_OK, "release D");
    CHECK(nullarc_native_res_release(f.mgr, e) == NULLARC_NATIVE_RES_OK, "release E");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 5u) == NULLARC_NATIVE_RES_OK,
          "complete seq5");
    CHECK(nullarc_native_res_validate(f.mgr, c) == NULLARC_NATIVE_RES_ERR_STALE, "C reclaimed at 5");
    CHECK(nullarc_native_res_query(f.mgr, d, &info) == NULLARC_NATIVE_RES_OK &&
              info.in_flight_count == 1u && info.state == NULLARC_NATIVE_RES_STATE_CLOSING,
          "D waits for seq6");
    nullarc_native_res_handle z = make_buffer(&f, 1024u, 0u);
    nullarc_native_res_binding bz = {z, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 5u, &bz, 1u) == NULLARC_NATIVE_RES_ERR_STALE,
          "acquire at/below completed seq stale");
    CHECK(nullarc_native_res_release(f.mgr, z) == NULLARC_NATIVE_RES_OK, "release z");
    (void)bc;
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 6u) == NULLARC_NATIVE_RES_OK,
          "complete seq6");
    CHECK(f.mock.live_bos == 0u && device_pin_count(&f) == 0u, "all reclaimed");

    /* Lease protects a closing resource and allows plan-side submission. */
    nullarc_native_res_handle fl = make_buffer(&f, 4096u, 0u);
    nullarc_native_res_lease lease = 0ull;
    CHECK(nullarc_native_res_lease_acquire(f.mgr, fl, &lease) == NULLARC_NATIVE_RES_OK &&
              lease != 0ull && nullarc_native_res_handle_is_valid(lease),
          "lease acquire");
    nullarc_native_res_lease_info li;
    CHECK(nullarc_native_res_lease_describe(f.mgr, lease, &li) == NULLARC_NATIVE_RES_OK &&
              li.resource == fl && li.kind == NULLARC_NATIVE_RES_KIND_BUFFER &&
              li.size_bytes == 4096u && li.gpu_va != 0ull,
          "lease describe");
    CHECK(nullarc_native_res_query(f.mgr, fl, &info) == NULLARC_NATIVE_RES_OK &&
              info.lease_count == 1u, "lease count");
    CHECK(nullarc_native_res_release(f.mgr, fl) == NULLARC_NATIVE_RES_OK, "release leased resource");
    CHECK(f.mock.live_bos == 1u, "lease keeps resource alive");
    CHECK(nullarc_native_res_validate(f.mgr, fl) == NULLARC_NATIVE_RES_OK,
          "closing with lease validates");
    nullarc_native_res_binding bl = {fl, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 100u, 7u, &bl, 1u) == NULLARC_NATIVE_RES_OK,
          "submit closing resource via lease");
    CHECK(nullarc_native_res_lease_release(f.mgr, lease) == NULLARC_NATIVE_RES_OK, "release lease");
    CHECK(nullarc_native_res_lease_release(f.mgr, lease) == NULLARC_NATIVE_RES_ERR_STALE,
          "double lease release stale");
    CHECK(nullarc_native_res_lease_describe(f.mgr, lease, &li) == NULLARC_NATIVE_RES_ERR_STALE,
          "stale lease describe");
    CHECK(f.mock.live_bos == 1u, "in-flight keeps resource after lease release");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 100u, 7u) == NULLARC_NATIVE_RES_OK,
          "complete seq7");
    CHECK(f.mock.live_bos == 0u, "resource reclaimed after lease+completion");
    CHECK(nullarc_native_res_validate(f.mgr, fl) == NULLARC_NATIVE_RES_ERR_STALE, "fl stale");

    /* 3G callback bridge: validate_resource + per-resource resource_retire, out of order. */
    nullarc_native_res_handle g1 = make_buffer(&f, 2048u, 0u);
    nullarc_native_res_handle g2 = make_buffer(&f, 2048u, 0u);
    CHECK(nullarc_native_res_sync_validate_resource(f.mgr, g1) == 0, "sync validate live 0");
    CHECK(nullarc_native_res_sync_validate_resource(NULL, g1) != 0, "sync validate null ctx");
    nullarc_native_res_binding bg1 = {g1, 0u, 0u};
    nullarc_native_res_binding bg2 = {g2, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 200u, 1u, &bg1, 1u) == NULLARC_NATIVE_RES_OK,
          "bridge acquire g1 seq1");
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 200u, 2u, &bg2, 1u) == NULLARC_NATIVE_RES_OK,
          "bridge acquire g2 seq2");
    CHECK(nullarc_native_res_release(f.mgr, g1) == NULLARC_NATIVE_RES_OK, "release g1");
    CHECK(nullarc_native_res_release(f.mgr, g2) == NULLARC_NATIVE_RES_OK, "release g2");
    CHECK(nullarc_native_res_retire_submission_resource(f.mgr, g1, 200u, 2u, 3u, 0u) ==
              NULLARC_NATIVE_RES_ERR_STALE, "retire wrong seq rejected");
    CHECK(nullarc_native_res_retire_submission_resource(f.mgr, g1, 200u, 1u, 9u, 0u) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "retire invalid terminal state");
    CHECK(nullarc_native_res_retire_submission_resource(f.mgr, g1, 200u, 1u, 3u, 0u) ==
              NULLARC_NATIVE_RES_OK, "retire g1 success");
    CHECK(nullarc_native_res_sync_validate_resource(f.mgr, g1) != 0, "sync validate stale g1");
    CHECK(nullarc_native_res_query(f.mgr, g2, &info) == NULLARC_NATIVE_RES_OK &&
              info.in_flight_count == 1u,
          "g2 still in flight after out-of-order g1 retire");
    CHECK(nullarc_native_res_retire_submission_resource(f.mgr, g1, 200u, 1u, 3u, 0u) ==
              NULLARC_NATIVE_RES_ERR_STALE, "duplicate per-resource retire stale");
    CHECK(nullarc_native_res_retire_submission_resource(f.mgr, g2, 200u, 2u, 5u, 3u) ==
              NULLARC_NATIVE_RES_OK, "retire g2 terminated GPU_ERROR");
    const nullarc_native_res_reclaim_event *ev2 = fx_last_event(&f);
    CHECK(ev2 && ev2->handle == g2 && ev2->terminal_state == 5u &&
              ev2->terminal_reason == 3u && ev2->queue_id == 200u && ev2->seq == 2u,
          "terminal state/reason propagated to reclaim event");
    CHECK(f.mock.live_bos == 0u && device_pin_count(&f) == 0u, "bridge retire reclaims");

    /* UINT64_MAX sequence works and blocks farther reuse of that completed seq. */
    nullarc_native_res_handle maxseq = make_buffer(&f, 1024u, 0u);
    nullarc_native_res_binding bm = {maxseq, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 300u, UINT64_MAX, &bm, 1u) ==
              NULLARC_NATIVE_RES_OK, "acquire UINT64_MAX seq");
    CHECK(nullarc_native_res_release(f.mgr, maxseq) == NULLARC_NATIVE_RES_OK, "release maxseq");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 300u, UINT64_MAX) == NULLARC_NATIVE_RES_OK,
          "complete UINT64_MAX seq");
    CHECK(f.mock.live_bos == 0u, "maxseq reclaimed");

    /* Callback reentrancy: query inside reclaim callback observes stale handle. */
    nullarc_native_res_handle cr = make_buffer(&f, 4096u, 0u);
    f.expected_reclaim_handle = cr;
    f.callback_query_stale_ok = 0;
    CHECK(nullarc_native_res_release(f.mgr, cr) == NULLARC_NATIVE_RES_OK, "release callback resource");
    CHECK(f.callback_query_stale_ok == 1, "reclaim callback sees invalidated handle");

    fixture_destroy(&f);
    CHECK(f.mock.live_bos == 0u, "cleanup live_bos 0");
}

/* ---- 6. IOSurface import ownership and release boundary --------------------------------------------------------- */

static void test_iosurface_import(void)
{
    fixture f;
    CHECK(fixture_init_ex(&f, 0u, 0u, 0u, 0u, 1), "fixture init");
    nullarc_native_res_iosurface_desc d;
    memset(&d, 0, sizeof(d));
    d.surface_id = 42u;
    d.plane = 0u;
    d.size = 1024u * 1024u;
    nullarc_native_res_handle h = 0ull;

    nullarc_native_res_iosurface_desc bad = d;
    bad.surface_id = 0u;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &bad, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "zero surface id");
    bad = d; bad.plane = 1u;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &bad, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "nonzero plane rejected");
    bad = d; bad.flags = NVMTL_NATIVE_BO_CPU_MAPPED;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &bad, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "IOSurface import rejects CPU_MAPPED");
    bad = d; bad.flags = NVMTL_NATIVE_BO_IOSURFACE;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &bad, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "caller must not pass IOSURFACE flag");
    bad = d; bad.size = 0u;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &bad, &h) == NULLARC_NATIVE_RES_ERR_INVALID,
          "zero import size");
    bad = d; bad.size = NULLARC_NATIVE_RES_MAX_BO_BYTES + 1ull;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &bad, &h) == NULLARC_NATIVE_RES_ERR_OVERFLOW,
          "oversize import overflow");
    CHECK(f.mock.total_imports == 0u && f.surface_retain_calls == 0, "rejected imports touch nothing");

    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &d, &h) == NULLARC_NATIVE_RES_OK,
          "import iosurface buffer");
    CHECK(f.mock.total_imports == 1u && f.mock.live_bos == 1u, "transport import once");
    CHECK(f.surface_retain_calls == 1 && f.surface_last_id == 42u && f.surface_last_plane == 0u,
          "surface retained once");
    nullarc_native_res_info info;
    CHECK(nullarc_native_res_query(f.mgr, h, &info) == NULLARC_NATIVE_RES_OK && info.imported == 1u &&
              info.surface_id == 42u && info.plane == 0u && info.cpu_ptr == NULL &&
              info.size_bytes == 1024u * 1024u && info.backing_size == 1024u * 1024u,
          "imported buffer info");
    nullarc_native_res_byte_range br;
    CHECK(nullarc_native_res_buffer_validate_range(f.mgr, h, 4096u, 4096u, &br) == NULLARC_NATIVE_RES_OK,
          "imported range valid");

    nullarc_native_res_binding bind = {h, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 9u, 3u, &bind, 1u) == NULLARC_NATIVE_RES_OK,
          "imported in-flight");
    CHECK(device_pin_count(&f) == 1u, "imported BO pinned until EOP");
    CHECK(nullarc_native_res_release(f.mgr, h) == NULLARC_NATIVE_RES_OK, "release imported");
    CHECK(f.surface_release_calls == 0 && f.mock.live_bos == 1u,
          "surface release deferred while in flight");
    CHECK(nullarc_native_res_notify_completion(f.mgr, 9u, 3u) == NULLARC_NATIVE_RES_OK,
          "complete imported submission");
    CHECK(f.surface_release_calls == 1 && f.surface_last_id == 42u, "surface released once");
    CHECK(f.surface_live_bos_at_release == 0,
          "caller release callback runs only after BO was released");
    CHECK(f.mock.live_bos == 0u && device_pin_count(&f) == 0u, "imported BO released");
    CHECK(nullarc_native_res_validate(f.mgr, h) == NULLARC_NATIVE_RES_ERR_STALE, "import handle stale");

    /* Import failure leaves no BO / no surface reference. */
    f.mock.fail_import = 1;
    int retain_before = f.surface_retain_calls;
    int release_before = f.surface_release_calls;
    h = 0ull;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_TRANSPORT,
          "transport import failure");
    CHECK(h == 0ull && f.mock.live_bos == 0u && f.surface_retain_calls == retain_before &&
              f.surface_release_calls == release_before,
          "failed import no retain/no release/no BO");
    f.mock.fail_import = 0;

    /* Retain refusal rolls the imported BO back and never calls release. */
    f.surface_retain_result = 1;
    h = 0ull;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &d, &h) == NULLARC_NATIVE_RES_ERR_SURFACE,
          "retain refusal maps to SURFACE");
    CHECK(f.surface_retain_calls == retain_before + 1 && f.surface_release_calls == release_before &&
              f.mock.live_bos == 0u && h == 0ull,
          "retain refusal rolls BO back without release");
    f.surface_retain_result = 0;
    nullarc_native_res_stats st;
    nullarc_native_res_get_stats(f.mgr, &st);
    CHECK(st.surface_retain_failures == 1u && st.iosurface_imports == 1u && st.iosurface_releases == 1u,
          "surface telemetry");

    /* Imported linear texture; TILED and CPU_MAPPED refused for IOSurface texture. */
    nullarc_native_res_texture_desc td;
    memset(&td, 0, sizeof(td));
    td.width = 64u; td.height = 64u; td.pixel_format = NULLARC_NATIVE_RES_FMT_RGBA8_UNORM;
    nullarc_native_res_handle tex = 0ull;
    CHECK(nullarc_native_res_texture_import_iosurface(f.mgr, &td, 77u, 0u, &tex) == NULLARC_NATIVE_RES_OK,
          "import iosurface texture");
    CHECK(f.mock.total_imports == 3u, "texture import used transport import");
    CHECK(nullarc_native_res_query(f.mgr, tex, &info) == NULLARC_NATIVE_RES_OK &&
              info.kind == NULLARC_NATIVE_RES_KIND_TEXTURE && info.imported == 1u &&
              info.surface_id == 77u && info.size_bytes == 16384u && info.cpu_ptr == NULL,
          "imported texture info");
    nullarc_native_res_texture_subresource_info sub;
    CHECK(nullarc_native_res_texture_subresource(f.mgr, tex, 0u, 0u, 0u, &sub) == NULLARC_NATIVE_RES_OK &&
              sub.offset == 0u && sub.size == 16384u && sub.row_pitch == 256u,
          "imported texture subresource");
    int rel_before = f.surface_release_calls;
    CHECK(nullarc_native_res_release(f.mgr, tex) == NULLARC_NATIVE_RES_OK, "release imported texture");
    CHECK(f.surface_release_calls == rel_before + 1 && f.mock.live_bos == 0u,
          "imported texture surface release after BO release");

    nullarc_native_res_texture_desc badt = td;
    badt.flags = NVMTL_NATIVE_BO_TILED;
    tex = 0ull;
    CHECK(nullarc_native_res_texture_import_iosurface(f.mgr, &badt, 78u, 0u, &tex) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "tiled IOSurface texture rejected");
    badt.flags = NVMTL_NATIVE_BO_CPU_MAPPED;
    CHECK(nullarc_native_res_texture_import_iosurface(f.mgr, &badt, 78u, 0u, &tex) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "CPU_MAPPED IOSurface texture rejected");
    CHECK(nullarc_native_res_texture_import_iosurface(f.mgr, &td, 0u, 0u, &tex) ==
              NULLARC_NATIVE_RES_ERR_INVALID, "zero surface id texture");
    CHECK(f.mock.live_bos == 0u, "no imported texture leaked");

    fixture_destroy(&f);

    /* Manager without surface ops refuses import cleanly. */
    fixture f2;
    CHECK(fixture_init_ex(&f2, 0u, 0u, 0u, 0u, 0), "fixture no surface ops");
    h = 0ull;
    CHECK(nullarc_native_res_buffer_import_iosurface(f2.mgr, &d, &h) ==
              NULLARC_NATIVE_RES_ERR_UNSUPPORTED, "import unsupported without surface ops");
    CHECK(f2.mock.total_imports == 0u && f2.mock.live_bos == 0u, "no BO on unsupported import");
    fixture_destroy(&f2);
}

/* ---- 7. Manager destroy reclaims everything deterministically --------------------------------------------------- */

static void test_manager_destroy(void)
{
    fixture f;
    CHECK(fixture_init(&f), "fixture init");
    nullarc_native_res_handle buf = make_buffer(&f, 4096u, 0u);
    nullarc_native_res_iosurface_desc id;
    memset(&id, 0, sizeof(id));
    id.surface_id = 55u; id.size = 1u << 20; id.plane = 0u;
    nullarc_native_res_handle imported = 0ull;
    CHECK(nullarc_native_res_buffer_import_iosurface(f.mgr, &id, &imported) == NULLARC_NATIVE_RES_OK,
          "destroy fixture import");
    nullarc_native_res_heap_desc hd;
    memset(&hd, 0, sizeof(hd));
    hd.size_bytes = 64ull * 1024ull;
    hd.alignment = 4096u;
    hd.owner_queue_id = 0x77u;
    hd.type = NVMTL_HEAP_TYPE_AUTOMATIC;
    nullarc_native_res_handle heap = 0ull;
    CHECK(nullarc_native_res_heap_create(f.mgr, &hd, &heap) == NULLARC_NATIVE_RES_OK, "destroy fixture heap");
    nullarc_native_res_buffer_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size = 4096u;
    nullarc_native_res_handle child = 0ull;
    CHECK(nullarc_native_res_heap_alloc_buffer(f.mgr, heap, &bd, NVMTL_HEAP_HAZARD_TRACKED, &child) ==
              NULLARC_NATIVE_RES_OK, "destroy fixture child");
    nullarc_native_res_lease lease = 0ull;
    CHECK(nullarc_native_res_lease_acquire(f.mgr, child, &lease) == NULLARC_NATIVE_RES_OK,
          "destroy fixture lease");
    nullarc_native_res_binding bind = {child, 0u, 0u};
    CHECK(nullarc_native_res_submission_acquire(f.mgr, 0x77u, 1u, &bind, 1u) == NULLARC_NATIVE_RES_OK,
          "destroy fixture pin");
    CHECK(f.mock.live_bos == 3u && device_pin_count(&f) == 1u, "destroy fixture state");

    int events_before = f.event_count;
    nullarc_native_res_manager_destroy(f.mgr);
    f.mgr = NULL;
    CHECK(f.mock.live_bos == 0u, "manager destroy releases every BO");
    CHECK(device_pin_count(&f) == 0u, "manager destroy releases every pin");
    CHECK(f.surface_release_calls == 1, "manager destroy releases imported surface exactly once");
    CHECK(f.event_count >= events_before + 4, "manager destroy emits reclaim events");
    int destroy_events = 0;
    int n = f.event_count - events_before;
    if (n > 128) n = 128;
    for (int i = 0; i < n; i++) {
        int idx = events_before + i;
        if (idx >= 128) idx = 127;
        if (f.events[idx].reclaim_kind == NULLARC_NATIVE_RES_RECLAIM_DESTROY) destroy_events++;
    }
    CHECK(destroy_events >= 4, "destroy reclaim events tagged DESTROY");
    (void)buf; (void)imported; (void)heap; (void)child; (void)lease;
    fixture_destroy(&f);
    /* NULL destroy is safe. */
    nullarc_native_res_manager_destroy(NULL);
}

int main(void)
{
    test_handle_lifecycle();
    test_buffer_bounds_and_errors();
    test_texture_layout_and_bounds();
    test_heap_and_aliasing();
    test_submissions_and_leases();
    test_iosurface_import();
    test_manager_destroy();
    printf("Item332 native resources (real modules + device mock transport): %d checks, %d failures\n",
           g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
