/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Offline integration test for the Wave 7C / P10-2 production ObjC unified-bus
 * bridge. Exercises the exact production lifecycle:
 *   nvmtl_native_bus_objc_device_init_with_phx() -> PhxBringup borrowed transport
 *   -> nvmtl_native_bus_objc_configure_transport_raw() -> encode -> teardown.
 *
 * The PhxBringup user client is simulated by a compact injectable fake iokit
 * vtable. ZERO IOServiceOpen / IOConnectCallMethod / IOConnectMapMemory64
 * calls are issued and the real hardware is never touched.
 */
#include "nvmtl_native_metal_bus_objc.h"
#include "nvmtl_native_metal_bus.h"
#include "nvmtl_native_phx_transport.h"
#include "nvmtl_native_device.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ---- Compact fake PhxBringup ('N48N') user client ---------------------------------------------- */

#define FAKE_MAX_BO 64u

typedef struct {
    int open;
    uint64_t conn;
    uint32_t next_handle;
    uint32_t live_bos;
    uint8_t bo_live[FAKE_MAX_BO];
    uint64_t bo_size[FAKE_MAX_BO];
    void *bo_map[FAKE_MAX_BO];

    uint64_t open_calls, close_calls;
    uint64_t hello_calls, info_calls, ctx_calls, ctx_alloc_calls, ctx_free_calls;
    uint64_t bo_create_calls, bo_free_calls, gemva_calls;
    uint64_t gemva_min_va, gemva_max_va;
    uint64_t map_calls, unmap_calls, submit_calls;
    uint64_t emitted, retired, now_ns;
    int live_ctxs;
    int fail_open;
    int fail_hello;
    int fail_submit;
} fake_kext;

static int fake_open_service(void *ctx, uint32_t uc_type, uint64_t *out_conn)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k || !out_conn) return NVMTL_PHX_IO_BAD_ARGUMENT;
    k->open_calls++;
    if (k->fail_open) return NVMTL_PHX_IO_NO_DEVICE;
    if (uc_type != PHXN_UC_TYPE) return NVMTL_PHX_IO_UNSUPPORTED;
    k->open = 1;
    k->conn = 0x4E34384Eull;
    *out_conn = k->conn;
    return 0;
}

static void fake_close_service(void *ctx, uint64_t conn)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k) return;
    k->close_calls++;
    if (conn == k->conn) { k->open = 0; k->conn = 0ull; }
}

static int fake_call_method(void *ctx, uint64_t conn, uint32_t selector, nvmtl_phx_call *c)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k || !c) return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (!k->open || conn != k->conn) return NVMTL_PHX_IO_NOT_OPEN;

    switch (selector) {
    case PHXN_SEL_HELLO: {
        k->hello_calls++;
        if (k->fail_hello) return NVMTL_PHX_IO_ERROR;
        if (c->scalar_in_count != 2u || c->scalar_out_capacity != 4u) return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (c->scalar_in[0] != PHXN_ABI_VERSION) return NVMTL_PHX_IO_UNSUPPORTED;
        const uint64_t caps = c->scalar_in[1] &
            (uint64_t)(PHXN_HELLO_F_MINOR | PHXN_HELLO_F_SURFSHARE | PHXN_HELLO_F_LIVEDIAG);
        c->scalar_out[0] = (uint64_t)PHXN_ABI_VERSION |
                           ((caps & PHXN_HELLO_F_MINOR) ? ((uint64_t)PHXN_ABI_MINOR << 16) : 0ull) |
                           (caps & (uint64_t)PHXN_HELLO_F_SURFSHARE);
        c->scalar_out[1] = (uint64_t)NVMTL_PHXN_KEXT_BUILD;
        c->scalar_out[2] = (uint64_t)PHXN_MAX_IBS;
        c->scalar_out[3] = (uint64_t)PHXN_VMID;
        if (c->scalar_out_count) *c->scalar_out_count = 4u;
        return 0;
    }
    case PHXN_SEL_QUERYINFO: {
        k->info_calls++;
        if (c->struct_out_capacity != sizeof(struct phxn_info)) return NVMTL_PHX_IO_BAD_ARGUMENT;
        struct phxn_info info;
        memset(&info, 0, sizeof(info));
        info.abi_version = PHXN_ABI_VERSION;
        info.kext_build = NVMTL_PHXN_KEXT_BUILD;
        info.flags = PHXN_INFO_S1B_POSITIVE | PHXN_INFO_NATIVE_BOOT | PHXN_INFO_SURFSHARE;
        info.vmid = PHXN_VMID;
        info.gb_addr_config = 0x242u;
        info.gc_version = (11u << 16) | 1u;
        info.ring_size_dw = 4096u;
        info.max_ibs = PHXN_MAX_IBS;
        info.vram_vis_total = 0x40000000ull;
        info.vram_vis_free = 0x40000000ull;
        info.gtt_cap = 0x40000000ull;
        info.gtt_max_bo = 0x40000000ull;
        info.va_low_first = 0x0000000100000000ull;
        info.va_low_last = 0x00007FFFFFFFFFFFull;
        info.va_high_first = 0xFFFF800000000000ull;
        info.va_high_last = 0xFFFFFFFFFFFFFFFFull;
        info.max_bos = NVMTL_PHXN_MAX_BOS;
        info.fence_slots = NVMTL_PHXN_FENCE_SLOTS;
        info.reserved[2] = PHXN_ABI_MINOR;
        info.reserved[3] = 1u;
        memcpy(c->struct_out, &info, sizeof(info));
        if (c->struct_out_size) *c->struct_out_size = sizeof(info);
        return 0;
    }
    case PHXN_SEL_CTX: {
        k->ctx_calls++;
        if (c->struct_in_size != sizeof(struct phxn_ctx) ||
            c->struct_out_capacity != sizeof(struct phxn_ctx)) return NVMTL_PHX_IO_BAD_ARGUMENT;
        const struct phxn_ctx *in = (const struct phxn_ctx *)c->struct_in;
        struct phxn_ctx out;
        memset(&out, 0, sizeof out);
        if (in->op == PHX_AMDGPU_CTX_OP_ALLOC_CTX) {
            k->ctx_alloc_calls++;
            if ((uint32_t)k->live_ctxs >= (uint32_t)PHXN_MAX_CTX) return NVMTL_PHX_IO_NO_RESOURCES;
            k->live_ctxs++;
            out.op = (uint32_t)k->live_ctxs;
        } else if (in->op == PHX_AMDGPU_CTX_OP_FREE_CTX) {
            k->ctx_free_calls++;
            if (in->ctx_id == 0u || k->live_ctxs <= 0) return NVMTL_PHX_IO_NOT_FOUND;
            k->live_ctxs--;
        } else {
            return NVMTL_PHX_IO_BAD_ARGUMENT;
        }
        memcpy(c->struct_out, &out, sizeof out);
        if (c->struct_out_size) *c->struct_out_size = sizeof out;
        return 0;
    }
    case PHXN_SEL_BOCREATE: {
        k->bo_create_calls++;
        if (c->struct_in_size != sizeof(struct phxn_gem_create_in) ||
            c->scalar_out_capacity != 4u) return NVMTL_PHX_IO_BAD_ARGUMENT;
        const struct phxn_gem_create_in *in = (const struct phxn_gem_create_in *)c->struct_in;
        if (in->bo_size == 0ull || in->bo_size > (64ull << 30)) return NVMTL_PHX_IO_BAD_ARGUMENT;
        uint32_t h = 0u;
        for (uint32_t i = 1u; i < FAKE_MAX_BO; i++) {
            if (!k->bo_live[i]) { h = i; break; }
        }
        if (h == 0u) return NVMTL_PHX_IO_NO_RESOURCES;
        const uint64_t sz = (in->bo_size + 4095ull) & ~4095ull;
        k->bo_live[h] = 1u;
        k->bo_size[h] = sz;
        k->live_bos++;
        c->scalar_out[0] = (uint64_t)h;
        c->scalar_out[1] = sz;
        c->scalar_out[2] = 2ull;
        c->scalar_out[3] = 0ull;
        if (c->scalar_out_count) *c->scalar_out_count = 4u;
        return 0;
    }
    case PHXN_SEL_BOFREE: {
        k->bo_free_calls++;
        if (c->scalar_in_count != 1u) return NVMTL_PHX_IO_BAD_ARGUMENT;
        const uint32_t h = (uint32_t)c->scalar_in[0];
        if (h == 0u || h >= FAKE_MAX_BO || !k->bo_live[h]) return NVMTL_PHX_IO_NOT_FOUND;
        if (k->bo_map[h]) { free(k->bo_map[h]); k->bo_map[h] = NULL; }
        k->bo_live[h] = 0u;
        k->bo_size[h] = 0ull;
        if (k->live_bos > 0u) k->live_bos--;
        return 0;
    }
    case PHXN_SEL_GEMVA: {
        k->gemva_calls++;
        if (c->struct_in_size != sizeof(struct phxn_gem_va)) return NVMTL_PHX_IO_BAD_ARGUMENT;
        const struct phxn_gem_va *v = (const struct phxn_gem_va *)c->struct_in;
        if (v->handle == 0u || v->handle >= FAKE_MAX_BO || !k->bo_live[v->handle])
            return NVMTL_PHX_IO_NOT_FOUND;
        if (v->operation != PHX_AMDGPU_VA_OP_MAP && v->operation != PHX_AMDGPU_VA_OP_UNMAP)
            return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (v->operation == PHX_AMDGPU_VA_OP_MAP) {
            if (k->gemva_min_va == 0ull || v->va_address < k->gemva_min_va) k->gemva_min_va = v->va_address;
            if (v->va_address > k->gemva_max_va) k->gemva_max_va = v->va_address;
        }
        return 0;
    }
    case PHXN_SEL_SUBMIT: {
        k->submit_calls++;
        if (k->fail_submit) return NVMTL_PHX_IO_ERROR;
        k->emitted++;
        if (c->scalar_out && c->scalar_out_capacity >= 1u) {
            c->scalar_out[0] = k->emitted;
            if (c->scalar_out_count) *c->scalar_out_count = 1u;
        }
        return 0;
    }
    case PHXN_SEL_WAITSEQ: {
        if (c->scalar_in_count != 3u || c->scalar_out_capacity != 3u) return NVMTL_PHX_IO_BAD_ARGUMENT;
        const uint64_t target = c->scalar_in[0] == PHXN_SEQ_LAST ? k->emitted : c->scalar_in[0];
        k->retired = k->emitted;
        c->scalar_out[0] = (k->retired < target) ? 1ull : 0ull;
        c->scalar_out[1] = k->retired;
        c->scalar_out[2] = k->emitted;
        if (c->scalar_out_count) *c->scalar_out_count = 3u;
        return 0;
    }
    default:
        return NVMTL_PHX_IO_UNSUPPORTED;
    }
}

static int fake_map_memory(void *ctx, uint64_t conn, uint32_t memory_type, void **out_ptr, uint64_t *out_size)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k || !out_ptr || !out_size) return NVMTL_PHX_IO_BAD_ARGUMENT;
    *out_ptr = NULL;
    *out_size = 0ull;
    if (!k->open || conn != k->conn) return NVMTL_PHX_IO_NOT_OPEN;
    const uint32_t h = memory_type;
    if (h == 0u || h >= FAKE_MAX_BO || !k->bo_live[h]) return NVMTL_PHX_IO_NOT_FOUND;
    k->map_calls++;
    const uint64_t sz = k->bo_size[h] ? k->bo_size[h] : 4096ull;
    void *p = calloc(1u, (size_t)sz);
    if (!p) return NVMTL_PHX_IO_NO_MEMORY;
    k->bo_map[h] = p;
    *out_ptr = p;
    *out_size = sz;
    return 0;
}

static void fake_unmap_memory(void *ctx, uint64_t conn, uint32_t memory_type, void *ptr)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k) return;
    (void)conn;
    const uint32_t h = memory_type;
    if (h == 0u || h >= FAKE_MAX_BO) return;
    if (k->bo_map[h] == ptr) k->bo_map[h] = NULL;
    k->unmap_calls++;
    free(ptr);
}

static uint64_t fake_monotonic_time_ns(void *ctx)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k) return 0ull;
    k->now_ns += 1000ull;
    return k->now_ns;
}

static void fake_sleep_ns(void *ctx, uint64_t ns)
{
    fake_kext *k = (fake_kext *)ctx;
    if (k) k->now_ns += ns;
}

static void fake_init(fake_kext *k, nvmtl_phx_iokit_ops *out_ops)
{
    memset(k, 0, sizeof(*k));
    k->next_handle = 1u;
    memset(out_ops, 0, sizeof(*out_ops));
    out_ops->open_service = fake_open_service;
    out_ops->close_service = fake_close_service;
    out_ops->call_method = fake_call_method;
    out_ops->map_memory = fake_map_memory;
    out_ops->unmap_memory = fake_unmap_memory;
    out_ops->monotonic_time_ns = fake_monotonic_time_ns;
    out_ops->sleep_ns = fake_sleep_ns;
    out_ops->ctx = k;
}

/* ---- Test cases ------------------------------------------------------------------------------- */

static void restore_env(void)
{
    unsetenv("NVMTL_BACKEND");
    unsetenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    unsetenv("NVMTL_NATIVE_BUS_SHADOW_DIFF");
    unsetenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");
    unsetenv("NVMTL_NATIVE_BUS_TAKEOVER");
    unsetenv("NVMTL_NATIVE_BUS_LOG");
    unsetenv("NVMTL_NATIVE_BUS_PRESENT");
    unsetenv("NVMTL_PHX_SURFSHARE");
}

static void test_default_off_never_touches_iokit(void)
{
    restore_env();
    fake_kext fk;
    nvmtl_phx_iokit_ops ops;
    fake_init(&fk, &ops);
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    CHECK(nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_MOCK_IOKIT, 0, 0, 0,
                                                    &ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED);
    CHECK(nvmtl_native_bus_objc_is_enabled() == 0);
    CHECK(nvmtl_native_bus_objc_bus_is_active() == 0);
    CHECK(fk.open_calls == 0u && fk.hello_calls == 0u && fk.bo_create_calls == 0u);
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(fk.live_bos == 0u);
}

static void test_mock_iokit_production_lifecycle(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "native", 1);
    fake_kext fk;
    nvmtl_phx_iokit_ops ops;
    fake_init(&fk, &ops);
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    CHECK(nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_MOCK_IOKIT, 0, 0, 0,
                                                    &ops, sizeof(ops)) == NVMTL_NATIVE_BUS_OBJC_STATUS_OK);
    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(nvmtl_native_bus_objc_is_enabled() == 1 && d.bus_created == 1);
    CHECK(d.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_MOCK_IOKIT);
    CHECK(d.transport_configured == 1 && d.transport_failures == 0u);
    CHECK(fk.open_calls == 1u && fk.hello_calls == 1u && fk.info_calls == 1u);
    CHECK(fk.ctx_alloc_calls == 0u && fk.live_ctxs == 0);
    CHECK(fk.bo_create_calls > 0u && fk.live_bos > 0u);

    nvmtl_native_bus_objc_decision dec;
    void *tok = (void *)(uintptr_t)0x101;
    void *tok_fence = (void *)(uintptr_t)0x102;
    void *tok_event = (void *)(uintptr_t)0x103;
    const uint64_t src_va = 0x0000000200000000ull, dst_va = 0x0000000200010000ull;
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok, dst_va, 4096u, 0u, 64u, 0x22u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_blit_copy(tok, src_va, 4096u, 0u, dst_va, 4096u, 0u, 128u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_fence_update(tok, tok_fence, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_event_signal(tok, tok_event, 3ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_event_wait(tok, tok_event, 3ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);

    /* The borrowed transport deliberately rejects SUBMIT (it owns no contexts): the takeover commit
     * must fail closed, discard the session, and never issue a kernel submit. */
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    setenv("NVMTL_NATIVE_BUS_LOG", "0", 1);
    nvmtl_native_bus_objc_session_finish(tok, 1);
    unsetenv("NVMTL_NATIVE_BUS_TAKEOVER");
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.sessions_committed == 0u && d.sessions_discarded >= 1u);
    CHECK(d.submits_fail_transport >= 1u);
    nvmtl_native_bus_objc_telemetry tel;
    memset(&tel, 0, sizeof(tel));
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_MOCK_IOKIT);
    CHECK(tel.submits_fail_transport >= 1u);
    CHECK(fk.submit_calls == 0u);

    /* Teardown releases every borrowed BO and never closes RADV's borrowed connection. */
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(fk.live_bos == 0u);
    CHECK(fk.bo_free_calls == fk.bo_create_calls);
    CHECK(fk.unmap_calls == fk.map_calls);
    CHECK(fk.close_calls == 0u);
    CHECK(nvmtl_native_bus_objc_bus_is_active() == 0);
    restore_env();
}

static void test_mock_iokit_init_failure_fail_closed(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "native", 1);
    fake_kext fk;
    nvmtl_phx_iokit_ops ops;
    fake_init(&fk, &ops);
    fk.fail_hello = 1;
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    CHECK(nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_MOCK_IOKIT, 0, 0, 0,
                                                    &ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID);
    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.bus_created == 0 && d.transport_configured == 0);
    CHECK(d.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE);
    CHECK(d.transport_failures >= 1u);
    CHECK(fk.live_bos == 0u && fk.close_calls == 0u);
    nvmtl_native_bus_objc_device_dealloc();
    restore_env();
}

static void test_radv_borrowed_requires_adopted_connection(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "native", 1);
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    nvmtl_native_bus_objc_device_init();
    /* No RADV adopted connection in this offline link (weak nvmtl_ss_connection() == 0), and
     * system IOKit is not permitted: fail closed without attempting any transport open. */
    CHECK(nvmtl_native_bus_objc_production_wire(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_RADV_BORROWED, 0, 0, 0,
                                                NULL, 0) == NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_UNSUPPORTED);
    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.bus_created == 0 && d.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE);
    nvmtl_native_bus_objc_device_dealloc();
    restore_env();
}

/* (a) NVMTL_BACKEND unset/radv: bridge disabled, zero transport/open/bus work and zero IOKit calls. */
static void test_default_radv_env_untouched(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "radv", 1);
    fake_kext fk;
    nvmtl_phx_iokit_ops ops;
    fake_init(&fk, &ops);
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    nvmtl_native_bus_objc_decision dec;
    memset(&dec, 0, sizeof dec);
    CHECK(nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT, 0, 0, 0,
                                                    &ops, sizeof(ops)) == NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED);
    CHECK(nvmtl_native_bus_objc_is_enabled() == 0 && nvmtl_native_bus_objc_bus_is_active() == 0);
    CHECK(fk.open_calls == 0u && fk.hello_calls == 0u && fk.ctx_calls == 0u && fk.bo_create_calls == 0u);
    CHECK(nvmtl_native_bus_objc_encode_blit_fill((void *)(uintptr_t)0x301, 0x0000000200000000ull, 4096u,
                                                 0u, 64u, 0x44u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH);
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(fk.live_bos == 0u && fk.live_ctxs == 0 && fk.close_calls == 0u);
    restore_env();
}

/* (c) NVMTL_BACKEND=native with no borrowed transport: owned transport open + contexts + clean teardown. */
static void test_owned_transport_lifecycle(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "native", 1);
    fake_kext fk;
    nvmtl_phx_iokit_ops ops;
    fake_init(&fk, &ops);
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    CHECK(nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT, 0, 0, 0,
                                                    &ops, sizeof(ops)) == NVMTL_NATIVE_BUS_OBJC_STATUS_OK);
    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof d);
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(nvmtl_native_bus_objc_is_enabled() == 1 && d.bus_created == 1 && d.transport_configured == 1);
    CHECK(d.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT);
    CHECK(d.transport_failures == 0u);
    CHECK(fk.open_calls == 1u && fk.hello_calls == 1u && fk.info_calls == 1u);
    CHECK(fk.ctx_alloc_calls == 2u && fk.live_ctxs == 2 && fk.bo_create_calls > 0u);

    /* Unified-bus encode path is active (compute blit fill routed through the bus session). */
    nvmtl_native_bus_objc_decision dec;
    void *tok = (void *)(uintptr_t)0x401;
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok, 0x0000000200000000ull, 4096u, 0u, 64u, 0x55u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    nvmtl_native_bus_objc_session_finish(tok, 1);
    unsetenv("NVMTL_NATIVE_BUS_TAKEOVER");
    memset(&d, 0, sizeof d);
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.sessions_committed >= 1u && d.sessions_discarded == 0u);
    CHECK(fk.submit_calls >= 1u);

    /* Clean teardown: bus BOs freed, both contexts freed, owned connection closed exactly once. */
    const uint64_t bo_creates = fk.bo_create_calls;
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(fk.live_bos == 0u && fk.bo_free_calls == bo_creates);
    CHECK(fk.ctx_free_calls == 2u && fk.live_ctxs == 0);
    CHECK(fk.close_calls == 1u && fk.open == 0);
    CHECK(nvmtl_native_bus_objc_is_enabled() == 0 && nvmtl_native_bus_objc_bus_is_active() == 0);
    restore_env();
}

/* (d) Genuine open failure fails closed to RADV, increments failures and leaks nothing. */
static void test_owned_transport_open_failure_fail_closed(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "native", 1);
    fake_kext fk;
    nvmtl_phx_iokit_ops ops;
    fake_init(&fk, &ops);
    fk.fail_open = 1;
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    CHECK(nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT, 0, 0, 0,
                                                    &ops, sizeof(ops)) == NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID);
    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof d);
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.bus_created == 0 && d.transport_configured == 0);
    CHECK(d.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE);
    CHECK(d.transport_failures == 1u);
    CHECK(fk.open_calls == 1u && fk.ctx_calls == 0u && fk.bo_create_calls == 0u);
    CHECK(fk.open == 0 && fk.live_bos == 0u && fk.live_ctxs == 0 && fk.close_calls == 0u);

    nvmtl_native_bus_objc_decision dec;
    memset(&dec, 0, sizeof dec);
    CHECK(nvmtl_native_bus_objc_encode_blit_fill((void *)(uintptr_t)0x402, 0x0000000200000000ull, 4096u,
                                                 0u, 64u, 0x66u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH);
    memset(&d, 0, sizeof d);
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.routing_fallbacks >= 1u && d.routing_rejects == 0u);

    /* Repeated init after failure still fails closed without accumulating state. */
    CHECK(nvmtl_native_bus_objc_device_init_with_phx(NVMTL_NATIVE_BUS_OBJC_TRANSPORT_OWNED_MOCK_IOKIT, 0, 0, 0,
                                                    &ops, sizeof(ops)) == NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID);
    memset(&d, 0, sizeof d);
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.bus_created == 0 && d.transport_failures == 2u && fk.live_bos == 0u && fk.live_ctxs == 0);
    nvmtl_native_bus_objc_device_dealloc();
    nvmtl_native_bus_objc_device_dealloc();
    restore_env();
}

static void test_injected_mock_transport_dispatch(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "native", 1);
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&mock);
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) == NVMTL_NATIVE_BUS_OBJC_STATUS_OK);
    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.bus_created == 1 && d.transport_configured == 1);

    void *tok = (void *)(uintptr_t)0x201;
    nvmtl_native_bus_objc_decision dec;
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok, 0x0000000200000000ull, 4096u, 0u, 64u, 0x33u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    nvmtl_native_bus_objc_session_finish(tok, 1);
    unsetenv("NVMTL_NATIVE_BUS_TAKEOVER");
    CHECK(mock.total_submits >= 1u);
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.sessions_committed >= 1u);

    nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_COMPUTE,
                                     mock.current_fence_seq[NVMTL_NATIVE_QUEUE_COMPUTE]);
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(mock.live_bos == 0u);
    nvmtl_native_mock_cleanup(&mock);
    restore_env();
}

typedef struct {
    int done;
    int status;
    uint64_t seq;
} phx_bridge_takeover_ctx;

static void phx_bridge_takeover_done(void *user, int queue_kind, uint64_t seq, int status)
{
    (void)queue_kind;
    phx_bridge_takeover_ctx *c = (phx_bridge_takeover_ctx *)user;
    if (!c) return;
    c->status = status;
    c->seq = seq;
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
}

/* Wave 11 W11-NM2: submit-capable shared VMID-B transport on an existing N48N connection.
 * Allocates 2 dedicated contexts (GFX + COMPUTE), places bus BOs in the top quarter of the low VA
 * window (disjoint from both g_native_phxn base VAs and borrowed IOSurface mid-window VAs), executes
 * TAKEOVER commits with 0 transport failures, and teardown frees BOs + bus contexts WITHOUT closing
 * the shared connection or touching pre-existing contexts. */
static void test_vmidb_shared_transport_lifecycle(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "native", 1);
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    setenv("NVMTL_NATIVE_BUS_LOG", "0", 1);

    fake_kext fk;
    nvmtl_phx_iokit_ops ops;
    fake_init(&fk, &ops);
    /* Simulate g_native_phxn already open with ctx_[1] allocated. */
    fk.open = 1;
    fk.conn = 0x564D4944ull;
    fk.live_ctxs = 1;

    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    CHECK(nvmtl_native_bus_objc_device_init_with_phx(
              NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED_MOCK_IOKIT, fk.conn, 0, 0ull,
              &ops, sizeof(ops)) == NVMTL_NATIVE_BUS_OBJC_STATUS_OK);

    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(nvmtl_native_bus_objc_is_enabled() == 1 && d.bus_created == 1 && d.transport_configured == 1);
    CHECK(d.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED_MOCK_IOKIT);
    CHECK(d.takeover_enabled == 1 && d.transport_failures == 0u && d.submits_fail_transport == 0u);
    CHECK(fk.open_calls == 1u && fk.hello_calls == 1u && fk.info_calls == 1u);
    CHECK(fk.ctx_alloc_calls == 2u && fk.live_ctxs == 3);
    CHECK(fk.bo_create_calls > 0u && fk.live_bos > 0u);

    /* Bus BOs must live strictly in the top quarter of [va_low_first, va_low_last]. */
    const uint64_t va_first = 0x0000000100000000ull;
    const uint64_t va_last  = 0x00007FFFFFFFFFFFull;
    const uint64_t q3_floor = va_first + ((va_last - va_first) / 4ull) * 3ull;
    CHECK(fk.gemva_min_va >= q3_floor && fk.gemva_max_va < va_last);

    /* cb1: blit + fence + event signal -> TAKEOVER commit succeeds on VMIDB_SHARED. */
    nvmtl_native_bus_objc_decision dec;
    void *tok1 = (void *)(uintptr_t)0x6101;
    void *tok_fence = (void *)(uintptr_t)0x6102;
    void *tok_event = (void *)(uintptr_t)0x6103;
    const uint64_t src_va = 0x0000000100010000ull; /* simulates g_native_phxn _nativeBuf VA */
    const uint64_t dst_va = 0x0000000100020000ull;
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok1, dst_va, 4096u, 0u, 256u, 0xA5u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_blit_copy(tok1, src_va, 4096u, 0u, dst_va, 4096u, 0u, 256u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_fence_update(tok1, tok_fence, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_fence_wait(tok1, tok_fence, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_event_signal(tok1, tok_event, 1ull, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);

    phx_bridge_takeover_ctx ctx1;
    memset(&ctx1, 0, sizeof(ctx1));
    CHECK(nvmtl_native_bus_objc_session_takeover(tok1, phx_bridge_takeover_done, &ctx1) == 1);
    for (int i = 0; i < 500 && !__atomic_load_n(&ctx1.done, __ATOMIC_ACQUIRE); i++) {
        struct timespec ts = { 0, 2000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(__atomic_load_n(&ctx1.done, __ATOMIC_ACQUIRE) == 1 && ctx1.status == 0 && ctx1.seq != 0ull);
    /* Host-side completion replay of the encoded event must succeed cleanly (0 rejects). */
    CHECK(nvmtl_native_bus_objc_encode_event_host_signal(tok_event, 1ull, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);

    /* cb2: wait on event + syncResource -> second TAKEOVER commit also succeeds. */
    void *tok2 = (void *)(uintptr_t)0x6201;
    CHECK(nvmtl_native_bus_objc_encode_event_wait(tok2, tok_event, 1ull, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    CHECK(nvmtl_native_bus_objc_encode_blit_sync_resource(tok2, dst_va, 4096u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK);
    phx_bridge_takeover_ctx ctx2;
    memset(&ctx2, 0, sizeof(ctx2));
    CHECK(nvmtl_native_bus_objc_session_takeover(tok2, phx_bridge_takeover_done, &ctx2) == 1);
    for (int i = 0; i < 500 && !__atomic_load_n(&ctx2.done, __ATOMIC_ACQUIRE); i++) {
        struct timespec ts = { 0, 2000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(__atomic_load_n(&ctx2.done, __ATOMIC_ACQUIRE) == 1 && ctx2.status == 0 && ctx2.seq != 0ull);

    nvmtl_native_bus_objc_telemetry tel;
    memset(&tel, 0, sizeof(tel));
    nvmtl_native_bus_objc_get_telemetry(&tel);
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(fk.submit_calls == 2u);
    CHECK(tel.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED_MOCK_IOKIT);
    CHECK(tel.bus_takeover_commits == 2u && tel.bus_takeover_fallbacks == 0u);
    CHECK(tel.submits_fail_transport == 0u && d.submits_fail_transport == 0u);
    CHECK(d.routing_rejects == 0u);

    /* Teardown frees bus BOs and bus contexts, but NEVER closes the shared connection or frees ctx_[1]. */
    const uint64_t bo_creates = fk.bo_create_calls;
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(fk.live_bos == 0u && fk.bo_free_calls == bo_creates);
    CHECK(fk.ctx_free_calls == 2u && fk.live_ctxs == 1);
    CHECK(fk.close_calls == 0u && fk.open == 1);
    CHECK(nvmtl_native_bus_objc_bus_is_active() == 0);
    restore_env();
}

static void test_vmidb_shared_requires_connection(void)
{
    restore_env();
    setenv("NVMTL_BACKEND", "native", 1);
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    setenv("NVMTL_NATIVE_BUS_LOG", "0", 1);

    /* Direct API rejects zero shared connection handle fail-closed. */
    nvmtl_phx_transport *tr = NULL;
    CHECK(nvmtl_phx_transport_create_shared_submit(0ull, 0ull, 1, &tr) == NVMTL_NATIVE_ERR_INVALID && tr == NULL);

    /* Production wire with weak nvmtl_vk_native_phxn_connection() == 0 fails closed with ERR_UNSUPPORTED. */
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(nvmtl_native_bus_objc_device_init_with_phx(
              NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED, 0ull, 1, 0ull,
              NULL, 0) == NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_UNSUPPORTED);
    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.bus_created == 0 && d.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE);
    nvmtl_native_bus_objc_device_dealloc();

    /* Mock shared transport hello failure leaves zero leaked BOs/contexts and never closes shared conn. */
    fake_kext fk;
    nvmtl_phx_iokit_ops ops;
    fake_init(&fk, &ops);
    fk.fail_hello = 1;
    CHECK(nvmtl_native_bus_objc_device_init_with_phx(
              NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED_MOCK_IOKIT, 0ull, 0, 0ull,
              &ops, sizeof(ops)) == NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID);
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.bus_created == 0 && d.transport_source == NVMTL_NATIVE_BUS_OBJC_TRANSPORT_NONE);
    CHECK(fk.ctx_alloc_calls == 0u && fk.live_bos == 0u && fk.close_calls == 0u);
    nvmtl_native_bus_objc_device_dealloc();
    restore_env();
}

int main(void)
{
    test_default_off_never_touches_iokit();
    test_mock_iokit_production_lifecycle();
    test_mock_iokit_init_failure_fail_closed();
    test_radv_borrowed_requires_adopted_connection();
    test_default_radv_env_untouched();
    test_owned_transport_lifecycle();
    test_owned_transport_open_failure_fail_closed();
    test_injected_mock_transport_dispatch();
    test_vmidb_shared_transport_lifecycle();
    test_vmidb_shared_requires_connection();
    fprintf(stderr, "test_native_bus_phx_bridge: %d passed, %d failed\n",
            g_checks - g_failures, g_failures);
    return g_failures ? 1 : 0;
}
