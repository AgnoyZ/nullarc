/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_native_phx_transport.c - Offline synthetic ASan + UBSan test suite for
 * Item 194 (P9-4): direct PhxBringup ('N48N') kernel transport adapter,
 * golden IOKit ABI validator, and end-to-end integration with the standalone
 * native Metal device/scheduler/core-runtime layer.
 *
 * Strictly offline: every test injects a stateful fake-kernel simulator
 * (`fake_kext`) through the injectable `nvmtl_phx_iokit_ops` vtable. ZERO
 * real IOServiceOpen / IOConnectCallMethod / IOConnectMapMemory64 calls are
 * issued and the real PhxBringup service is never opened. Fixtures are purely
 * synthetic MIT-style data (freshly authored PM4 NOPs, fake surface IDs and
 * in-memory BO backing). No filesystem, network or live system access.
 */
#include "nvmtl_native_phx_transport.h"

#include "nvmtl_native_cmdsched.h"
#include "nvmtl_native_core_runtime.h"
#include "nvmtl_native_device.h"

#include <limits.h>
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

#define PM4_TYPE3_HDR(op, payload_dwords) \
    ((3u << 30) | (((uint32_t)(op) & 0xFFu) << 8) | ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16))

static uint32_t fill_nop_ib(uint32_t *out, uint32_t payload_dwords, uint32_t seed)
{
    out[0] = PM4_TYPE3_HDR(0x10u, payload_dwords);
    for (uint32_t i = 0u; i < payload_dwords; i++) out[1u + i] = seed + i;
    return 1u + payload_dwords;
}

/* =================================================================================================================
 * Stateful offline fake PhxBringup ('N48N') kernel simulator
 * ================================================================================================================= */

#define FAKE_MAX_BOS      4096u
#define FAKE_MAX_CTX      64u
#define FAKE_MAX_MAPS     1024u
#define FAKE_MAX_SUBMITS  512u
#define FAKE_MAX_SURFS    32u
#define FAKE_SELECTOR_CAP 32u /* selectors 0..8 and 23 all fit below 32 */

typedef struct {
    int      used;
    uint32_t handle;
    uint64_t va;      /* masked 48-bit VA used for overlap / ibCovered checks */
    uint64_t size;
    uint32_t flags;
} fake_map;

typedef struct {
    int      live;
    int      shared;
    uint32_t gen;
    uint64_t size;
    uint64_t domains;
    uint64_t domain_flags;
    uint32_t surface_id;
    uint32_t plane;
    uint32_t share_flags;
    uint64_t cookie;
    void    *host_mem;
    uint64_t host_bytes;
} fake_bo;

typedef struct {
    uint64_t ticket;
    uint32_t ip_type;
    uint32_t ctx_id;
    uint64_t ib_va;
    uint32_t ib_bytes;
    uint32_t num_ibs;
} fake_submit;

typedef struct {
    int      used;
    uint32_t surface_id;
    uint64_t cookie;
    uint64_t length;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t plane;
} fake_surf_entry;

typedef struct {
    /* ---- Behavior / fault-injection knobs ---- */
    uint32_t kext_build;
    uint32_t abi_minor;
    uint64_t hello_caps;             /* capability bits the kernel is willing to grant */
    uint64_t hello_force_caps;       /* OR'd into reply[0] regardless of request (ABI drift test) */
    uint32_t hello_max_ibs;
    uint32_t hello_vmid;

    int      queryinfo_short;        /* return 191 instead of 192 bytes */
    uint32_t queryinfo_build;
    uint32_t queryinfo_minor;
    uint32_t queryinfo_vmid;
    uint32_t queryinfo_max_ibs;
    uint32_t queryinfo_force_flags;  /* OR'd into info.flags (unknown bit drift test) */

    uint64_t ring_size_dw;
    uint64_t vram_vis_total;
    uint64_t vram_hi_total;
    uint64_t gtt_cap;
    uint64_t va_low_first;
    uint64_t va_low_last;
    uint64_t va_high_first;
    uint64_t va_high_last;
    uint32_t max_bos_out;
    uint32_t fence_slots_out;

    int      fail_open_rc;
    int      fail_hello_rc;
    int      fail_queryinfo_rc;
    int      fail_bo_create_rc;
    int      fail_gemva_map_rc;
    int      fail_submit_rc;
    int      fail_wait_rc;
    int      fail_surf_rc;
    int      fail_map_rc;
    int      map_short;
    uint32_t fail_ctx_on_alloc;      /* 1-based ALLOC_CTX attempt number that fails */

    int      bo_create_bad_size;     /* 0 ok, 1 misaligned, 2 short, 3 zero */
    int      bo_create_zero_handle;
    uint32_t bo_create_force_handle; /* nonzero: return this handle (without allocating) */
    int      submit_zero_seq;

    int      surf_import_bad_length;   /* 0 ok, 1 misaligned, 2 short */
    int      surf_import_bad_offset;
    uint32_t surf_import_force_status; /* nonzero: in-band phx::Status override for IMPORT */

    /* ---- Observable kernel state ---- */
    int      open_attempts;
    int      open_count;
    int      close_count;
    int      close_errors;
    int      conn_open;
    uint32_t next_conn;
    uint64_t conn;
    uint32_t last_conn;
    int      hello_done;
    uint64_t last_hello_flags;

    uint32_t ctx_live[FAKE_MAX_CTX + 1u];
    uint32_t ctx_live_count;
    uint32_t ctx_alloc_calls;
    uint32_t ctx_free_calls;

    fake_bo  bos[FAKE_MAX_BOS];
    uint32_t live_bos;
    uint32_t shared_live;
    uint32_t gen_counter;

    fake_map maps[FAKE_MAX_MAPS];
    uint32_t live_maps;

    fake_submit submits[FAKE_MAX_SUBMITS];
    uint32_t    submit_count;
    uint64_t    emitted;
    uint64_t    retired;

    uint64_t waitseq_calls;
    uint64_t waitseq_nonzero_calls;
    uint64_t waitseq_max_timeout;
    uint64_t gemva_map_calls;
    uint64_t gemva_unmap_calls;
    uint64_t bo_create_calls;
    uint64_t bo_free_calls;
    uint64_t bo_free_on_shared_calls;
    uint64_t bo_free_missing_calls;
    uint64_t exec_on_shared_calls;
    uint64_t shape_errors;
    uint64_t bad_selector_calls;
    uint64_t total_calls;
    uint64_t calls_by_selector[FAKE_SELECTOR_CAP];

    uint32_t         surf_import_calls;
    uint32_t         surf_release_calls;
    fake_surf_entry  surfs[FAKE_MAX_SURFS];

    uint64_t map_memory_calls;
    uint64_t unmap_memory_calls;
    uint64_t map_memory_errors;

    uint64_t now_ns;
    uint64_t sleep_calls;
    uint64_t sleep_accum_ns;
    int      auto_retire;
    uint64_t auto_retire_at_ns;
    uint64_t *auto_fence_ptr;
    uint64_t  auto_fence_seq;

    /* Snapshot taken inside close_service() so leaks are observable even though the kernel tears down on close. */
    uint32_t live_bos_at_close;
    uint32_t live_maps_at_close;
    uint32_t ctx_at_close;
} fake_kext;

static void fake_init(fake_kext *k)
{
    memset(k, 0, sizeof(*k));
    k->kext_build = NVMTL_PHX_KEXT_BUILD;
    k->abi_minor = NVMTL_PHX_ABI_MINOR;
    k->hello_caps = PHXN_HELLO_F_SURFSHARE;
    k->hello_max_ibs = PHXN_MAX_IBS;
    k->hello_vmid = PHXN_VMID;

    k->queryinfo_build = NVMTL_PHX_KEXT_BUILD;
    k->queryinfo_minor = NVMTL_PHX_ABI_MINOR;
    k->queryinfo_vmid = PHXN_VMID;
    k->queryinfo_max_ibs = PHXN_MAX_IBS;

    k->ring_size_dw = 4096ull;
    k->vram_vis_total = 4032ull << 20;
    k->vram_hi_total = 4ull << 30;
    k->gtt_cap = 2ull << 30;
    k->va_low_first = 0x10000ull;
    k->va_low_last = NVMTL_NATIVE_VA_LOW_LIMIT - 1ull;
    k->va_high_first = NVMTL_NATIVE_VA_HIGH_BASE;
    k->va_high_last = UINT64_MAX;
    k->max_bos_out = PHXN_MAX_BOS;
    k->fence_slots_out = PHXN_FENCE_SLOTS;

    k->now_ns = 1000000ull;
}

static void fake_drop_bo_maps(fake_kext *k, uint32_t handle)
{
    for (uint32_t i = 0u; i < FAKE_MAX_MAPS; i++) {
        if (k->maps[i].used && k->maps[i].handle == handle) {
            k->maps[i].used = 0;
            if (k->live_maps > 0u) k->live_maps--;
        }
    }
}

static void fake_clear_client_state(fake_kext *k)
{
    for (uint32_t h = 1u; h < FAKE_MAX_BOS; h++) {
        if (k->bos[h].host_mem) {
            free(k->bos[h].host_mem);
            k->bos[h].host_mem = NULL;
        }
    }
    memset(k->bos, 0, sizeof(k->bos));
    memset(k->maps, 0, sizeof(k->maps));
    memset(k->ctx_live, 0, sizeof(k->ctx_live));
    k->live_bos = 0u;
    k->shared_live = 0u;
    k->live_maps = 0u;
    k->ctx_live_count = 0u;
}

static void fake_cleanup(fake_kext *k)
{
    fake_clear_client_state(k);
    memset(k, 0, sizeof(*k));
}

static int fake_va_canonical(uint64_t va)
{
    return va < (1ull << 47) || va >= NVMTL_NATIVE_VA_HIGH_BASE;
}

static int fake_ranges_overlap(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
    if (alen == 0ull || blen == 0ull) return 0;
    return a < b + blen && b < a + alen;
}

static const fake_map *fake_find_map_for_bo(const fake_kext *k, uint32_t handle)
{
    for (uint32_t i = 0u; i < FAKE_MAX_MAPS; i++) {
        if (k->maps[i].used && k->maps[i].handle == handle) return &k->maps[i];
    }
    return NULL;
}

static const fake_submit *fake_last_submit(const fake_kext *k)
{
    if (k->submit_count == 0u) return NULL;
    return &k->submits[(k->submit_count - 1u) % FAKE_MAX_SUBMITS];
}

static int fake_find_free_bo(const fake_kext *k)
{
    for (uint32_t h = 1u; h < FAKE_MAX_BOS; h++) {
        if (!k->bos[h].live) return (int)h;
    }
    return -1;
}

static int fake_ib_covered(const fake_kext *k, uint64_t va_canon, uint64_t bytes)
{
    if (bytes == 0ull) return 0;
    uint64_t cur = va_canon & NVMTL_NATIVE_VA_MASK;
    if (cur > UINT64_MAX - bytes) return 0;
    uint64_t end = cur + bytes;
    while (cur < end) {
        int ok = 0;
        for (uint32_t i = 0u; i < FAKE_MAX_MAPS; i++) {
            const fake_map *m = &k->maps[i];
            if (!m->used || !(m->flags & PHX_AMDGPU_VM_PAGE_EXECUTABLE)) continue;
            if (cur >= m->va && cur - m->va < m->size) {
                uint64_t next = m->va + m->size;
                cur = next < end ? next : end;
                ok = 1;
                break;
            }
        }
        if (!ok) return 0;
    }
    return 1;
}

static void fake_reg_surface(fake_kext *k, uint32_t surface_id, uint64_t cookie, uint64_t length)
{
    for (uint32_t i = 0u; i < FAKE_MAX_SURFS; i++) {
        if (k->surfs[i].used && k->surfs[i].surface_id == surface_id) {
            k->surfs[i].cookie = cookie;
            k->surfs[i].length = length;
            return;
        }
    }
    for (uint32_t i = 0u; i < FAKE_MAX_SURFS; i++) {
        if (!k->surfs[i].used) {
            memset(&k->surfs[i], 0, sizeof(k->surfs[i]));
            k->surfs[i].used = 1;
            k->surfs[i].surface_id = surface_id;
            k->surfs[i].cookie = cookie;
            k->surfs[i].length = length;
            k->surfs[i].format = 0x34324241u; /* synthetic 'AB24' */
            k->surfs[i].width = 64u;
            k->surfs[i].height = 64u;
            k->surfs[i].pitch = 256u;
            return;
        }
    }
}

static int fake_expect_shape(fake_kext *k, const nvmtl_phx_call *c, uint32_t sin, uint32_t sout,
                             size_t st_in, size_t st_out)
{
    int ok = 1;
    if (c->scalar_in_count != sin) ok = 0;
    if (sin == 0u) {
        if (c->scalar_in != NULL) ok = 0;
    } else if (c->scalar_in == NULL) {
        ok = 0;
    }
    if (c->scalar_out_capacity != sout) ok = 0;
    if (sout == 0u) {
        if (c->scalar_out != NULL || c->scalar_out_count != NULL) ok = 0;
    } else if (c->scalar_out == NULL || c->scalar_out_count == NULL) {
        ok = 0;
    }
    if (st_in == 0u) {
        if (c->struct_in != NULL || c->struct_in_size != 0u) ok = 0;
    } else if (c->struct_in == NULL || c->struct_in_size != st_in) {
        ok = 0;
    }
    if (st_out == 0u) {
        if (c->struct_out != NULL || c->struct_out_capacity != 0u || c->struct_out_size != NULL) ok = 0;
    } else if (c->struct_out == NULL || c->struct_out_capacity != st_out || c->struct_out_size == NULL) {
        ok = 0;
    }
    if (!ok) k->shape_errors++;
    return ok;
}

static int fake_open_service(void *ctx, uint32_t uc_type, uint64_t *out_conn)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k || !out_conn) return NVMTL_PHX_IO_BAD_ARGUMENT;
    *out_conn = 0ull;
    k->open_attempts++;
    if (uc_type != PHXN_UC_TYPE) return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (k->fail_open_rc) return k->fail_open_rc;
    k->next_conn++;
    k->conn = k->next_conn;
    k->last_conn = k->next_conn;
    k->conn_open = 1;
    k->open_count++;
    *out_conn = k->conn;
    return 0;
}

static int fake_open_service_port(void *ctx, uint64_t service_port, uint32_t uc_type,
                                  uint64_t *out_conn)
{
    fake_kext *k = (fake_kext *)ctx;
    if (service_port != 56723ull) return NVMTL_PHX_IO_BAD_ARGUMENT;
    return fake_open_service(k, uc_type, out_conn);
}

static void fake_close_service(void *ctx, uint64_t conn)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k) return;
    if (!k->conn_open || conn != k->conn) {
        k->close_errors++;
        return;
    }
    k->close_count++;
    k->live_bos_at_close = k->live_bos;
    k->live_maps_at_close = k->live_maps;
    k->ctx_at_close = k->ctx_live_count;
    /* IOServiceClose tears down every client asset on the kernel side. */
    fake_clear_client_state(k);
    k->conn_open = 0;
    k->hello_done = 0;
    k->conn = 0ull;
}

/* Handles selectors 0..8 and 23 with kernel-identical shape and value validation. */
static int fake_handle_hello(fake_kext *k, nvmtl_phx_call *c)
{
    if (!fake_expect_shape(k, c, 2u, 4u, 0u, 0u)) return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (k->fail_hello_rc) return k->fail_hello_rc;
    const uint64_t allowed = (uint64_t)(PHXN_HELLO_F_MINOR | PHXN_HELLO_F_SURFSHARE | PHXN_HELLO_F_LIVEDIAG |
                                        PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB);
    if (c->scalar_in[1] & ~allowed) return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (c->scalar_in[0] != PHXN_ABI_VERSION) return NVMTL_PHX_IO_UNSUPPORTED;
    const uint64_t req_caps = c->scalar_in[1] & (uint64_t)(PHXN_HELLO_F_SURFSHARE | PHXN_HELLO_F_LIVEDIAG);
    uint64_t granted = k->hello_caps & req_caps;
    if ((granted & PHXN_HELLO_F_LIVEDIAG) && !(granted & PHXN_HELLO_F_SURFSHARE))
        granted &= ~(uint64_t)PHXN_HELLO_F_LIVEDIAG;
    granted |= k->hello_force_caps;
    c->scalar_out[0] = (uint64_t)PHXN_ABI_VERSION |
                       ((c->scalar_in[1] & PHXN_HELLO_F_MINOR) ? ((uint64_t)k->abi_minor << 16) : 0ull) |
                       granted;
    c->scalar_out[1] = (uint64_t)k->kext_build;
    c->scalar_out[2] = (uint64_t)k->hello_max_ibs;
    c->scalar_out[3] = (uint64_t)k->hello_vmid;
    *c->scalar_out_count = 4u;
    k->hello_done = 1;
    k->last_hello_flags = c->scalar_in[1];
    return 0;
}

static int fake_handle_queryinfo(fake_kext *k, nvmtl_phx_call *c)
{
    if (!fake_expect_shape(k, c, 0u, 0u, 0u, sizeof(struct phxn_info))) return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (k->fail_queryinfo_rc) return k->fail_queryinfo_rc;
    struct phxn_info info;
    memset(&info, 0, sizeof(info));
    info.abi_version = PHXN_ABI_VERSION;
    info.kext_build = k->queryinfo_build;
    info.flags = PHXN_INFO_S1B_POSITIVE | PHXN_INFO_NATIVE_BOOT |
                 ((k->hello_caps & PHXN_HELLO_F_SURFSHARE) ? (uint32_t)PHXN_INFO_SURFSHARE : 0u) |
                 k->queryinfo_force_flags;
    info.vmid = k->queryinfo_vmid;
    info.gb_addr_config = 0x242u;
    info.gc_version = (11u << 16) | 1u;
    info.ring_size_dw = (uint32_t)k->ring_size_dw;
    info.max_ibs = k->queryinfo_max_ibs;
    info.vram_vis_total = k->vram_vis_total;
    info.vram_vis_free = k->vram_vis_total;
    info.vram_hi_total = k->vram_hi_total;
    info.vram_hi_free = k->vram_hi_total;
    info.gtt_cap = k->gtt_cap;
    info.va_low_first = k->va_low_first;
    info.va_low_last = k->va_low_last;
    info.va_high_first = k->va_high_first;
    info.va_high_last = k->va_high_last;
    info.max_bos = k->max_bos_out;
    info.fence_slots = k->fence_slots_out;
    info.reserved[2] = k->queryinfo_minor;
    info.reserved[3] = 1u;
    memcpy(c->struct_out, &info, sizeof(info));
    *c->struct_out_size = k->queryinfo_short ? sizeof(info) - 1u : sizeof(info);
    return 0;
}

static int fake_handle_bocreate(fake_kext *k, nvmtl_phx_call *c)
{
    if (!fake_expect_shape(k, c, 0u, 4u, sizeof(struct phxn_gem_create_in), 0u)) return NVMTL_PHX_IO_BAD_ARGUMENT;
    k->bo_create_calls++;
    if (k->fail_bo_create_rc) return k->fail_bo_create_rc;
    const struct phxn_gem_create_in *in = (const struct phxn_gem_create_in *)c->struct_in;
    if (in->bo_size == 0ull || in->bo_size > (64ull << 30)) return NVMTL_PHX_IO_BAD_ARGUMENT;
    const uint64_t align = in->alignment;
    if (align && ((align & (align - 1ull)) || align > (2ull << 20))) return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (in->domains == 0ull ||
        (in->domains & ~(uint64_t)(PHX_AMDGPU_GEM_DOMAIN_GTT | PHX_AMDGPU_GEM_DOMAIN_VRAM)))
        return NVMTL_PHX_IO_UNSUPPORTED;
    if (in->domain_flags & (uint64_t)(PHX_AMDGPU_GEM_CREATE_ENCRYPTED | PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9 |
                                      PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE))
        return NVMTL_PHX_IO_UNSUPPORTED;
    if (k->bo_create_zero_handle) {
        c->scalar_out[0] = 0ull;
        c->scalar_out[1] = (in->bo_size + 4095ull) & ~4095ull;
        c->scalar_out[2] = PHX_AMDGPU_GEM_DOMAIN_GTT;
        c->scalar_out[3] = 0ull;
        *c->scalar_out_count = 4u;
        return 0;
    }
    if (k->bo_create_force_handle) {
        /* Simulate a broken kernel echoing an existing handle: no new allocation is created. */
        c->scalar_out[0] = (uint64_t)k->bo_create_force_handle;
        c->scalar_out[1] = (in->bo_size + 4095ull) & ~4095ull;
        c->scalar_out[2] = PHX_AMDGPU_GEM_DOMAIN_GTT;
        c->scalar_out[3] = 0ull;
        *c->scalar_out_count = 4u;
        return 0;
    }
    const int free_h = fake_find_free_bo(k);
    if (free_h < 0) return NVMTL_PHX_IO_NO_RESOURCES;
    const uint32_t h = (uint32_t)free_h;
    fake_bo *b = &k->bos[h];
    memset(b, 0, sizeof(*b));
    b->live = 1;
    b->gen = ++k->gen_counter;
    b->size = (in->bo_size + 4095ull) & ~4095ull;
    b->domains = in->domains;
    b->domain_flags = in->domain_flags;
    k->live_bos++;

    uint64_t out_size = b->size;
    if (k->bo_create_bad_size == 1) out_size = b->size + 16ull;
    else if (k->bo_create_bad_size == 2) out_size = b->size - 4096ull;
    else if (k->bo_create_bad_size == 3) out_size = 0ull;

    c->scalar_out[0] = (uint64_t)h;
    c->scalar_out[1] = out_size;
    c->scalar_out[2] = (in->domains & PHX_AMDGPU_GEM_DOMAIN_VRAM) ? 4ull : 2ull;
    c->scalar_out[3] = 0ull;
    *c->scalar_out_count = 4u;
    return 0;
}

static int fake_handle_bofree(fake_kext *k, nvmtl_phx_call *c)
{
    if (!fake_expect_shape(k, c, 1u, 0u, 0u, 0u)) return NVMTL_PHX_IO_BAD_ARGUMENT;
    k->bo_free_calls++;
    const uint32_t h = (uint32_t)c->scalar_in[0];
    if (h == 0u || h >= FAKE_MAX_BOS || !k->bos[h].live) {
        k->bo_free_missing_calls++;
        return NVMTL_PHX_IO_NOT_FOUND;
    }
    fake_bo *b = &k->bos[h];
    if (b->shared) {
        k->bo_free_on_shared_calls++;
        return NVMTL_PHX_IO_UNSUPPORTED;
    }
    if (b->host_mem) {
        free(b->host_mem);
        b->host_mem = NULL;
        b->host_bytes = 0ull;
    }
    fake_drop_bo_maps(k, h);
    memset(b, 0, sizeof(*b));
    if (k->live_bos > 0u) k->live_bos--;
    return 0;
}

static int fake_handle_gemva(fake_kext *k, nvmtl_phx_call *c)
{
    if (!fake_expect_shape(k, c, 0u, 0u, sizeof(struct phxn_gem_va), 0u)) return NVMTL_PHX_IO_BAD_ARGUMENT;
    const struct phxn_gem_va *v = (const struct phxn_gem_va *)c->struct_in;
    if (v->_pad || v->vm_timeline_point || v->vm_timeline_syncobj_out || v->num_syncobj_handles ||
        v->input_fence_syncobj_handles)
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (v->handle == 0u || (v->flags & PHX_AMDGPU_VM_PAGE_PRT)) return NVMTL_PHX_IO_UNSUPPORTED;
    if (v->operation == PHX_AMDGPU_VA_OP_CLEAR || v->operation == PHX_AMDGPU_VA_OP_REPLACE)
        return NVMTL_PHX_IO_UNSUPPORTED;
    if (v->operation != PHX_AMDGPU_VA_OP_MAP && v->operation != PHX_AMDGPU_VA_OP_UNMAP)
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (!fake_va_canonical(v->va_address)) return NVMTL_PHX_IO_BAD_ARGUMENT;

    if (v->handle >= FAKE_MAX_BOS || !k->bos[v->handle].live) return NVMTL_PHX_IO_NOT_FOUND;
    fake_bo *b = &k->bos[v->handle];

    if (v->operation == PHX_AMDGPU_VA_OP_MAP) {
        if (k->fail_gemva_map_rc) {
            k->gemva_map_calls++;
            return k->fail_gemva_map_rc;
        }
        k->gemva_map_calls++;
        if (b->shared && (v->flags & PHX_AMDGPU_VM_PAGE_EXECUTABLE)) {
            k->exec_on_shared_calls++;
            return NVMTL_PHX_IO_UNSUPPORTED;
        }
        const uint64_t va = v->va_address & NVMTL_NATIVE_VA_MASK;
        const uint64_t off = v->offset_in_bo;
        const uint64_t size = v->map_size;
        if (((v->va_address | off | size) & 4095ull) || size == 0ull) return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (va < 0x10000ull || size > (1ull << 48) || va > (1ull << 48) - size)
            return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (off > b->size || size > b->size - off) return NVMTL_PHX_IO_BAD_ARGUMENT;
        int free_map = -1;
        for (uint32_t i = 0u; i < FAKE_MAX_MAPS; i++) {
            const fake_map *m = &k->maps[i];
            if (!m->used) {
                if (free_map < 0) free_map = (int)i;
                continue;
            }
            if (fake_ranges_overlap(va, size, m->va, m->size)) return NVMTL_PHX_IO_BAD_ARGUMENT;
        }
        if (free_map < 0) return NVMTL_PHX_IO_NO_MEMORY;
        fake_map *m = &k->maps[(uint32_t)free_map];
        m->used = 1;
        m->handle = v->handle;
        m->va = va;
        m->size = size;
        m->flags = v->flags;
        k->live_maps++;
        return 0;
    }

    k->gemva_unmap_calls++;
    const uint64_t va = v->va_address & NVMTL_NATIVE_VA_MASK;
    for (uint32_t i = 0u; i < FAKE_MAX_MAPS; i++) {
        fake_map *m = &k->maps[i];
        if (m->used && m->handle == v->handle && m->va == va && m->size == v->map_size) {
            m->used = 0;
            if (k->live_maps > 0u) k->live_maps--;
            return 0;
        }
    }
    return NVMTL_PHX_IO_BAD_ARGUMENT;
}

static int fake_handle_ctx(fake_kext *k, nvmtl_phx_call *c)
{
    if (!fake_expect_shape(k, c, 0u, 0u, sizeof(struct phxn_ctx), sizeof(struct phxn_ctx)))
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    const struct phxn_ctx *in = (const struct phxn_ctx *)c->struct_in;
    struct phxn_ctx out;
    memset(&out, 0, sizeof(out));
    if (in->op == PHX_AMDGPU_CTX_OP_ALLOC_CTX) {
        const uint32_t attempt = ++k->ctx_alloc_calls;
        if (k->fail_ctx_on_alloc && attempt == k->fail_ctx_on_alloc) return NVMTL_PHX_IO_NO_RESOURCES;
        uint32_t id = 1u;
        while (id <= FAKE_MAX_CTX && k->ctx_live[id]) id++;
        if (id > FAKE_MAX_CTX) return NVMTL_PHX_IO_NO_RESOURCES;
        k->ctx_live[id] = 1u;
        k->ctx_live_count++;
        out.op = id;
    } else if (in->op == PHX_AMDGPU_CTX_OP_FREE_CTX) {
        if (in->ctx_id == 0u || in->ctx_id > FAKE_MAX_CTX || !k->ctx_live[in->ctx_id])
            return NVMTL_PHX_IO_NOT_FOUND;
        k->ctx_live[in->ctx_id] = 0u;
        if (k->ctx_live_count > 0u) k->ctx_live_count--;
        k->ctx_free_calls++;
    } else {
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    }
    memcpy(c->struct_out, &out, sizeof(out));
    *c->struct_out_size = sizeof(out);
    return 0;
}

static int fake_handle_submit(fake_kext *k, nvmtl_phx_call *c)
{
    const int shape_ok = c->scalar_in_count == 0u && c->scalar_in == NULL &&
                         c->scalar_out != NULL && c->scalar_out_capacity == 1u && c->scalar_out_count != NULL &&
                         c->struct_out == NULL && c->struct_out_capacity == 0u && c->struct_out_size == NULL &&
                         c->struct_in != NULL &&
                         c->struct_in_size >= 64u &&
                         c->struct_in_size <= sizeof(struct phxn_cs_in) + sizeof(struct phxn_cs_ib) * PHXN_MAX_IBS;
    if (!shape_ok) {
        k->shape_errors++;
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    }
    struct phxn_cs_in h;
    memcpy(&h, c->struct_in, sizeof(h));
    if (h.abi != PHXN_ABI_VERSION || h.num_ibs < 1u || h.num_ibs > PHXN_MAX_IBS ||
        c->struct_in_size != sizeof(h) + (size_t)h.num_ibs * sizeof(struct phxn_cs_ib) ||
        h.reserved != 0ull || (h.flags & ~(uint32_t)PHXN_CS_HAS_FENCE)) {
        k->shape_errors++;
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    }
    if (h.ctx_id == 0u || h.ctx_id > FAKE_MAX_CTX || !k->ctx_live[h.ctx_id]) return NVMTL_PHX_IO_NOT_FOUND;
    if (k->fail_submit_rc) return k->fail_submit_rc;
    if ((h.flags & PHXN_CS_HAS_FENCE) == 0u && (h.fence_handle != 0u || h.fence_offset != 0u))
        return NVMTL_PHX_IO_BAD_ARGUMENT;

    const uint8_t *raw = (const uint8_t *)c->struct_in;
    uint32_t first_ip = 0u;
    uint64_t first_va = 0ull;
    uint32_t first_bytes = 0u;
    for (uint32_t i = 0u; i < h.num_ibs; i++) {
        struct phxn_cs_ib ib;
        memcpy(&ib, raw + sizeof(h) + (size_t)i * sizeof(ib), sizeof(ib));
        if (ib._pad || (ib.ip_type != PHX_AMDGPU_HW_IP_GFX && ib.ip_type != PHX_AMDGPU_HW_IP_COMPUTE) ||
            ib.ip_instance != 0u || ib.ring != 0u)
            return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (ib.ib_bytes == 0u || (ib.ib_bytes & 3u) || ib.ib_bytes > 0xFFFFFu * 4u)
            return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (!fake_va_canonical(ib.va_start) || (ib.va_start & 3u)) return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (ib.flags & (uint32_t)(PHX_AMDGPU_IB_FLAG_CE | PHX_AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID |
                                  PHX_AMDGPU_IB_FLAGS_SECURE | PHX_AMDGPU_IB_FLAG_EMIT_MEM_SYNC))
            return NVMTL_PHX_IO_UNSUPPORTED;
        if (ib.flags & ~(uint32_t)(PHX_AMDGPU_IB_FLAG_PREAMBLE | PHX_AMDGPU_IB_FLAG_PREEMPT |
                                   PHX_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE))
            return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (!fake_ib_covered(k, ib.va_start, ib.ib_bytes)) return NVMTL_PHX_IO_BAD_ARGUMENT;
        if (i == 0u) {
            first_ip = ib.ip_type;
            first_va = ib.va_start;
            first_bytes = ib.ib_bytes;
        }
    }

    k->emitted++;
    fake_submit *s = &k->submits[k->submit_count % FAKE_MAX_SUBMITS];
    memset(s, 0, sizeof(*s));
    s->ticket = k->emitted;
    s->ip_type = first_ip;
    s->ctx_id = h.ctx_id;
    s->ib_va = first_va;
    s->ib_bytes = first_bytes;
    s->num_ibs = h.num_ibs;
    k->submit_count++;

    c->scalar_out[0] = k->submit_zero_seq ? 0ull : k->emitted;
    *c->scalar_out_count = 1u;
    return 0;
}

static int fake_handle_waitseq(fake_kext *k, nvmtl_phx_call *c)
{
    if (!fake_expect_shape(k, c, 3u, 3u, 0u, 0u)) return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (!k->hello_done) return NVMTL_PHX_IO_NOT_READY;
    if (k->fail_wait_rc) return k->fail_wait_rc;
    uint64_t target = c->scalar_in[0];
    if (target == PHXN_SEQ_LAST) target = k->emitted;
    if (target > k->emitted) return NVMTL_PHX_IO_BAD_ARGUMENT;
    uint64_t timeout = c->scalar_in[1];
    if (timeout > PHXN_WAIT_CAP_NS) timeout = PHXN_WAIT_CAP_NS;
    k->waitseq_calls++;
    if (timeout > 0ull) {
        k->waitseq_nonzero_calls++;
        if (timeout > k->waitseq_max_timeout) k->waitseq_max_timeout = timeout;
        k->now_ns += timeout;
    }
    if (k->auto_retire && k->now_ns >= k->auto_retire_at_ns) k->retired = k->emitted;
    c->scalar_out[0] = (k->retired < target) ? 1ull : 0ull;
    c->scalar_out[1] = k->retired;
    c->scalar_out[2] = k->emitted;
    *c->scalar_out_count = 3u;
    return 0;
}

static const fake_surf_entry *fake_find_surface(const fake_kext *k, uint32_t surface_id)
{
    for (uint32_t i = 0u; i < FAKE_MAX_SURFS; i++) {
        if (k->surfs[i].used && k->surfs[i].surface_id == surface_id) return &k->surfs[i];
    }
    return NULL;
}

static int fake_handle_surfshare(fake_kext *k, nvmtl_phx_call *c)
{
    if (!fake_expect_shape(k, c, 0u, 0u, sizeof(struct phxn_surf_share), sizeof(struct phxn_surf_share)))
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (k->fail_surf_rc) return k->fail_surf_rc;
    struct phxn_surf_share in;
    memcpy(&in, c->struct_in, sizeof(in));
    struct phxn_surf_share out = in;
    out.bo_handle = 0u;
    out.cookie = 0ull;
    out.state = PHXN_SS_STATE_NONE;
    out.status = (uint32_t)NVMTL_PHX_STATUS_BAD_ARGUMENT;

    if (in.version != PHXN_SURF_SHARE_VERSION || in.reserved[0] || in.reserved[1] || in.reserved[2] ||
        in.reserved[3]) {
        memcpy(c->struct_out, &out, sizeof(out));
        *c->struct_out_size = sizeof(out);
        return 0;
    }

    if (in.op == PHXN_SS_OP_IMPORT) {
        k->surf_import_calls++;
        if (in.plane != 0u) {
            out.status = (uint32_t)NVMTL_PHX_STATUS_UNSUPPORTED;
        } else if (in.flags == 0u || (in.flags & ~(uint32_t)(PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE)) != 0u) {
            out.status = (uint32_t)NVMTL_PHX_STATUS_BAD_ARGUMENT;
        } else if (k->surf_import_force_status != 0u) {
            out.status = k->surf_import_force_status;
        } else {
            const fake_surf_entry *e = fake_find_surface(k, in.surfaceID);
            if (!e || e->cookie != in.cookie) {
                out.status = (uint32_t)NVMTL_PHX_STATUS_BAD_ARGUMENT;
            } else {
                const int fh = fake_find_free_bo(k);
                if (fh < 0) {
                    out.status = (uint32_t)NVMTL_PHX_STATUS_NO_RESOURCES;
                } else {
                    const uint32_t h = (uint32_t)fh;
                    fake_bo *b = &k->bos[h];
                    memset(b, 0, sizeof(*b));
                    b->live = 1;
                    b->shared = 1;
                    b->gen = ++k->gen_counter;
                    b->size = e->length;
                    b->surface_id = e->surface_id;
                    b->plane = e->plane;
                    b->share_flags = in.flags;
                    b->cookie = in.cookie;
                    k->live_bos++;
                    k->shared_live++;
                    out.status = (uint32_t)NVMTL_PHX_STATUS_OK;
                    out.bo_handle = h;
                    out.offset = 0ull;
                    out.length = e->length;
                    out.format = e->format;
                    out.width = e->width;
                    out.height = e->height;
                    out.pitch = e->pitch;
                    if (k->surf_import_bad_length == 1) out.length = e->length + 8ull;
                    else if (k->surf_import_bad_length == 2) out.length = e->length / 2ull;
                    if (k->surf_import_bad_offset) out.offset = 4ull;
                }
            }
        }
    } else if (in.op == PHXN_SS_OP_RELEASE) {
        k->surf_release_calls++;
        const uint32_t h = in.bo_handle;
        if (h == 0u || h >= FAKE_MAX_BOS || !k->bos[h].live) {
            out.status = (uint32_t)NVMTL_PHX_STATUS_NOT_FOUND;
        } else if (!k->bos[h].shared) {
            out.status = (uint32_t)NVMTL_PHX_STATUS_BAD_ARGUMENT;
        } else {
            fake_drop_bo_maps(k, h);
            memset(&k->bos[h], 0, sizeof(k->bos[h]));
            if (k->live_bos > 0u) k->live_bos--;
            if (k->shared_live > 0u) k->shared_live--;
            out.status = (uint32_t)NVMTL_PHX_STATUS_OK;
        }
    } else {
        out.status = (uint32_t)NVMTL_PHX_STATUS_UNSUPPORTED;
    }
    memcpy(c->struct_out, &out, sizeof(out));
    *c->struct_out_size = sizeof(out);
    return 0;
}

static int fake_call_method(void *ctx, uint64_t conn, uint32_t selector, nvmtl_phx_call *call)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k || !call) return NVMTL_PHX_IO_BAD_ARGUMENT;
    if (!k->conn_open || conn != k->conn) return NVMTL_PHX_IO_NOT_OPEN;
    k->total_calls++;
    if (selector < FAKE_SELECTOR_CAP) k->calls_by_selector[selector]++;
    else k->bad_selector_calls++;

    switch (selector) {
    case PHXN_SEL_HELLO:      return fake_handle_hello(k, call);
    case PHXN_SEL_QUERYINFO:  return fake_handle_queryinfo(k, call);
    case PHXN_SEL_BOCREATE:   return fake_handle_bocreate(k, call);
    case PHXN_SEL_BOFREE:     return fake_handle_bofree(k, call);
    case PHXN_SEL_GEMVA:      return fake_handle_gemva(k, call);
    case PHXN_SEL_CTX:        return fake_handle_ctx(k, call);
    case PHXN_SEL_SUBMIT:     return fake_handle_submit(k, call);
    case PHXN_SEL_WAITSEQ:    return fake_handle_waitseq(k, call);
    case PHXN_SEL_SURF_SHARE: return fake_handle_surfshare(k, call);
    default:
        k->bad_selector_calls++;
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    }
}

static int fake_map_memory(void *ctx, uint64_t conn, uint32_t memory_type, void **out_ptr, uint64_t *out_size)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k || !out_ptr || !out_size) return NVMTL_PHX_IO_BAD_ARGUMENT;
    *out_ptr = NULL;
    *out_size = 0ull;
    if (!k->conn_open || conn != k->conn) return NVMTL_PHX_IO_NOT_OPEN;
    k->map_memory_calls++;
    if (k->fail_map_rc) return k->fail_map_rc;
    const uint32_t h = memory_type;
    if (h == 0u || h >= FAKE_MAX_BOS || !k->bos[h].live) return NVMTL_PHX_IO_NOT_FOUND;
    fake_bo *b = &k->bos[h];
    if (b->shared || b->host_mem != NULL || b->size == 0ull || b->size > (64ull << 20)) {
        k->map_memory_errors++;
        return NVMTL_PHX_IO_BAD_ARGUMENT;
    }
    void *p = calloc(1u, (size_t)b->size);
    if (!p) return NVMTL_PHX_IO_NO_MEMORY;
    b->host_mem = p;
    b->host_bytes = b->size;
    *out_ptr = p;
    *out_size = k->map_short ? (b->size / 2ull) : b->size;
    return 0;
}

static void fake_unmap_memory(void *ctx, uint64_t conn, uint32_t memory_type, void *ptr)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k || !ptr) return;
    k->unmap_memory_calls++;
    const uint32_t h = memory_type;
    if (conn != k->conn || h == 0u || h >= FAKE_MAX_BOS || k->bos[h].host_mem != ptr) {
        k->map_memory_errors++;
        return;
    }
    free(ptr);
    k->bos[h].host_mem = NULL;
    k->bos[h].host_bytes = 0ull;
}

static uint64_t fake_monotonic_time_ns(void *ctx)
{
    const fake_kext *k = (const fake_kext *)ctx;
    return k ? k->now_ns : 0ull;
}

static void fake_sleep_ns(void *ctx, uint64_t ns)
{
    fake_kext *k = (fake_kext *)ctx;
    if (!k) return;
    k->sleep_calls++;
    k->now_ns += ns;
    k->sleep_accum_ns += ns;
    if (k->auto_fence_ptr && k->now_ns >= k->auto_retire_at_ns) {
        __atomic_store_n(k->auto_fence_ptr, k->auto_fence_seq, __ATOMIC_RELEASE);
        k->auto_fence_ptr = NULL;
    }
}

static nvmtl_phx_iokit_ops fake_iokit_ops(fake_kext *k)
{
    nvmtl_phx_iokit_ops io;
    memset(&io, 0, sizeof(io));
    io.open_service = fake_open_service;
    io.open_service_port = fake_open_service_port;
    io.close_service = fake_close_service;
    io.call_method = fake_call_method;
    io.map_memory = fake_map_memory;
    io.unmap_memory = fake_unmap_memory;
    io.monotonic_time_ns = fake_monotonic_time_ns;
    io.sleep_ns = fake_sleep_ns;
    io.ctx = k;
    return io;
}

static nvmtl_native_status create_with_fake(fake_kext *k, nvmtl_phx_transport **out_tr)
{
    nvmtl_phx_transport_config cfg;
    nvmtl_phx_transport_config_init(&cfg, fake_iokit_ops(k));
    if (out_tr) *out_tr = NULL;
    return nvmtl_phx_transport_create(&cfg, out_tr);
}

static void test_preferred_accelerator_port_open(void)
{
    fake_kext k;
    nvmtl_phx_iokit_ops io;
    fake_init(&k);
    io = fake_iokit_ops(&k);
    nvmtl_phx_transport_config cfg;
    nvmtl_phx_transport_config_init(&cfg, io);
    cfg.preferred_service_port = 56723ull;
    nvmtl_phx_transport *tr = NULL;
    CHECK(nvmtl_phx_transport_create(&cfg, &tr) == NVMTL_NATIVE_OK);
    CHECK(tr != NULL);
    CHECK(k.open_attempts == 1u);
    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1u);
    fake_cleanup(&k);
}

static void test_proxy_fallback_and_diagnostics(void)
{
    fake_kext k;
    fake_init(&k);
    nvmtl_phx_iokit_ops io = fake_iokit_ops(&k);
    nvmtl_phx_transport_config cfg;
    nvmtl_strict_bootstrap_diag_t diag;
    nvmtl_phx_transport_config_init(&cfg, io);
    cfg.preferred_service_port = 56723ull;
    cfg.bootstrap_diag = &diag;
    io.open_service_port = NULL;
    cfg.iokit = io;
    nvmtl_phx_transport *tr = NULL;
    CHECK(nvmtl_phx_transport_create(&cfg, &tr) == NVMTL_NATIVE_OK);
    CHECK(diag.open_path == 2u);
    nvmtl_phx_transport_destroy(tr);
    fake_cleanup(&k);
}

/* =================================================================================================================
 * Test 1: compile-time / runtime golden ABI lock
 * ================================================================================================================= */

static void test_golden_abi(void)
{
    /* Selector numbers and wire-struct geometry (PhxNativeABI.h, ABI v1.12, build 36). */
    CHECK(PHXN_SEL_HELLO == 0 && PHXN_SEL_QUERYINFO == 1 && PHXN_SEL_READREGS == 2);
    CHECK(PHXN_SEL_BOCREATE == 3 && PHXN_SEL_BOFREE == 4 && PHXN_SEL_GEMVA == 5);
    CHECK(PHXN_SEL_CTX == 6 && PHXN_SEL_SUBMIT == 7 && PHXN_SEL_WAITSEQ == 8);
    CHECK(PHXN_SEL_SURF_SHARE == 23);
    CHECK(PHXN_UC_TYPE == 0x4E34384Eu && PHXN_ABI_VERSION == 1u && PHXN_ABI_MINOR == 12u);
    CHECK(NVMTL_PHX_KEXT_BUILD == 36u && NVMTL_PHX_MAX_IBS == 64u && NVMTL_PHX_MAX_BOS == 4096u);
    CHECK(NVMTL_PHX_VMID == 8u && NVMTL_PHX_MAX_FENCE_SLOTS == 16u && NVMTL_PHX_WAIT_CAP_NS == 2000000000ull);

    CHECK(sizeof(struct phxn_gem_create_in) == 32u);
    CHECK(sizeof(struct phxn_gem_va) == 64u);
    CHECK(sizeof(struct phxn_ctx) == 16u);
    CHECK(sizeof(struct phxn_cs_ib) == 32u);
    CHECK(sizeof(struct phxn_cs_in) == 32u);
    CHECK(sizeof(struct phxn_info) == 192u);
    CHECK(sizeof(struct phxn_surf_share) == 96u);

    CHECK(offsetof(struct phxn_info, abi_version) == 0u);
    CHECK(offsetof(struct phxn_info, kext_build) == 4u);
    CHECK(offsetof(struct phxn_info, vmid) == 12u);
    CHECK(offsetof(struct phxn_info, ring_size_dw) == 24u);
    CHECK(offsetof(struct phxn_info, max_ibs) == 28u);
    CHECK(offsetof(struct phxn_info, vram_vis_total) == 32u);
    CHECK(offsetof(struct phxn_info, gtt_cap) == 64u);
    CHECK(offsetof(struct phxn_info, va_low_first) == 120u);
    CHECK(offsetof(struct phxn_info, va_high_first) == 136u);
    CHECK(offsetof(struct phxn_info, max_bos) == 152u);
    CHECK(offsetof(struct phxn_info, fence_slots) == 156u);
    CHECK(offsetof(struct phxn_info, reserved) == 160u);

    CHECK(offsetof(struct phxn_gem_va, handle) == 0u);
    CHECK(offsetof(struct phxn_gem_va, operation) == 8u);
    CHECK(offsetof(struct phxn_gem_va, flags) == 12u);
    CHECK(offsetof(struct phxn_gem_va, va_address) == 16u);
    CHECK(offsetof(struct phxn_gem_va, map_size) == 32u);

    CHECK(offsetof(struct phxn_cs_in, ctx_id) == 4u);
    CHECK(offsetof(struct phxn_cs_in, num_ibs) == 8u);
    CHECK(offsetof(struct phxn_cs_in, fence_handle) == 16u);
    CHECK(offsetof(struct phxn_cs_in, fence_offset) == 20u);
    CHECK(offsetof(struct phxn_cs_ib, va_start) == 8u);
    CHECK(offsetof(struct phxn_cs_ib, ib_bytes) == 16u);
    CHECK(offsetof(struct phxn_cs_ib, ip_type) == 20u);

    CHECK(offsetof(struct phxn_surf_share, version) == 0u);
    CHECK(offsetof(struct phxn_surf_share, op) == 4u);
    CHECK(offsetof(struct phxn_surf_share, surfaceID) == 8u);
    CHECK(offsetof(struct phxn_surf_share, length) == 40u);
    CHECK(offsetof(struct phxn_surf_share, cookie) == 48u);
    CHECK(offsetof(struct phxn_surf_share, bo_handle) == 64u);
    CHECK(offsetof(struct phxn_surf_share, status) == 68u);
    CHECK(offsetof(struct phxn_surf_share, state) == 72u);
    CHECK(offsetof(struct phxn_surf_share, flags) == 76u);
    CHECK(offsetof(struct phxn_surf_share, reserved) == 80u);

    /* Golden selector table completeness. */
    size_t n = 0;
    const nvmtl_phx_selector_spec *t = nvmtl_phx_selector_table(&n);
    CHECK(t != NULL && n == 9u);
    CHECK(nvmtl_phx_selector_table(NULL) == t);
    if (t && n == 9u) {
        static const struct { uint32_t sel; const char *name; uint32_t si, so, in_min, in_max, out; } expect[9] = {
            { PHXN_SEL_HELLO,      "HELLO",      2, 4, 0,  0,   0   },
            { PHXN_SEL_QUERYINFO,  "QUERYINFO",  0, 0, 0,  0,   192 },
            { PHXN_SEL_BOCREATE,   "BOCREATE",   0, 4, 32, 32,  0   },
            { PHXN_SEL_BOFREE,     "BOFREE",     1, 0, 0,  0,   0   },
            { PHXN_SEL_GEMVA,      "GEMVA",      0, 0, 64, 64,  0   },
            { PHXN_SEL_CTX,        "CTX",        0, 0, 16, 16,  16  },
            { PHXN_SEL_SUBMIT,     "SUBMIT",     0, 1, 32, 32 + 32 * 64, 0 },
            { PHXN_SEL_WAITSEQ,    "WAITSEQ",    3, 3, 0,  0,   0   },
            { PHXN_SEL_SURF_SHARE, "SURF_SHARE", 0, 0, 96, 96,  96  },
        };
        for (size_t i = 0; i < 9u; i++) {
            CHECK(t[i].selector == expect[i].sel);
            CHECK(t[i].name != NULL && strcmp(t[i].name, expect[i].name) == 0);
            CHECK(t[i].scalar_in == expect[i].si && t[i].scalar_out == expect[i].so);
            CHECK(t[i].struct_in_min == expect[i].in_min && t[i].struct_in_max == expect[i].in_max);
            CHECK(t[i].struct_out == expect[i].out);
        }
    }

    /* Static-only ABI report (tr == NULL). */
    nvmtl_phx_abi_report rep;
    memset(&rep, 0, sizeof(rep));
    CHECK(nvmtl_phx_transport_verify_abi(NULL, &rep) == NVMTL_NATIVE_OK);
    CHECK(rep.expected_abi_version == 1u && rep.expected_abi_minor == 12u);
    CHECK(rep.expected_kext_build == 36u && rep.expected_max_ibs == 64u && rep.expected_vmid == 8u);
    CHECK(rep.observed_abi_version == 0u && rep.observed_kext_build == 0u);
    CHECK(rep.selector_table_ok == 1u && rep.struct_layouts_ok == 1u && rep.handshake_ok == 0u);
    CHECK(rep.abi_fingerprint != 0ull);
    nvmtl_phx_abi_report rep2;
    CHECK(nvmtl_phx_transport_verify_abi(NULL, &rep2) == NVMTL_NATIVE_OK);
    CHECK(rep2.abi_fingerprint == rep.abi_fingerprint);
    CHECK(nvmtl_phx_transport_verify_abi(NULL, NULL) == NVMTL_NATIVE_OK);
}

/* =================================================================================================================
 * Test 2: HELLO decode / handshake verification
 * ================================================================================================================= */

static void test_hello_decode(void)
{
    const uint64_t good0 = (uint64_t)PHXN_ABI_VERSION | ((uint64_t)PHXN_ABI_MINOR << 16) | PHXN_HELLO_F_SURFSHARE;
    nvmtl_phx_handshake hs;
    nvmtl_phx_handshake *const hs_ptr = &hs;

    {
        const uint64_t out[4] = { good0, 36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out, hs_ptr) == NVMTL_NATIVE_OK);
        CHECK(hs.abi_version == 1u && hs.abi_minor == 12u && hs.kext_build == 36u);
        CHECK(hs.max_ibs == 64u && hs.vmid == 8u && hs.hello_flags == PHXN_HELLO_F_SURFSHARE);
        CHECK(nvmtl_phx_verify_handshake(hs_ptr) == NVMTL_NATIVE_OK);
    }
    /* Build drift must fail closed. */
    {
        const uint64_t out[4] = { good0, 37ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
        const uint64_t out2[4] = { good0, 35ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out2, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
    }
    /* Minor / version drift. */
    {
        const uint64_t out[4] = { (uint64_t)PHXN_ABI_VERSION | ((uint64_t)11u << 16) | PHXN_HELLO_F_SURFSHARE,
                                  36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
        const uint64_t out2[4] = { (uint64_t)2u | ((uint64_t)12u << 16) | PHXN_HELLO_F_SURFSHARE,
                                   36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out2, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
    }
    /* Non-zero upper 32 bits and unknown capability bits. */
    {
        const uint64_t out[4] = { good0 | (1ull << 40), 36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
        const uint64_t out2[4] = { (uint64_t)PHXN_ABI_VERSION | ((uint64_t)12u << 16) | (1u << 8),
                                   36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out2, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
        const uint64_t out3[4] = { good0 | (1u << 13), 36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out3, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
    }
    /* LIVEDIAG requires a SURFSHARE grant, and unsolicited VCN grants are rejected. */
    {
        const uint64_t base = (uint64_t)PHXN_ABI_VERSION | ((uint64_t)12u << 16);
        const uint64_t out[4] = { base | PHXN_HELLO_F_LIVEDIAG, 36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out, hs_ptr) == NVMTL_NATIVE_ERR_INVALID);
        nvmtl_phx_handshake hsd;
        CHECK(nvmtl_phx_parse_hello(out, &hsd) == NVMTL_NATIVE_ERR_INVALID);
        const uint64_t out2[4] = { base | PHXN_HELLO_F_SURFSHARE | PHXN_HELLO_F_LIVEDIAG, 36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out2, hs_ptr) == NVMTL_NATIVE_OK);
        CHECK(hs.hello_flags == (PHXN_HELLO_F_SURFSHARE | PHXN_HELLO_F_LIVEDIAG));
        const uint64_t out3[4] = { base | PHXN_HELLO_F_VCN, 36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out3, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
        const uint64_t out4[4] = { base | PHXN_HELLO_F_VCN_GPUVMB, 36ull, 64ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out4, hs_ptr) == NVMTL_NATIVE_ERR_UNSUPPORTED);
    }
    /* max_ibs / vmid / overflow. */
    {
        const uint64_t out[4] = { good0, 36ull, 63ull, 8ull };
        CHECK(nvmtl_phx_parse_hello(out, hs_ptr) == NVMTL_NATIVE_ERR_INVALID);
        const uint64_t out2[4] = { good0, 36ull, 64ull, 7ull };
        CHECK(nvmtl_phx_parse_hello(out2, hs_ptr) == NVMTL_NATIVE_ERR_INVALID);
        const uint64_t out3[4] = { good0, 36ull, 64ull, (1ull << 32) | 8ull };
        CHECK(nvmtl_phx_parse_hello(out3, hs_ptr) == NVMTL_NATIVE_ERR_OVERFLOW);
    }
    /* NULL arguments. */
    CHECK(nvmtl_phx_parse_hello(NULL, hs_ptr) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_parse_hello(NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_verify_handshake(NULL) == NVMTL_NATIVE_ERR_INVALID);

    /* Direct handshake validation matrix. */
    nvmtl_phx_handshake h;
    memset(&h, 0, sizeof(h));
    h.abi_version = 1u; h.abi_minor = 12u; h.kext_build = 36u; h.max_ibs = 64u; h.vmid = 8u;
    h.hello_flags = PHXN_HELLO_F_SURFSHARE;
    CHECK(nvmtl_phx_verify_handshake(&h) == NVMTL_NATIVE_OK);
    h.hello_flags |= PHXN_HELLO_F_VCN;
    CHECK(nvmtl_phx_verify_handshake(&h) == NVMTL_NATIVE_ERR_UNSUPPORTED);
    h.hello_flags = PHXN_HELLO_F_SURFSHARE;
    h.kext_build = 37u;
    CHECK(nvmtl_phx_verify_handshake(&h) == NVMTL_NATIVE_ERR_UNSUPPORTED);
}

/* =================================================================================================================
 * Test 3: GPUVM VA placement validator
 * ================================================================================================================= */

static void test_va_validator(void)
{
    const uint64_t lo_first = 0x10000ull;
    const uint64_t lo_last = NVMTL_NATIVE_VA_LOW_LIMIT - 1ull;
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 4096ull, 4096ull, lo_first, lo_last) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 65536ull, 0ull, lo_first, lo_last) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_phx_validate_gpu_va(0x20000ull, 4096ull, 65536ull, lo_first, lo_last) == NVMTL_NATIVE_OK);

    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 0ull, 4096ull, lo_first, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 4097ull, 4096ull, lo_first, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, NVMTL_NATIVE_MAX_BO_BYTES + 4096ull, 4096ull, lo_first, lo_last) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 4096ull, 2048ull, lo_first, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 4096ull, 12288ull, lo_first, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 4096ull, (4ull << 20), lo_first, lo_last) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x11000ull, 4096ull, 8192ull, lo_first, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0ull, 4096ull, 4096ull, lo_first, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(1ull << 47, 4096ull, 4096ull, lo_first, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x8000ull, 4096ull, 4096ull, lo_first, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(lo_last + 4096ull, 4096ull, 4096ull, lo_first, lo_last) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(lo_last - 4095ull, 8192ull, 4096ull, lo_first, lo_last) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 4096ull, 4096ull, 0ull, lo_last) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_validate_gpu_va(0x10000ull, 4096ull, 4096ull, 0x20000ull, lo_first) ==
          NVMTL_NATIVE_ERR_INVALID);

    /* High canonical 48-bit window. */
    const uint64_t hi_first = NVMTL_NATIVE_VA_HIGH_BASE;
    CHECK(nvmtl_phx_validate_gpu_va(hi_first, 4096ull, 4096ull, hi_first, UINT64_MAX) == NVMTL_NATIVE_OK);
    /* Single-page range ending at UINT64_MAX would wrap the inclusive end: overflow. */
    CHECK(nvmtl_phx_validate_gpu_va(0xFFFFFFFFFFFFF000ull, 4096ull, 4096ull, lo_first, UINT64_MAX) ==
          NVMTL_NATIVE_ERR_OVERFLOW);
}

/* =================================================================================================================
 * Test 4: transport lifecycle, live ABI verification, system IOKit opt-in guard
 * ================================================================================================================= */

static void test_transport_create_and_verify(void)
{
    fake_kext k;
    fake_init(&k);
    nvmtl_phx_transport_config cfg;
    nvmtl_phx_transport_config_init(&cfg, fake_iokit_ops(&k));
    CHECK(cfg.allow_system_iokit == 0);
    CHECK(cfg.cu_count == NVMTL_NATIVE_GFX1103_CU_COUNT && cfg.cu_count == 12u);
    CHECK(cfg.supports_wave64 == 1u);

    nvmtl_phx_transport *tr = NULL;
    CHECK(nvmtl_phx_transport_create(NULL, &tr) == NVMTL_NATIVE_ERR_INVALID && tr == NULL);
    CHECK(nvmtl_phx_transport_create(&cfg, NULL) == NVMTL_NATIVE_ERR_INVALID);
    {
        nvmtl_phx_transport_config bad = cfg;
        bad.iokit.map_memory = NULL;
        CHECK(nvmtl_phx_transport_create(&bad, &tr) == NVMTL_NATIVE_ERR_INVALID && tr == NULL);
        bad = cfg;
        bad.iokit.call_method = NULL;
        CHECK(nvmtl_phx_transport_create(&bad, &tr) == NVMTL_NATIVE_ERR_INVALID && tr == NULL);
        bad = cfg;
        bad.iokit.monotonic_time_ns = NULL;
        CHECK(nvmtl_phx_transport_create(&bad, &tr) == NVMTL_NATIVE_ERR_INVALID && tr == NULL);
        CHECK(k.open_attempts == 0);
    }

    /* The macOS system IOKit table is fail-closed unless BOTH globally enabled and allow_system_iokit is set. */
    CHECK(nvmtl_phx_iokit_ops_is_system(nvmtl_phx_iokit_ops_system()) == 1);
    CHECK(nvmtl_phx_iokit_ops_is_system(&cfg.iokit) == 0);
    CHECK(nvmtl_phx_iokit_ops_is_system(NULL) == 0);
    CHECK(nvmtl_phx_iokit_system_is_enabled() == 0);
    {
        nvmtl_phx_transport_config syscfg;
        nvmtl_phx_transport_config_init(&syscfg, *nvmtl_phx_iokit_ops_system());
        CHECK(nvmtl_phx_transport_create(&syscfg, &tr) == NVMTL_NATIVE_ERR_UNSUPPORTED && tr == NULL);
        syscfg.allow_system_iokit = 1;
        CHECK(nvmtl_phx_transport_create(&syscfg, &tr) == NVMTL_NATIVE_ERR_UNSUPPORTED && tr == NULL);
    }

    nvmtl_native_status st = create_with_fake(&k, &tr);
    CHECK(st == NVMTL_NATIVE_OK && tr != NULL);
    if (!tr) {
        fake_cleanup(&k);
        return;
    }
    CHECK(k.open_attempts == 1 && k.open_count == 1 && k.conn_open == 1);
    CHECK(k.hello_done == 1);
    CHECK(k.last_hello_flags == (uint64_t)(PHXN_HELLO_F_MINOR | PHXN_HELLO_F_SURFSHARE));
    CHECK(k.ctx_live_count == 2u && k.ctx_live[1] == 1u && k.ctx_live[2] == 1u);
    CHECK(k.calls_by_selector[PHXN_SEL_HELLO] == 1u);
    CHECK(k.calls_by_selector[PHXN_SEL_QUERYINFO] == 1u);
    CHECK(k.calls_by_selector[PHXN_SEL_CTX] == 2u);
    CHECK(k.shape_errors == 0u && k.bad_selector_calls == 0u);
    CHECK(k.bo_create_calls == 0u && k.map_memory_calls == 0u);

    nvmtl_phx_transport_stats stats;
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.iokit_calls_ok == 4u && stats.iokit_calls_err == 0u);
    CHECK(stats.abi_mismatch_rejects == 0u && stats.quarantine_trips == 0u);
    CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
    CHECK(nvmtl_phx_transport_is_quarantined(NULL) == 0);

    nvmtl_phx_abi_report rep;
    memset(&rep, 0, sizeof(rep));
    CHECK(nvmtl_phx_transport_verify_abi(tr, &rep) == NVMTL_NATIVE_OK);
    CHECK(rep.expected_abi_version == 1u && rep.expected_abi_minor == 12u && rep.expected_kext_build == 36u);
    CHECK(rep.expected_max_ibs == 64u && rep.expected_vmid == 8u);
    CHECK(rep.observed_abi_version == 1u && rep.observed_abi_minor == 12u && rep.observed_kext_build == 36u);
    CHECK(rep.observed_max_ibs == 64u && rep.observed_vmid == 8u);
    CHECK(rep.selector_table_ok == 1u && rep.struct_layouts_ok == 1u && rep.handshake_ok == 1u);
    CHECK(rep.surfshare_granted == 1u);
    CHECK(rep.abi_fingerprint != 0ull);
    nvmtl_phx_abi_report rep2;
    CHECK(nvmtl_phx_transport_verify_abi(tr, &rep2) == NVMTL_NATIVE_OK);
    CHECK(rep2.abi_fingerprint == rep.abi_fingerprint);
    CHECK(nvmtl_phx_transport_verify_abi(tr, NULL) == NVMTL_NATIVE_OK);

    nvmtl_phxbringup_transport_desc desc;
    memset(&desc, 0xAA, sizeof(desc));
    CHECK(nvmtl_phx_transport_desc(tr, &desc) == NVMTL_NATIVE_OK);
    CHECK(desc.uc_type == NVMTL_PHX_UC_TYPE && desc.abi_version == 1u && desc.abi_minor == 12u);
    CHECK(desc.kext_build == 36u && desc.vmid == 8u);
    CHECK(desc.cu_count == 12u && desc.supports_wave32 == 1u && desc.supports_wave64 == 1u);
    CHECK(desc.max_ib_dwords == 4096u && desc.max_bos == 4096u && desc.fence_slots == 16u);
    CHECK(desc.ring_size_dwords == 4096u && desc.max_doorbell_slots == 16u);
    CHECK(desc.vram_bytes == (4ull << 30) && desc.vram_visible_bytes == (4032ull << 20));
    CHECK(desc.gtt_bytes == (2ull << 30) && desc.wired_budget_bytes == (2ull << 30));
    CHECK(desc.va_low_first == 0x10000ull && desc.va_low_last == 0x7FFFFFFFFFFFull);
    CHECK(desc.va_high_first == NVMTL_NATIVE_VA_HIGH_BASE && desc.va_high_last == UINT64_MAX);
    CHECK(desc.ops.bo_alloc == NULL && desc.ops.submit_ib == NULL && desc.ops.ctx == NULL);
    CHECK(nvmtl_phx_transport_desc(tr, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_transport_desc(NULL, &desc) == NVMTL_NATIVE_ERR_INVALID);

    nvmtl_phxn_info info;
    memset(&info, 0xAA, sizeof(info));
    CHECK(nvmtl_phx_transport_query_info(tr, &info) == NVMTL_NATIVE_OK);
    CHECK(info.abi_version == 1u && info.kext_build == 36u && info.max_ibs == 64u && info.vmid == 8u);
    CHECK(info.reserved[2] == 12u);
    CHECK(info.va_low_first == 0x10000ull && info.va_low_last == 0x7FFFFFFFFFFFull);
    CHECK(info.gtt_cap == (2ull << 30) && info.max_bos == 4096u && info.fence_slots == 16u);
    CHECK(nvmtl_phx_transport_query_info(tr, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_transport_query_info(NULL, &info) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(k.calls_by_selector[PHXN_SEL_QUERYINFO] == 2u);

    nvmtl_native_transport_ops ops = nvmtl_phx_transport_ops(tr);
    CHECK(ops.bo_alloc != NULL && ops.bo_free != NULL && ops.bo_import_iosurface != NULL);
    CHECK(ops.submit_ib != NULL && ops.query_fence != NULL && ops.wait_fence != NULL);
    CHECK(ops.query_device_caps != NULL && ops.reset_or_quarantine != NULL);
    CHECK(ops.ctx == tr);
    nvmtl_native_transport_ops null_ops = nvmtl_phx_transport_ops(NULL);
    CHECK(null_ops.bo_alloc == NULL && null_ops.ctx == NULL);

    nvmtl_phx_transport_get_stats(tr, NULL);
    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1 && k.close_errors == 0 && k.conn_open == 0);
    CHECK(k.ctx_free_calls == 2u && k.ctx_at_close == 0u);
    CHECK(k.live_bos_at_close == 0u && k.live_maps_at_close == 0u);
    nvmtl_phx_transport_destroy(NULL);
    nvmtl_phx_transport_get_stats(NULL, &stats);
    CHECK(stats.iokit_calls_ok == 0u && stats.quarantine_trips == 0u);
    fake_cleanup(&k);
}

/* =================================================================================================================
 * Test 5: transport create failure matrix (fail-closed ABI / kext drift)
 * ================================================================================================================= */

static void check_create_rejects(fake_kext *k, nvmtl_native_status want, uint32_t want_ctx_at_close)
{
    nvmtl_phx_transport *tr = NULL;
    nvmtl_native_status st = create_with_fake(k, &tr);
    CHECK(st == want);
    CHECK(tr == NULL);
    CHECK(k->close_count == 1 && k->close_errors == 0 && k->conn_open == 0);
    CHECK(k->ctx_at_close == want_ctx_at_close && k->ctx_live_count == 0u);
    CHECK(k->live_bos_at_close == 0u && k->live_maps_at_close == 0u);
    CHECK(k->shape_errors == 0u && k->bad_selector_calls == 0u);
    fake_cleanup(k);
}

static void test_create_failure_matrix(void)
{
    fake_kext k;

    /* Build must be exactly 36 (host startup contract). */
    fake_init(&k); k.kext_build = 37u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);
    fake_init(&k); k.kext_build = 35u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);

    /* ABI minor must be 12. */
    fake_init(&k); k.abi_minor = 11u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);

    /* HELLO identity fields. */
    fake_init(&k); k.hello_max_ibs = 63u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_INVALID, 0u);
    fake_init(&k); k.hello_vmid = 7u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_INVALID, 0u);

    /* Unsolicited / malformed capability grants. */
    fake_init(&k); k.hello_caps = 0ull; k.hello_force_caps = PHXN_HELLO_F_LIVEDIAG;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_INVALID, 0u);
    fake_init(&k); k.hello_force_caps = PHXN_HELLO_F_VCN;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);
    fake_init(&k); k.hello_force_caps = (1u << 13);
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);

    /* QUERYINFO shape/identity drift. */
    fake_init(&k); k.queryinfo_short = 1;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_TRANSPORT, 0u);
    fake_init(&k); k.queryinfo_build = 37u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);
    fake_init(&k); k.queryinfo_minor = 11u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);
    fake_init(&k); k.queryinfo_vmid = 7u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);
    fake_init(&k); k.queryinfo_max_ibs = 63u;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);
    fake_init(&k); k.queryinfo_force_flags = (1u << 30);
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);

    /* Misaligned kernel VA window cannot anchor deterministic BO placement. */
    fake_init(&k); k.va_low_first = 0x10001ull;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_INVALID, 0u);

    /* open_service failures: connection never established, so no close_service. */
    fake_init(&k); k.fail_open_rc = NVMTL_PHX_IO_NO_DEVICE;
    {
        nvmtl_phx_transport *tr = NULL;
        CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_ERR_DEVICE_LOST && tr == NULL);
        CHECK(k.open_attempts == 1 && k.open_count == 0 && k.close_count == 0);
        fake_cleanup(&k);
    }
    fake_init(&k); k.fail_open_rc = NVMTL_PHX_IO_UNSUPPORTED;
    {
        nvmtl_phx_transport *tr = NULL;
        CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_ERR_UNSUPPORTED && tr == NULL);
        CHECK(k.open_attempts == 1 && k.open_count == 0 && k.close_count == 0);
        fake_cleanup(&k);
    }

    /* HELLO / QUERYINFO method errors. */
    fake_init(&k); k.fail_hello_rc = NVMTL_PHX_IO_UNSUPPORTED;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_UNSUPPORTED, 0u);
    fake_init(&k); k.fail_hello_rc = NVMTL_PHX_IO_NOT_READY;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_DEVICE_LOST, 0u);
    fake_init(&k); k.fail_queryinfo_rc = NVMTL_PHX_IO_NO_MEMORY;
    check_create_rejects(&k, NVMTL_NATIVE_ERR_NOMEM, 0u);

    /* CTX alloc failure on first allocation. */
    fake_init(&k); k.fail_ctx_on_alloc = 1u;
    {
        nvmtl_phx_transport *tr = NULL;
        CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_ERR_BUSY && tr == NULL);
        CHECK(k.ctx_alloc_calls == 1u && k.ctx_free_calls == 0u && k.ctx_live_count == 0u);
        CHECK(k.close_count == 1 && k.ctx_at_close == 0u);
        fake_cleanup(&k);
    }
    /* CTX alloc failure on second allocation must free the first context before closing. */
    fake_init(&k); k.fail_ctx_on_alloc = 2u;
    {
        nvmtl_phx_transport *tr = NULL;
        CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_ERR_BUSY && tr == NULL);
        CHECK(k.ctx_alloc_calls == 2u && k.ctx_free_calls == 1u && k.ctx_live_count == 0u);
        CHECK(k.close_count == 1 && k.ctx_at_close == 0u);
        fake_cleanup(&k);
    }
}

/* =================================================================================================================
 * Test 6: BO alloc / free validation, rollback and IOReturn fault mapping
 * ================================================================================================================= */

static void test_bo_alloc_free(void)
{
    fake_kext k;
    fake_init(&k);
    nvmtl_phx_transport *tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (!tr) { fake_cleanup(&k); return; }
    nvmtl_native_transport_ops ops = nvmtl_phx_transport_ops(tr);

    uint32_t h = 0;
    uint64_t va = 0;
    void *cpu = (void *)0x1;
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, NULL, &va, &cpu) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &h, NULL, &cpu) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &h, &va, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, 0, 4096, 0, &h, &va, &cpu) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, NVMTL_NATIVE_MAX_BO_BYTES + 4096ull, 4096, 0, &h, &va, &cpu) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, 4096, 2048, 0, &h, &va, &cpu) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, 4096, 12288, 0, &h, &va, &cpu) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, 4096, (2ull << 20) + 4096ull, 0, &h, &va, &cpu) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_IOSURFACE, &h, &va, &cpu) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 1u << 20, &h, &va, &cpu) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_alloc(NULL, 4096, 4096, 0, &h, &va, &cpu) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(k.bo_create_calls == 0u && k.live_bos == 0u);

    /* Plain GTT BO (no CPU mapping requested). */
    h = 0; va = 0; cpu = (void *)0x1;
    CHECK(ops.bo_alloc(ops.ctx, 4096, 0, 0, &h, &va, &cpu) == NVMTL_NATIVE_OK);
    CHECK(h == 1u && va == 0x10000ull && cpu == NULL);
    CHECK(k.live_bos == 1u && k.live_maps == 1u && k.map_memory_calls == 0u);
    CHECK(k.bos[1].size == 4096ull && k.bos[1].domains == PHX_AMDGPU_GEM_DOMAIN_GTT);
    CHECK(k.bos[1].domain_flags == 0ull && k.bos[1].shared == 0);
    {
        const fake_map *m = fake_find_map_for_bo(&k, 1u);
        CHECK(m != NULL);
        if (m) {
            CHECK(m->va == 0x10000ull && m->size == 4096ull);
            CHECK(m->flags == (PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE |
                               PHX_AMDGPU_VM_PAGE_EXECUTABLE));
        }
    }

    /* CPU-mapped VRAM BO with 64 KiB alignment. */
    uint32_t h2 = 0;
    uint64_t va2 = 0;
    void *cpu2 = NULL;
    CHECK(ops.bo_alloc(ops.ctx, 8192, 65536, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM, &h2, &va2, &cpu2) ==
          NVMTL_NATIVE_OK);
    CHECK(h2 == 2u && va2 == 0x20000ull && cpu2 != NULL);
    CHECK(k.map_memory_calls == 1u && k.bos[2].host_mem == cpu2 && k.bos[2].host_bytes == 65536ull);
    CHECK(k.bos[2].domains == (uint64_t)(PHX_AMDGPU_GEM_DOMAIN_GTT | PHX_AMDGPU_GEM_DOMAIN_VRAM));
    CHECK(k.bos[2].domain_flags == (uint64_t)PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED);
    if (cpu2) {
        memset(cpu2, 0x5A, 8192);
        CHECK(((const uint8_t *)k.bos[2].host_mem)[0] == 0x5Au);
        CHECK(((const uint8_t *)k.bos[2].host_mem)[8191] == 0x5Au);
    }

    /* Free: unmap -> GEMVA UNMAP -> BOFREE. */
    CHECK(ops.bo_free(ops.ctx, h2) == NVMTL_NATIVE_OK);
    CHECK(k.unmap_memory_calls == 1u && k.bos[2].host_mem == NULL);
    CHECK(k.gemva_unmap_calls == 1u && k.bo_free_calls == 1u);
    CHECK(k.live_bos == 1u && k.live_maps == 1u);
    CHECK(k.bo_free_on_shared_calls == 0u && k.exec_on_shared_calls == 0u);
    /* Double free / invalid handles fail closed without touching IOKit. */
    CHECK(ops.bo_free(ops.ctx, h2) == NVMTL_NATIVE_ERR_STALE);
    CHECK(ops.bo_free(ops.ctx, 0u) == NVMTL_NATIVE_ERR_STALE);
    CHECK(ops.bo_free(ops.ctx, 999u) == NVMTL_NATIVE_ERR_STALE);
    CHECK(ops.bo_free(NULL, h) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(k.bo_free_calls == 1u);

    nvmtl_phx_transport_stats stats;
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.bo_alloc_calls == 2u && stats.bo_free_calls == 1u);
    CHECK(stats.iokit_calls_err == 0u && stats.quarantine_trips == 0u);

    CHECK(ops.bo_free(ops.ctx, h) == NVMTL_NATIVE_OK);
    CHECK(k.live_bos == 0u && k.live_maps == 0u);
    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1 && k.live_bos_at_close == 0u && k.ctx_at_close == 0u);
    fake_cleanup(&k);

    /* ---- BOCREATE method error mapping ---- */
    {
        static const struct { int rc; nvmtl_native_status want; int fatal; } cases[] = {
            { NVMTL_PHX_IO_NO_MEMORY,          NVMTL_NATIVE_ERR_NOMEM,       0 },
            { NVMTL_PHX_IO_BAD_ARGUMENT,       NVMTL_NATIVE_ERR_INVALID,     0 },
            { NVMTL_PHX_KR_RESOURCE_SHORTAGE,  NVMTL_NATIVE_ERR_BUSY,        0 },
            { NVMTL_PHX_KR_INVALID_ARGUMENT,   NVMTL_NATIVE_ERR_INVALID,     0 },
            { NVMTL_PHX_IO_UNSUPPORTED,        NVMTL_NATIVE_ERR_UNSUPPORTED, 0 },
            { NVMTL_PHX_KR_NOT_SUPPORTED,      NVMTL_NATIVE_ERR_UNSUPPORTED, 0 },
            { NVMTL_PHX_IO_NOT_FOUND,          NVMTL_NATIVE_ERR_STALE,       0 },
            { NVMTL_PHX_IO_TIMEOUT,            NVMTL_NATIVE_ERR_TIMEOUT,     0 },
            { NVMTL_PHX_IO_NOT_READY,          NVMTL_NATIVE_ERR_DEVICE_LOST, 1 },
            { NVMTL_PHX_KR_ABORTED,            NVMTL_NATIVE_ERR_DEVICE_LOST, 1 },
            { NVMTL_PHX_IO_ABORTED,            NVMTL_NATIVE_ERR_DEVICE_LOST, 1 },
            { NVMTL_PHX_IO_NO_DEVICE,          NVMTL_NATIVE_ERR_DEVICE_LOST, 1 },
            { NVMTL_PHX_IO_NOT_OPEN,           NVMTL_NATIVE_ERR_DEVICE_LOST, 1 },
            { NVMTL_PHX_IO_ERROR,              NVMTL_NATIVE_ERR_DEVICE_LOST, 1 },
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            fake_init(&k);
            tr = NULL;
            CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
            if (!tr) { fake_cleanup(&k); continue; }
            ops = nvmtl_phx_transport_ops(tr);
            k.fail_bo_create_rc = cases[i].rc;
            uint32_t bh = 0;
            uint64_t bva = 0;
            void *bcpu = NULL;
            CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &bh, &bva, &bcpu) == cases[i].want);
            CHECK(bh == 0u && bva == 0ull && bcpu == NULL);
            CHECK(k.live_bos == 0u);
            CHECK(nvmtl_phx_transport_is_quarantined(tr) == (cases[i].fatal ? 1 : 0));
            nvmtl_phx_transport_get_stats(tr, &stats);
            CHECK(stats.iokit_calls_err == 1u);
            CHECK(stats.quarantine_trips == (cases[i].fatal ? 1ull : 0ull));
            if (cases[i].fatal) {
                /* No subsequent BO call may reach the quarantined kernel client. */
                uint64_t calls_before = k.total_calls;
                k.fail_bo_create_rc = 0;
                CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &bh, &bva, &bcpu) == NVMTL_NATIVE_ERR_DEVICE_LOST);
                CHECK(k.total_calls == calls_before);
                nvmtl_phx_transport_get_stats(tr, &stats);
                CHECK(stats.post_quarantine_rejects == 1u);
            }
            nvmtl_phx_transport_destroy(tr);
            CHECK(k.close_count == 1);
            fake_cleanup(&k);
        }
    }

    /* ---- Corrupt BOCREATE replies must roll back the kernel handle ---- */
    for (int bad = 1; bad <= 3; bad++) {
        fake_init(&k);
        tr = NULL;
        CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
        if (!tr) { fake_cleanup(&k); continue; }
        ops = nvmtl_phx_transport_ops(tr);
        k.bo_create_bad_size = bad;
        uint32_t bh = 0;
        uint64_t bva = 0;
        void *bcpu = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &bh, &bva, &bcpu) == NVMTL_NATIVE_ERR_TRANSPORT);
        CHECK(bh == 0u && bva == 0ull && bcpu == NULL);
        CHECK(k.bo_free_calls == 1u && k.live_bos == 0u && k.live_maps == 0u);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1 && k.live_bos_at_close == 0u);
        fake_cleanup(&k);
    }

    /* Zero handle from kernel: rejected without rollback (nothing allocated in the fake). */
    fake_init(&k);
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        k.bo_create_zero_handle = 1;
        uint32_t bh = 0;
        uint64_t bva = 0;
        void *bcpu = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &bh, &bva, &bcpu) == NVMTL_NATIVE_ERR_TRANSPORT);
        CHECK(k.bo_free_calls == 0u && k.live_bos == 0u);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);

    /* Duplicate handle (kernel echoes a live handle): fail closed and roll back. */
    fake_init(&k);
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        uint32_t h1 = 0;
        uint64_t va1 = 0;
        void *c1 = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &h1, &va1, &c1) == NVMTL_NATIVE_OK && h1 == 1u);
        k.bo_create_force_handle = 1u;
        uint32_t hd = 0;
        uint64_t vad = 0;
        void *cd = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &hd, &vad, &cd) == NVMTL_NATIVE_ERR_TRANSPORT);
        CHECK(hd == 0u && vad == 0ull && cd == NULL);
        CHECK(k.bo_free_calls == 1u && k.live_bos == 0u);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);

    /* Map-memory failure and short-mapping rejection roll back cleanly. */
    fake_init(&k);
    k.fail_map_rc = NVMTL_PHX_IO_NO_MEMORY;
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        uint32_t bh = 0;
        uint64_t bva = 0;
        void *bcpu = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &bh, &bva, &bcpu) ==
              NVMTL_NATIVE_ERR_NOMEM);
        CHECK(bh == 0u && bcpu == NULL);
        CHECK(k.unmap_memory_calls == 0u && k.live_bos == 0u && k.bo_free_calls == 1u);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);

    fake_init(&k);
    k.map_short = 1;
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        uint32_t bh = 0;
        uint64_t bva = 0;
        void *bcpu = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &bh, &bva, &bcpu) ==
              NVMTL_NATIVE_ERR_TRANSPORT);
        CHECK(bh == 0u && bcpu == NULL);
        CHECK(k.unmap_memory_calls == 1u && k.map_memory_errors == 0u);
        CHECK(k.live_bos == 0u && k.bos[1].host_mem == NULL && k.bo_free_calls == 1u);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);

    /* GEMVA MAP failure: rollback unmaps host memory and frees the BO. */
    fake_init(&k);
    k.fail_gemva_map_rc = NVMTL_PHX_IO_NO_RESOURCES;
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        uint32_t bh = 0;
        uint64_t bva = 0;
        void *bcpu = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &bh, &bva, &bcpu) ==
              NVMTL_NATIVE_ERR_BUSY);
        CHECK(bh == 0u && bcpu == NULL);
        CHECK(k.unmap_memory_calls == 1u && k.live_bos == 0u && k.live_maps == 0u);
        CHECK(k.bo_free_calls == 1u && k.bos[1].host_mem == NULL);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);

    fake_init(&k);
    k.fail_gemva_map_rc = NVMTL_PHX_IO_NOT_READY;
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        uint32_t bh = 0;
        uint64_t bva = 0;
        void *bcpu = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &bh, &bva, &bcpu) ==
              NVMTL_NATIVE_ERR_DEVICE_LOST);
        CHECK(k.unmap_memory_calls == 1u && k.live_bos == 0u && k.bo_free_calls == 1u);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 1);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);

    /* VA window exhaustion: second BO cannot fit -> NOMEM, kernel handle rolled back. */
    fake_init(&k);
    k.va_low_last = 0x20000ull;
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        uint32_t h1 = 0;
        uint64_t va1 = 0;
        void *c1 = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &h1, &va1, &c1) == NVMTL_NATIVE_OK && va1 == 0x10000ull);
        uint32_t h2 = 0;
        uint64_t va2 = 0;
        void *c2 = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0, &h2, &va2, &c2) == NVMTL_NATIVE_ERR_NOMEM);
        CHECK(h2 == 0u && va2 == 0ull);
        CHECK(k.live_bos == 1u && k.bo_free_calls == 1u);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1 && k.live_bos_at_close == 0u);
    }
    fake_cleanup(&k);
}

/* =================================================================================================================
 * Test 7: IOSurface (selector 23) import / release + in-band status mapping
 * ================================================================================================================= */

static const uint64_t kSurfCookie = 0x1122334455667788ull;
static const uint64_t kSurfLength = 16384ull;

static void test_iosurface_import(void)
{
    fake_kext k;
    fake_init(&k);
    fake_reg_surface(&k, 77u, kSurfCookie, kSurfLength);
    nvmtl_phx_transport *tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (!tr) { fake_cleanup(&k); return; }
    nvmtl_native_transport_ops ops = nvmtl_phx_transport_ops(tr);

    CHECK(nvmtl_phx_transport_register_surface_cookie(NULL, 77u, 0u, kSurfCookie) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 0u, 0u, kSurfCookie) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 1u, kSurfCookie) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, 0ull) == NVMTL_NATIVE_ERR_INVALID);

    uint32_t ih = 0;
    uint64_t iva = 0;
    CHECK(ops.bo_import_iosurface(NULL, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, NULL, &iva) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, NULL) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_import_iosurface(ops.ctx, 0u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, 0ull, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 2048u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_IOSURFACE,
                                  &ih, &iva) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, 0u, &ih, &iva) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE | (1u << 20),
                                  &ih, &iva) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(k.surf_import_calls == 0u);

    /* No registered cookie fail-closes without touching selector 23. */
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
          NVMTL_NATIVE_ERR_UNSUPPORTED);
    CHECK(ops.bo_import_iosurface(ops.ctx, 88u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
          NVMTL_NATIVE_ERR_UNSUPPORTED);
    CHECK(k.surf_import_calls == 0u);

    /* Wrong cookie is rejected by the kernel in-band (BadArgument) -> INVALID. */
    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, 0xBADBADBADBADull) == NVMTL_NATIVE_OK);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(k.surf_import_calls == 1u && k.live_bos == 0u && k.shared_live == 0u);

    /* Correct cookie succeeds with R|W (never EXEC) PTEs. */
    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, kSurfCookie) == NVMTL_NATIVE_OK);
    CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
          NVMTL_NATIVE_OK);
    CHECK(ih == 1u && iva == 0x10000ull);
    CHECK(k.shared_live == 1u && k.live_bos == 1u && k.live_maps == 1u && k.surf_import_calls == 2u);
    CHECK(k.exec_on_shared_calls == 0u);
    CHECK(k.bos[ih].share_flags == (uint32_t)(PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE));
    CHECK(k.bos[ih].surface_id == 77u && k.bos[ih].plane == 0u && k.bos[ih].cookie == kSurfCookie);
    {
        const fake_map *sm = fake_find_map_for_bo(&k, ih);
        CHECK(sm != NULL);
        if (sm) {
            CHECK(sm->va == iva && sm->size == kSurfLength);
            CHECK(sm->flags == (PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE));
            CHECK((sm->flags & PHX_AMDGPU_VM_PAGE_EXECUTABLE) == 0u);
        }
    }

    /* A shared IOSurface BO may receive a fence write but must never be accepted as an executable IB source. */
    uint32_t nh = 0;
    uint64_t nva = 0;
    void *ncpu = NULL;
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &nh, &nva, &ncpu) == NVMTL_NATIVE_OK);
    uint64_t sid = 0;
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, iva, 16u, nva, 1ull, &sid) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, nva, 16u, iva, 1ull, &sid) == NVMTL_NATIVE_OK);
    CHECK(sid == 1ull && k.submit_count == 1u);

    /* Freeing an imported BO goes through selector-23 RELEASE, not BOFREE. */
    CHECK(ops.bo_free(ops.ctx, ih) == NVMTL_NATIVE_OK);
    CHECK(k.surf_release_calls == 1u && k.shared_live == 0u && k.live_bos == 1u);
    CHECK(k.bo_free_on_shared_calls == 0u && k.bo_free_calls == 0u);
    nvmtl_phx_transport_stats stats;
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.iosurface_import_calls == 2u && stats.bo_shared_releases == 1u);
    CHECK(stats.iokit_calls_err == 0u && stats.quarantine_trips == 0u);

    CHECK(ops.bo_free(ops.ctx, nh) == NVMTL_NATIVE_OK);
    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1 && k.live_bos_at_close == 0u && k.live_maps_at_close == 0u);
    fake_cleanup(&k);

    /* ---- SURFSHARE capability not granted by HELLO ---- */
    fake_init(&k);
    k.hello_caps = 0ull;
    fake_reg_surface(&k, 77u, kSurfCookie, kSurfLength);
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        nvmtl_phx_abi_report rep;
        CHECK(nvmtl_phx_transport_verify_abi(tr, &rep) == NVMTL_NATIVE_OK);
        CHECK(rep.surfshare_granted == 0u && rep.handshake_ok == 1u);
        CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, kSurfCookie) == NVMTL_NATIVE_OK);
        ops = nvmtl_phx_transport_ops(tr);
        ih = 0; iva = 0;
        CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
              NVMTL_NATIVE_ERR_UNSUPPORTED);
        CHECK(k.surf_import_calls == 0u && k.live_bos == 0u);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);

    /* ---- In-band phx::Status mapping matrix for IMPORT ---- */
    {
        static const struct { uint32_t phx_status; nvmtl_native_status want; int fatal; } cases[] = {
            { NVMTL_PHX_STATUS_NO_MEMORY,    NVMTL_NATIVE_ERR_NOMEM,       0 },
            { NVMTL_PHX_STATUS_NO_RESOURCES, NVMTL_NATIVE_ERR_NOMEM,       0 },
            { NVMTL_PHX_STATUS_BAD_ARGUMENT, NVMTL_NATIVE_ERR_INVALID,     0 },
            { NVMTL_PHX_STATUS_NOT_FOUND,    NVMTL_NATIVE_ERR_STALE,       0 },
            { NVMTL_PHX_STATUS_STALE_HANDLE, NVMTL_NATIVE_ERR_STALE,       0 },
            { NVMTL_PHX_STATUS_BUSY,         NVMTL_NATIVE_ERR_BUSY,        0 },
            { NVMTL_PHX_STATUS_UNSUPPORTED,  NVMTL_NATIVE_ERR_UNSUPPORTED, 0 },
            { NVMTL_PHX_STATUS_TIMEOUT,      NVMTL_NATIVE_ERR_TIMEOUT,     0 },
            { NVMTL_PHX_STATUS_FAULTED,      NVMTL_NATIVE_ERR_DEVICE_LOST, 1 },
            { NVMTL_PHX_STATUS_NOT_READY,    NVMTL_NATIVE_ERR_DEVICE_LOST, 1 },
            { 99u,                           NVMTL_NATIVE_ERR_TRANSPORT,   0 },
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            fake_init(&k);
            k.surf_import_force_status = cases[i].phx_status;
            fake_reg_surface(&k, 77u, kSurfCookie, kSurfLength);
            tr = NULL;
            CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
            if (!tr) { fake_cleanup(&k); continue; }
            CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, kSurfCookie) == NVMTL_NATIVE_OK);
            ops = nvmtl_phx_transport_ops(tr);
            ih = 0; iva = 0;
            CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
                  cases[i].want);
            CHECK(ih == 0u && iva == 0ull && k.live_bos == 0u && k.shared_live == 0u);
            CHECK(nvmtl_phx_transport_is_quarantined(tr) == (cases[i].fatal ? 1 : 0));
            nvmtl_phx_transport_get_stats(tr, &stats);
            CHECK(stats.quarantine_trips == (cases[i].fatal ? 1ull : 0ull));
            nvmtl_phx_transport_destroy(tr);
            CHECK(k.close_count == 1);
            fake_cleanup(&k);
        }
    }

    /* ---- Kernel returns bad length / offset: rollback via selector 23 RELEASE ---- */
    for (int which = 1; which <= 3; which++) {
        fake_init(&k);
        fake_reg_surface(&k, 77u, kSurfCookie, kSurfLength);
        if (which == 1) k.surf_import_bad_length = 1;
        else if (which == 2) k.surf_import_bad_length = 2;
        else k.surf_import_bad_offset = 1;
        tr = NULL;
        CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
        if (!tr) { fake_cleanup(&k); continue; }
        CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, kSurfCookie) == NVMTL_NATIVE_OK);
        ops = nvmtl_phx_transport_ops(tr);
        ih = 0; iva = 0;
        CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
              NVMTL_NATIVE_ERR_TRANSPORT);
        CHECK(ih == 0u && iva == 0ull);
        CHECK(k.surf_release_calls == 1u && k.shared_live == 0u && k.live_bos == 0u && k.live_maps == 0u);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1 && k.live_bos_at_close == 0u);
        fake_cleanup(&k);
    }

    /* ---- Selector-23 method-level IOReturn errors ---- */
    fake_init(&k);
    k.fail_surf_rc = NVMTL_PHX_IO_ABORTED;
    fake_reg_surface(&k, 77u, kSurfCookie, kSurfLength);
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, kSurfCookie) == NVMTL_NATIVE_OK);
        ops = nvmtl_phx_transport_ops(tr);
        ih = 0; iva = 0;
        CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
              NVMTL_NATIVE_ERR_DEVICE_LOST);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 1);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);

    fake_init(&k);
    k.fail_surf_rc = NVMTL_PHX_IO_BAD_ARGUMENT;
    fake_reg_surface(&k, 77u, kSurfCookie, kSurfLength);
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, kSurfCookie) == NVMTL_NATIVE_OK);
        ops = nvmtl_phx_transport_ops(tr);
        ih = 0; iva = 0;
        CHECK(ops.bo_import_iosurface(ops.ctx, 77u, kSurfLength, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &ih, &iva) ==
              NVMTL_NATIVE_ERR_INVALID);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);
}

/* =================================================================================================================
 * Test 8: SUBMIT / fence query / fence wait + transient vs fatal errors + quarantine
 * ================================================================================================================= */

static void test_submit_and_fences(void)
{
    fake_kext k;
    fake_init(&k);
    nvmtl_phx_transport *tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (!tr) { fake_cleanup(&k); return; }
    nvmtl_native_transport_ops ops = nvmtl_phx_transport_ops(tr);

    uint32_t ib_h = 0, mf_h = 0, uf_h = 0;
    uint64_t ib_va = 0, mf_va = 0, uf_va = 0;
    void *ib_cpu = NULL, *mf_cpu = NULL, *uf_cpu = (void *)0x1;
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &ib_h, &ib_va, &ib_cpu) ==
          NVMTL_NATIVE_OK && ib_h == 1u);
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &mf_h, &mf_va, &mf_cpu) ==
          NVMTL_NATIVE_OK && mf_h == 2u);
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0u, &uf_h, &uf_va, &uf_cpu) == NVMTL_NATIVE_OK && uf_h == 3u);
    CHECK(ib_cpu != NULL && mf_cpu != NULL && uf_cpu == NULL);
    CHECK(((ib_va & 7ull) == 0ull) && ((mf_va & 7ull) == 0ull) && ((uf_va & 7ull) == 0ull));
    if (!ib_cpu || !mf_cpu) { nvmtl_phx_transport_destroy(tr); fake_cleanup(&k); return; }

    uint64_t sid = 0;
    CHECK(ops.submit_ib(NULL, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, mf_va, 1ull, &sid) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, mf_va, 1ull, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, (nvmtl_native_queue_kind)2, ib_va, 16u, mf_va, 1ull, &sid) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 0u, mf_va, 1ull, &sid) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 4097u, mf_va, 1ull, &sid) ==
          NVMTL_NATIVE_ERR_OVERFLOW);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, mf_va, 0ull, &sid) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va + 2ull, 16u, mf_va, 1ull, &sid) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, 0x99990000ull, 16u, mf_va, 1ull, &sid) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va + 4096ull - 8ull, 16u, mf_va, 1ull, &sid) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, mf_va + 4ull, 1ull, &sid) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, 0x99990000ull, 1ull, &sid) ==
          NVMTL_NATIVE_ERR_INVALID);
    CHECK(k.submit_count == 0u && k.emitted == 0ull);

    /* Valid GFX and Compute submissions route to their queue contexts and ip_type. */
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, mf_va, 1ull, &sid) == NVMTL_NATIVE_OK);
    CHECK(sid == 1ull && k.emitted == 1ull && k.submit_count == 1u);
    {
        const fake_submit *s = fake_last_submit(&k);
        CHECK(s != NULL);
        if (s) {
            CHECK(s->ticket == 1ull && s->ip_type == PHX_AMDGPU_HW_IP_GFX && s->ctx_id == 1u);
            CHECK(s->ib_va == ib_va && s->ib_bytes == 64u && s->num_ibs == 1u);
        }
    }
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_COMPUTE, ib_va, 32u, uf_va, 2ull, &sid) == NVMTL_NATIVE_OK);
    CHECK(sid == 2ull && k.emitted == 2ull && k.submit_count == 2u);
    {
        const fake_submit *s = fake_last_submit(&k);
        CHECK(s != NULL);
        if (s) {
            CHECK(s->ticket == 2ull && s->ip_type == PHX_AMDGPU_HW_IP_COMPUTE && s->ctx_id == 2u);
            CHECK(s->ib_va == ib_va && s->ib_bytes == 128u);
        }
    }
    CHECK(k.shape_errors == 0u);

    /* ---- Mapped fence BO: atomic acquire load of the 64-bit EOP slot ---- */
    __atomic_store_n((uint64_t *)mf_cpu, 0ull, __ATOMIC_RELEASE);
    uint64_t completed = 0xDEADull;
    CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, &completed) == NVMTL_NATIVE_OK);
    CHECK(completed == 0ull);
    __atomic_store_n((uint64_t *)mf_cpu, 1ull, __ATOMIC_RELEASE);
    CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, &completed) == NVMTL_NATIVE_OK && completed == 1ull);
    __atomic_store_n((uint64_t *)mf_cpu, 2ull, __ATOMIC_RELEASE);
    CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, &completed) == NVMTL_NATIVE_OK && completed == 2ull);
    CHECK(ops.query_fence(NULL, NVMTL_NATIVE_QUEUE_GFX, mf_va, &completed) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va + 4ull, &completed) == NVMTL_NATIVE_ERR_INVALID);

    /* Already-retired mapped fence returns immediately without sleeping. */
    {
        uint64_t sleeps_before = k.sleep_calls;
        CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, 2ull, 5000000ull) == NVMTL_NATIVE_OK);
        CHECK(k.sleep_calls == sleeps_before);
    }
    /* Never-progress mapped fence times out against the monotonic deadline. */
    {
        uint64_t sleeps_before = k.sleep_calls;
        uint64_t now_before = k.now_ns;
        CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, 5ull, 100ull * 1000ull * 1000ull) ==
              NVMTL_NATIVE_ERR_TIMEOUT);
        CHECK(k.sleep_calls > sleeps_before);
        CHECK(k.now_ns - now_before >= 100ull * 1000ull * 1000ull);
    }
    /* Forward progress during the bounded sleep succeeds. */
    {
        k.auto_fence_ptr = (uint64_t *)mf_cpu;
        k.auto_fence_seq = 9ull;
        k.auto_retire_at_ns = k.now_ns + 5ull;
        CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, 9ull, 500ull * 1000ull * 1000ull) ==
              NVMTL_NATIVE_OK);
        CHECK(__atomic_load_n((const uint64_t *)mf_cpu, __ATOMIC_ACQUIRE) == 9ull);
        CHECK(k.auto_fence_ptr == NULL);
    }
    /* Stale all-ones erased fence memory must not read as reached for a small target (wrap safety). */
    {
        __atomic_store_n((uint64_t *)mf_cpu, UINT64_MAX, __ATOMIC_RELEASE);
        CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, &completed) == NVMTL_NATIVE_OK);
        CHECK(completed == UINT64_MAX);
        uint64_t now_before = k.now_ns;
        CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, 3ull, 20ull * 1000ull * 1000ull) ==
              NVMTL_NATIVE_ERR_TIMEOUT);
        CHECK(k.now_ns - now_before >= 20ull * 1000ull * 1000ull);
    }
    CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va, 0ull, 1000ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, mf_va + 4ull, 1ull, 1000ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(ops.wait_fence(NULL, NVMTL_NATIVE_QUEUE_GFX, mf_va, 1ull, 1000ull) == NVMTL_NATIVE_ERR_INVALID);

    /* ---- Unmapped fence BO: WAITSEQ ticket fallback (cmdsched-style ring fence) ---- */
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, uf_va, 3ull, &sid) == NVMTL_NATIVE_OK &&
          sid == 3ull);
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, uf_va, 4ull, &sid) == NVMTL_NATIVE_OK &&
          sid == 4ull);
    k.retired = 0ull;
    completed = 0xDEADull;
    CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, uf_va, &completed) == NVMTL_NATIVE_OK);
    CHECK(completed == 0ull);

    k.retired = 3ull;
    CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, uf_va, &completed) == NVMTL_NATIVE_OK);
    CHECK(completed == 3ull);
    {
        uint64_t sleeps_before = k.sleep_calls;
        CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, uf_va, 3ull, 100ull * 1000ull * 1000ull) ==
              NVMTL_NATIVE_OK);
        CHECK(k.sleep_calls == sleeps_before);
    }
    /* Target 4 waits via a bounded WAITSEQ slice and completes when the kernel retires the ticket. */
    {
        k.auto_retire = 1;
        k.auto_retire_at_ns = k.now_ns + 1ull;
        CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, uf_va, 4ull, 1000ull * 1000ull * 1000ull) ==
              NVMTL_NATIVE_OK);
        CHECK(k.waitseq_nonzero_calls >= 1u);
        CHECK(k.waitseq_max_timeout > 0ull && k.waitseq_max_timeout <= PHXN_WAIT_CAP_NS);
        k.auto_retire = 0;
    }
    /* Never-progress unmapped fence: bounded polling, TIMEOUT at the deadline, no spin storm. */
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, ib_va, 16u, uf_va, 5ull, &sid) == NVMTL_NATIVE_OK &&
          sid == 5ull);
    k.retired = 4ull;
    {
        uint64_t wc_before = k.waitseq_calls;
        uint64_t now_before = k.now_ns;
        CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, uf_va, 5ull, 120ull * 1000ull * 1000ull) ==
              NVMTL_NATIVE_ERR_TIMEOUT);
        uint64_t delta = k.waitseq_calls - wc_before;
        CHECK(delta > 0ull && delta <= 10ull);
        CHECK(k.now_ns - now_before >= 120ull * 1000ull * 1000ull);
    }
    /* Unknown target / no ticket on unmapped fence fails closed without a WAITSEQ call. */
    {
        uint64_t wc_before = k.waitseq_calls;
        CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, uf_va, 999ull, 1000ull) == NVMTL_NATIVE_ERR_INVALID);
        CHECK(k.waitseq_calls == wc_before);
    }
    CHECK(k.shape_errors == 0u && k.bad_selector_calls == 0u);

    nvmtl_phx_transport_stats stats;
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.gfx_submits == 4u && stats.compute_submits == 1u);
    CHECK(stats.fence_waits == 8u);
    CHECK(stats.fence_timeouts == 3u);
    CHECK(stats.quarantine_trips == 0u && stats.abi_mismatch_rejects == 0u);
    CHECK(stats.iokit_calls_err == 0u);

    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1 && k.live_bos_at_close == 0u && k.live_maps_at_close == 0u && k.ctx_at_close == 0u);
    fake_cleanup(&k);

    /* ---- SUBMIT error mapping: transient BUSY vs fatal quarantine ---- */
    {
        fake_init(&k);
        tr = NULL;
        CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
        if (tr) {
            ops = nvmtl_phx_transport_ops(tr);
            uint32_t bh = 0, fh = 0;
            uint64_t bva = 0, fva = 0;
            void *bcpu = NULL, *fcpu = NULL;
            CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &bh, &bva, &bcpu) ==
                  NVMTL_NATIVE_OK);
            CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0u, &fh, &fva, &fcpu) == NVMTL_NATIVE_OK);
            CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, fva, &completed) == NVMTL_NATIVE_OK &&
                  completed == 0ull); /* untouched queue reports zero */

            k.fail_submit_rc = NVMTL_PHX_KR_RESOURCE_SHORTAGE;
            CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, bva, 16u, fva, 1ull, &sid) == NVMTL_NATIVE_ERR_BUSY);
            CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
            k.fail_submit_rc = NVMTL_PHX_IO_BUSY;
            CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, bva, 16u, fva, 1ull, &sid) == NVMTL_NATIVE_ERR_BUSY);
            CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
            k.fail_submit_rc = NVMTL_PHX_IO_NOT_FOUND;
            CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, bva, 16u, fva, 1ull, &sid) == NVMTL_NATIVE_ERR_STALE);
            CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
            k.fail_submit_rc = 0;
            CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, bva, 16u, fva, 1ull, &sid) == NVMTL_NATIVE_OK &&
                  sid == 1ull);
            nvmtl_phx_transport_get_stats(tr, &stats);
            CHECK(stats.iokit_calls_err == 3u && stats.quarantine_trips == 0u && stats.gfx_submits == 1u);
            nvmtl_phx_transport_destroy(tr);
            CHECK(k.close_count == 1 && k.live_bos_at_close == 0u);
        }
        fake_cleanup(&k);
    }
    {
        static const int fatal_rcs[] = { NVMTL_PHX_KR_ABORTED, NVMTL_PHX_IO_NOT_READY, NVMTL_PHX_IO_ABORTED };
        for (size_t i = 0; i < sizeof(fatal_rcs) / sizeof(fatal_rcs[0]); i++) {
            fake_init(&k);
            tr = NULL;
            CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
            if (!tr) { fake_cleanup(&k); continue; }
            ops = nvmtl_phx_transport_ops(tr);
            uint32_t bh = 0, fh = 0;
            uint64_t bva = 0, fva = 0;
            void *bcpu = NULL, *fcpu = NULL;
            CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &bh, &bva, &bcpu) ==
                  NVMTL_NATIVE_OK);
            CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0u, &fh, &fva, &fcpu) == NVMTL_NATIVE_OK);
            k.fail_submit_rc = fatal_rcs[i];
            CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, bva, 16u, fva, 1ull, &sid) ==
                  NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(nvmtl_phx_transport_is_quarantined(tr) == 1);
            nvmtl_phx_transport_get_stats(tr, &stats);
            CHECK(stats.quarantine_trips == 1u);
            uint64_t calls_before = k.total_calls;
            uint64_t pqr_before = stats.post_quarantine_rejects;
            uint64_t bo_free_before = k.bo_free_calls;

            k.fail_submit_rc = 0;
            uint32_t oh = 77u;
            uint64_t ova = 77ull;
            void *ocpu = &k;
            nvmtl_native_device_caps caps;
            CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0u, &oh, &ova, &ocpu) == NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(ops.bo_import_iosurface(ops.ctx, 77u, 16384ull, 4096u, NVMTL_NATIVE_BO_IOSURFACE, &oh, &ova) ==
                  NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, bva, 16u, fva, 1ull, &sid) ==
                  NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(ops.query_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, fva, &completed) ==
                  NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(ops.wait_fence(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, fva, 1ull, 1000ull) ==
                  NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(ops.query_device_caps(ops.ctx, &caps) == NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(ops.bo_free(ops.ctx, bh) == NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(ops.wait_fence(NULL, NVMTL_NATIVE_QUEUE_GFX, fva, 1ull, 1ull) == NVMTL_NATIVE_ERR_INVALID);
            nvmtl_phxn_info qinfo;
            CHECK(nvmtl_phx_transport_query_info(tr, &qinfo) == NVMTL_NATIVE_ERR_DEVICE_LOST);

            CHECK(k.total_calls == calls_before);       /* zero IOKit method calls after quarantine */
            CHECK(k.bo_free_calls == bo_free_before);   /* no kernel BOFREE on the quarantined client */
            nvmtl_phx_transport_get_stats(tr, &stats);
            CHECK(stats.post_quarantine_rejects == pqr_before + 8u);

            nvmtl_phx_transport_destroy(tr);
            CHECK(k.close_count == 1 && k.close_errors == 0);
            CHECK(k.total_calls == calls_before); /* destroy only closes the connection */
            CHECK(k.ctx_at_close == 2u);          /* kernel client torn down on close, adapter skipped frees */
            fake_cleanup(&k);
        }
    }
    /* Kernel returns zero ticket sequence: ABI rejection, not quarantined. */
    fake_init(&k);
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        uint32_t bh = 0, fh = 0;
        uint64_t bva = 0, fva = 0;
        void *bcpu = NULL, *fcpu = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, NVMTL_NATIVE_BO_CPU_MAPPED, &bh, &bva, &bcpu) == NVMTL_NATIVE_OK);
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0u, &fh, &fva, &fcpu) == NVMTL_NATIVE_OK);
        k.submit_zero_seq = 1;
        CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, bva, 16u, fva, 1ull, &sid) ==
              NVMTL_NATIVE_ERR_TRANSPORT);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 0);
        nvmtl_phx_transport_get_stats(tr, &stats);
        CHECK(stats.abi_mismatch_rejects == 1u && stats.gfx_submits == 0u);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1 && k.live_bos_at_close == 0u);
    }
    fake_cleanup(&k);

    /* Explicit reset_or_quarantine latches without any IOKit method call. */
    fake_init(&k);
    tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (tr) {
        ops = nvmtl_phx_transport_ops(tr);
        uint64_t calls_before = k.total_calls;
        CHECK(ops.reset_or_quarantine(ops.ctx, NVMTL_NATIVE_QUEUE_COMPUTE, NVMTL_NATIVE_FAULT_REASON_HANG_STAGE2) ==
              NVMTL_NATIVE_OK);
        CHECK(nvmtl_phx_transport_is_quarantined(tr) == 1);
        nvmtl_phx_transport_get_stats(tr, &stats);
        CHECK(stats.quarantine_trips == 1u && stats.iokit_calls_ok == 4u);
        CHECK(k.total_calls == calls_before);
        uint32_t ah = 0;
        uint64_t ava = 0;
        void *acpu = NULL;
        CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0u, &ah, &ava, &acpu) == NVMTL_NATIVE_ERR_DEVICE_LOST);
        CHECK(k.total_calls == calls_before);
        nvmtl_phx_transport_get_stats(tr, &stats);
        CHECK(stats.post_quarantine_rejects == 1u);
        CHECK(ops.reset_or_quarantine(NULL, NVMTL_NATIVE_QUEUE_GFX, 0u) == NVMTL_NATIVE_ERR_INVALID);
        nvmtl_phx_transport_destroy(tr);
        CHECK(k.close_count == 1);
    }
    fake_cleanup(&k);
}

/* =================================================================================================================
 * Test 9: end-to-end nvmtl_native_device + nvmtl_native_cmdsched over the direct transport
 * ================================================================================================================= */

typedef struct {
    uint32_t count;
    nvmtl_native_queue_kind queue[16];
    uint64_t seq[16];
    nvmtl_native_status status[16];
} submit_log;

static void record_submit_cb(void *user_ctx, nvmtl_native_queue_kind queue_kind, uint64_t submit_seq,
                             nvmtl_native_status status)
{
    submit_log *log = (submit_log *)user_ctx;
    if (!log || log->count >= 16u) return;
    log->queue[log->count] = queue_kind;
    log->seq[log->count] = submit_seq;
    log->status[log->count] = status;
    log->count++;
}

static void test_device_cmdsched_roundtrip(void)
{
    fake_kext k;
    fake_init(&k);
    fake_reg_surface(&k, 77u, kSurfCookie, kSurfLength);
    nvmtl_phx_transport *tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (!tr) { fake_cleanup(&k); return; }

    nvmtl_native_device_config dcfg;
    nvmtl_native_device_config_init(&dcfg, nvmtl_phx_transport_ops(tr));
    nvmtl_native_device *dev = NULL;
    CHECK(nvmtl_native_device_create(&dcfg, &dev) == NVMTL_NATIVE_OK && dev != NULL);
    if (!dev) { nvmtl_phx_transport_destroy(tr); fake_cleanup(&k); return; }

    nvmtl_native_device_caps caps;
    CHECK(nvmtl_native_device_query_caps(dev, &caps) == NVMTL_NATIVE_OK);
    CHECK(caps.gfx_ip_major == 11u && caps.gfx_ip_minor == 0u && caps.gfx_ip_rev == 3u);
    CHECK(caps.cu_count == 12u && caps.supports_wave32 == 1u && caps.supports_wave64 == 1u);
    CHECK(caps.max_ib_dwords == 4096u && caps.max_ib_dwords <= NVMTL_NATIVE_MAX_IB_DWORDS_CAP);
    CHECK(caps.max_ibs_per_submit == 64u && caps.max_fence_slots == 16u && caps.max_bos == 4096u);
    CHECK(caps.page_size_bytes == 4096u && caps.ring_alignment_bytes == 256u);
    CHECK(caps.tiled_alignment_bytes == 65536u);
    CHECK(caps.vram_bytes == (4ull << 30) && caps.vram_visible_bytes == (4032ull << 20));
    CHECK(caps.gtt_bytes == (2ull << 30) && caps.wired_budget_bytes == (2ull << 30));
    CHECK(caps.va_low_first == 0x10000ull && caps.va_low_last == 0x7FFFFFFFFFFFull);

    nvmtl_native_cmdsched_config scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.device = dev;
    scfg.ring_slot_count = 4u;
    scfg.max_ib_dwords = 1024u;
    scfg.max_pinned_bos = 8u;
    scfg.retire_depth = 8u;
    scfg.hang_timeout_threshold = 2u;
    scfg.default_timeout_ns = 200ull * 1000ull * 1000ull;
    nvmtl_native_cmdsched *sched = NULL;
    CHECK(nvmtl_native_cmdsched_create(&scfg, &sched) == NVMTL_NATIVE_OK && sched != NULL);
    if (!sched) {
        nvmtl_native_device_destroy(dev);
        nvmtl_phx_transport_destroy(tr);
        fake_cleanup(&k);
        return;
    }

    /* Scheduler allocated per queue: one RING-only unmapped fence BO + one CPU_MAPPED|RING slab BO. */
    CHECK(k.bo_create_calls == 4u && k.live_bos == 4u && k.live_maps == 4u && k.map_memory_calls == 2u);
    CHECK(k.shape_errors == 0u && k.bad_selector_calls == 0u);

    nvmtl_native_queue_info gfx, comp;
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gfx) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_COMPUTE, &comp) == NVMTL_NATIVE_OK);
    CHECK(gfx.fence_va != 0ull && gfx.ring_va != 0ull && comp.fence_va != 0ull && comp.ring_va != 0ull);
    CHECK(gfx.fence_va != gfx.ring_va && comp.fence_va != comp.ring_va && gfx.fence_va != comp.fence_va);
    CHECK((gfx.ring_va & 255ull) == 0ull && (comp.ring_va & 255ull) == 0ull);
    {
        nvmtl_native_bo_info bi;
        CHECK(nvmtl_native_device_bo_get(dev, gfx.fence_bo_handle, &bi) == NVMTL_NATIVE_OK);
        CHECK(bi.cpu_ptr == NULL && bi.flags == NVMTL_NATIVE_BO_RING);
        CHECK(nvmtl_native_device_bo_get(dev, gfx.ring_bo_handle, &bi) == NVMTL_NATIVE_OK);
        CHECK(bi.cpu_ptr != NULL && bi.flags == (NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_RING));
    }

    /* Device-level data BO + IOSurface import. */
    uint64_t data_handle = 0ull;
    nvmtl_native_bo_info data_info;
    memset(&data_info, 0, sizeof(data_info));
    CHECK(nvmtl_native_device_bo_alloc(dev, 8192ull, 4096ull, NVMTL_NATIVE_BO_CPU_MAPPED, &data_handle, &data_info) ==
          NVMTL_NATIVE_OK);
    CHECK(data_handle != 0ull && data_info.cpu_ptr != NULL && data_info.transport_handle == 5u);
    CHECK(data_info.size == 8192ull && data_info.gpu_va != 0ull);

    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 77u, 0u, kSurfCookie) == NVMTL_NATIVE_OK);
    uint64_t io_handle = 0ull;
    nvmtl_native_bo_info io_info;
    memset(&io_info, 0, sizeof(io_info));
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 77u, kSurfLength, 4096ull, 0u, &io_handle, &io_info) ==
          NVMTL_NATIVE_OK);
    CHECK(io_handle != 0ull && io_info.surface_id == 77u && io_info.cpu_ptr == NULL);
    CHECK(io_info.transport_handle == 6u && io_info.gpu_va != data_info.gpu_va);
    CHECK(k.shared_live == 1u && k.live_bos == 6u && k.live_maps == 6u);

    /* GFX submit seq 1: references both a normal CPU-mapped BO and the imported shared BO. */
    uint32_t ib[8];
    const uint32_t ib_dw = fill_nop_ib(ib, 1u, 0x11110000u);
    uint64_t refs[2] = { data_handle, io_handle };
    submit_log log;
    memset(&log, 0, sizeof(log));
    nvmtl_native_submit_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib;
    sd.ib_dwords = ib_dw;
    sd.bo_handles = refs;
    sd.n_bo_handles = 2u;
    sd.callback = record_submit_cb;
    sd.user_ctx = &log;
    uint64_t seq = 0ull;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 1ull && k.submit_count == 1u && k.emitted == 1ull);
    const fake_submit *fs = fake_last_submit(&k);
    CHECK(fs != NULL);
    if (fs) {
        CHECK(fs->ticket == 1ull && fs->ip_type == PHX_AMDGPU_HW_IP_GFX && fs->ctx_id == 1u);
        CHECK(fs->ib_va == gfx.ring_va && fs->ib_bytes == (ib_dw + NVMTL_NATIVE_EOP_FENCE_DWORDS) * 4u);
    }
    const uint64_t gfx_ticket = 1ull;

    /* Compute submit seq 1. */
    uint32_t cib[8];
    const uint32_t cib_dw = fill_nop_ib(cib, 2u, 0x22220000u);
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
    sd.ib = cib;
    sd.ib_dwords = cib_dw;
    sd.callback = record_submit_cb;
    sd.user_ctx = &log;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 1ull && k.submit_count == 2u && k.emitted == 2ull);
    fs = fake_last_submit(&k);
    CHECK(fs != NULL);
    if (fs) {
        CHECK(fs->ticket == 2ull && fs->ip_type == PHX_AMDGPU_HW_IP_COMPUTE && fs->ctx_id == 2u);
        CHECK(fs->ib_va == comp.ring_va && fs->ib_bytes == (cib_dw + NVMTL_NATIVE_EOP_FENCE_DWORDS) * 4u);
    }

    nvmtl_phx_transport_stats stats;
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.gfx_submits == 1u && stats.compute_submits == 1u);

    /* Poll before kernel retirement: zero-timeout WAITSEQ probe per queue, nothing retires. */
    nvmtl_native_poll_result pr;
    memset(&pr, 0, sizeof(pr));
    uint64_t wc_before = k.waitseq_calls;
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == 0ull && pr.compute_completed_seq == 0ull);
    CHECK(pr.gfx_retired == 0u && pr.compute_retired == 0u && pr.callbacks_invoked == 0u);
    CHECK(k.waitseq_calls == wc_before + 2u);
    CHECK(log.count == 0u);

    /* Retire GFX ticket: poll completes GFX only. */
    k.retired = gfx_ticket;
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == 1ull && pr.gfx_retired == 1u && pr.callbacks_invoked == 1u);
    CHECK(pr.compute_completed_seq == 0ull && pr.compute_retired == 0u);
    CHECK(log.count == 1u && log.queue[0] == NVMTL_NATIVE_QUEUE_GFX && log.seq[0] == 1ull);
    CHECK(log.status[0] == NVMTL_NATIVE_OK);

    /* Wait Compute seq 1: kernel retires during the bounded WAITSEQ slice. */
    k.auto_retire = 1;
    k.auto_retire_at_ns = k.now_ns + 1ull;
    CHECK(nvmtl_native_cmdsched_wait_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull, 1000ull * 1000ull * 1000ull) ==
          NVMTL_NATIVE_OK);
    CHECK(log.count == 2u && log.queue[1] == NVMTL_NATIVE_QUEUE_COMPUTE && log.seq[1] == 1ull);
    CHECK(log.status[1] == NVMTL_NATIVE_OK);
    CHECK(k.waitseq_nonzero_calls >= 1u && k.waitseq_max_timeout <= PHXN_WAIT_CAP_NS);
    k.auto_retire = 0;

    /* Release the imported shared BO through the device layer -> selector-23 RELEASE. */
    CHECK(nvmtl_native_device_bo_unref(dev, io_handle) == NVMTL_NATIVE_OK);
    CHECK(k.shared_live == 0u && k.surf_release_calls == 1u && k.bo_free_on_shared_calls == 0u);

    nvmtl_native_cmdsched_destroy(sched);
    CHECK(k.live_bos == 1u); /* only the data BO remains */
    nvmtl_native_device_destroy(dev);
    CHECK(k.live_bos == 0u && k.live_maps == 0u);

    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.bo_alloc_calls == 5u);
    CHECK(stats.bo_free_calls == 6u);
    CHECK(stats.iosurface_import_calls == 1u && stats.bo_shared_releases == 1u);
    CHECK(stats.gfx_submits == 1u && stats.compute_submits == 1u);
    CHECK(stats.fence_waits >= 1u && stats.fence_timeouts == 0u);
    CHECK(stats.quarantine_trips == 0u && stats.abi_mismatch_rejects == 0u && stats.iokit_calls_err == 0u);

    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1 && k.close_errors == 0);
    CHECK(k.live_bos_at_close == 0u && k.live_maps_at_close == 0u && k.ctx_at_close == 0u);
    CHECK(k.ctx_free_calls == 2u);
    CHECK(k.shape_errors == 0u && k.bad_selector_calls == 0u);
    CHECK(k.exec_on_shared_calls == 0u && k.bo_free_on_shared_calls == 0u);
    fake_cleanup(&k);
}

/* =================================================================================================================
 * Test 10: scheduler hang timeout -> device quarantine -> transport latches shut
 * ================================================================================================================= */

static void test_cmdsched_hang_quarantine(void)
{
    fake_kext k;
    fake_init(&k);
    nvmtl_phx_transport *tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (!tr) { fake_cleanup(&k); return; }

    nvmtl_native_device_config dcfg;
    nvmtl_native_device_config_init(&dcfg, nvmtl_phx_transport_ops(tr));
    nvmtl_native_device *dev = NULL;
    CHECK(nvmtl_native_device_create(&dcfg, &dev) == NVMTL_NATIVE_OK && dev != NULL);
    if (!dev) { nvmtl_phx_transport_destroy(tr); fake_cleanup(&k); return; }

    nvmtl_native_cmdsched_config scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.device = dev;
    scfg.ring_slot_count = 4u;
    scfg.max_ib_dwords = 1024u;
    scfg.max_pinned_bos = 8u;
    scfg.retire_depth = 8u;
    scfg.hang_timeout_threshold = 1u;
    scfg.default_timeout_ns = 20ull * 1000ull * 1000ull;
    nvmtl_native_cmdsched *sched = NULL;
    CHECK(nvmtl_native_cmdsched_create(&scfg, &sched) == NVMTL_NATIVE_OK && sched != NULL);
    if (!sched) {
        nvmtl_native_device_destroy(dev);
        nvmtl_phx_transport_destroy(tr);
        fake_cleanup(&k);
        return;
    }

    uint32_t ib[8];
    const uint32_t ib_dw = fill_nop_ib(ib, 1u, 0x55550000u);
    nvmtl_native_submit_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib;
    sd.ib_dwords = ib_dw;
    uint64_t seq = 0ull;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK && seq == 1ull);

    /* The kernel never retires the ticket; threshold 1 latches scheduler + device + transport quarantine. */
    CHECK(nvmtl_native_cmdsched_wait_seq(sched, NVMTL_NATIVE_QUEUE_GFX, 1ull, 20ull * 1000ull * 1000ull) ==
          NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(nvmtl_native_cmdsched_is_quarantined(sched) == 1);
    CHECK(nvmtl_native_device_is_quarantined(dev) == 1);
    CHECK(nvmtl_phx_transport_is_quarantined(tr) == 1);

    nvmtl_native_hang_diag diag;
    memset(&diag, 0, sizeof(diag));
    CHECK(nvmtl_native_cmdsched_get_hang_diag(sched, &diag) == 1);
    CHECK(diag.queue_kind == NVMTL_NATIVE_QUEUE_GFX);
    CHECK(diag.failure_reason == NVMTL_NATIVE_HANG_REASON_WAIT_TIMEOUT);
    CHECK(diag.failure_status == NVMTL_NATIVE_ERR_TIMEOUT);
    CHECK(diag.wait_target_seq == 1ull && diag.timeout_threshold == 1u && diag.consecutive_timeouts == 1u);
    CHECK(diag.stuck_submit_seq == 1ull && diag.stuck_ib_dwords == ib_dw + NVMTL_NATIVE_EOP_FENCE_DWORDS);
    CHECK(diag.failure_reason_text[0] != '\0');

    nvmtl_phx_transport_stats stats;
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.quarantine_trips == 1u);

    /* Direct transport ops after quarantine must fail closed without any further IOKit method call. */
    nvmtl_native_transport_ops ops = nvmtl_phx_transport_ops(tr);
    uint64_t calls_before = k.total_calls;
    uint32_t oh = 0;
    uint64_t ova = 0;
    void *ocpu = NULL;
    CHECK(ops.bo_alloc(ops.ctx, 4096, 4096, 0u, &oh, &ova, &ocpu) == NVMTL_NATIVE_ERR_DEVICE_LOST);
    uint64_t sid = 0;
    CHECK(ops.submit_ib(ops.ctx, NVMTL_NATIVE_QUEUE_GFX, 0x10000ull, 16u, 0x20000ull, 1ull, &sid) ==
          NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(k.total_calls == calls_before);

    /* Scheduler/device teardown cannot issue transport method calls while quarantined either. */
    nvmtl_native_cmdsched_destroy(sched);
    nvmtl_native_device_destroy(dev);
    CHECK(k.total_calls == calls_before);
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.post_quarantine_rejects >= 2u);

    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1 && k.close_errors == 0);
    CHECK(k.total_calls == calls_before);
    /* The adapter deliberately skipped BO/ctx frees after quarantine; IOServiceClose tears them down. */
    CHECK(k.ctx_at_close == 2u && k.live_bos_at_close == 4u);
    fake_cleanup(&k);
}

/* =================================================================================================================
 * Test 11: end-to-end nvmtl_native_core_runtime over the direct transport
 * ================================================================================================================= */

typedef struct {
    uint32_t count;
    nvmtl_native_queue_kind queue[16];
    uint64_t seq[16];
    nvmtl_native_core_runtime_status status[16];
} core_cb_log;

static void record_core_cb(void *user_ctx, nvmtl_native_queue_kind queue_kind, uint64_t submit_seq,
                           nvmtl_native_core_runtime_status status)
{
    core_cb_log *log = (core_cb_log *)user_ctx;
    if (!log || log->count >= 16u) return;
    log->queue[log->count] = queue_kind;
    log->seq[log->count] = submit_seq;
    log->status[log->count] = status;
    log->count++;
}

static void test_core_runtime_roundtrip(void)
{
    fake_kext k;
    fake_init(&k);
    nvmtl_phx_transport *tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (!tr) { fake_cleanup(&k); return; }

    nvmtl_native_core_runtime_config rcfg;
    nvmtl_native_core_runtime_config_init(&rcfg, nvmtl_phx_transport_ops(tr));
    rcfg.ring_slot_count = 4u;
    rcfg.max_ib_dwords = 1024u;
    rcfg.max_pinned_bos = 8u;
    rcfg.retire_depth = 8u;
    rcfg.hang_timeout_threshold = 2u;
    rcfg.default_timeout_ns = 200ull * 1000ull * 1000ull;
    nvmtl_native_core_runtime *rt = NULL;
    CHECK(nvmtl_native_core_runtime_create(&rcfg, &rt) == NVMTL_CORE_RT_OK && rt != NULL);
    if (!rt) { nvmtl_phx_transport_destroy(tr); fake_cleanup(&k); return; }

    /* cmdsched (4 BOs, 2 maps) + sync timeline page BO (1 BO, 1 map). */
    CHECK(k.bo_create_calls == 5u && k.map_memory_calls == 3u && k.live_bos == 5u && k.live_maps == 5u);

    nvmtl_native_device_caps caps;
    CHECK(nvmtl_native_core_runtime_query_caps(rt, &caps) == NVMTL_CORE_RT_OK);
    CHECK(caps.cu_count == 12u && caps.supports_wave32 == 1u && caps.max_ib_dwords == 4096u);
    CHECK(nvmtl_native_core_runtime_is_quarantined(rt) == 0);

    /* Heap backing BO + sub-allocation bound into a recorded command buffer. */
    uint64_t heap_h = 0ull;
    nvmtl_native_core_heap_info hinfo;
    memset(&hinfo, 0, sizeof(hinfo));
    CHECK(nvmtl_native_core_runtime_create_heap(rt, 65536ull, 4096ull, NVMTL_NATIVE_BO_CPU_MAPPED,
                                                NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_GFX,
                                                &heap_h, &hinfo) == NVMTL_CORE_RT_OK);
    CHECK(heap_h != 0ull && hinfo.total_bytes == 65536ull && hinfo.base_va != 0ull);
    CHECK(k.bo_create_calls == 6u && k.live_bos == 6u);

    nvmtl_native_core_heap_alloc alloc;
    memset(&alloc, 0, sizeof(alloc));
    CHECK(nvmtl_native_core_runtime_alloc_from_heap(rt, heap_h, 1024ull, 256ull,
                                                    NVMTL_HEAP_HAZARD_TRACKED, &alloc) == NVMTL_CORE_RT_OK);
    CHECK(alloc.info.live == 1 && alloc.alloc_id >= 1u);
    CHECK(alloc.info.va >= hinfo.base_va && alloc.info.va + 2048ull <= hinfo.base_va + 65536ull);

    nvmtl_native_core_cmdbuf *cb = NULL;
    CHECK(nvmtl_native_core_cmdbuf_begin(rt, NVMTL_NATIVE_QUEUE_GFX, &cb) == NVMTL_CORE_RT_OK && cb != NULL);
    if (!cb) {
        nvmtl_native_core_runtime_destroy(rt);
        nvmtl_phx_transport_destroy(tr);
        fake_cleanup(&k);
        return;
    }
    uint32_t pm4[8];
    const uint32_t pm4_dw = fill_nop_ib(pm4, 2u, 0x33330000u);
    CHECK(nvmtl_native_core_cmdbuf_encode_use_heap_alloc(cb, heap_h, alloc.alloc_id) == NVMTL_CORE_RT_OK);
    CHECK(nvmtl_native_core_cmdbuf_encode_emit_pm4_dwords(cb, pm4, pm4_dw) == NVMTL_CORE_RT_OK);
    CHECK(nvmtl_native_core_cmdbuf_end(cb) == NVMTL_CORE_RT_OK);
    CHECK(nvmtl_native_core_cmdbuf_ib_dwords(cb) == pm4_dw);

    core_cb_log clog;
    memset(&clog, 0, sizeof(clog));
    uint64_t seq = 0ull;
    CHECK(nvmtl_native_core_cmdbuf_commit(cb, record_core_cb, &clog, &seq) == NVMTL_CORE_RT_OK && seq == 1ull);
    CHECK(k.submit_count == 1u && k.emitted == 1ull);
    const fake_submit *fs = fake_last_submit(&k);
    CHECK(fs != NULL);
    if (fs) {
        CHECK(fs->ticket == 1ull && fs->ip_type == PHX_AMDGPU_HW_IP_GFX && fs->ctx_id == 1u);
        CHECK(fs->ib_bytes == (pm4_dw + NVMTL_NATIVE_EOP_FENCE_DWORDS) * 4u);
    }

    /* Free the heap allocation while the submission is in flight: parked in deferred retirement. */
    CHECK(nvmtl_native_core_runtime_free_to_heap(rt, heap_h, alloc.alloc_id) == NVMTL_CORE_RT_OK);
    nvmtl_heap_stats hst;
    CHECK(nvmtl_native_core_runtime_get_heap_stats(rt, heap_h, &hst) == NVMTL_CORE_RT_OK);
    CHECK(hst.deferred_bytes >= 1024ull && hst.deferred_count == 1u);

    nvmtl_native_core_poll_result cpr;
    memset(&cpr, 0, sizeof(cpr));
    CHECK(nvmtl_native_core_runtime_poll(rt, &cpr) == NVMTL_CORE_RT_OK);
    CHECK(cpr.sched_poll.gfx_completed_seq == 0ull && cpr.sched_poll.gfx_retired == 0u);
    CHECK(cpr.heap_entries_retired == 0u && clog.count == 0u);

    k.retired = 1ull;
    memset(&cpr, 0, sizeof(cpr));
    CHECK(nvmtl_native_core_runtime_poll(rt, &cpr) == NVMTL_CORE_RT_OK);
    CHECK(cpr.sched_poll.gfx_completed_seq == 1ull && cpr.sched_poll.gfx_retired == 1u);
    CHECK(cpr.heap_entries_retired == 1u);
    CHECK(clog.count == 1u && clog.queue[0] == NVMTL_NATIVE_QUEUE_GFX && clog.seq[0] == 1ull);
    CHECK(clog.status[0] == NVMTL_CORE_RT_OK);

    nvmtl_native_core_cmdbuf_destroy(cb);
    CHECK(nvmtl_native_core_runtime_destroy_heap(rt, heap_h) == NVMTL_CORE_RT_OK);
    nvmtl_native_core_runtime_destroy(rt);
    CHECK(k.live_bos == 0u && k.live_maps == 0u);

    nvmtl_phx_transport_stats stats;
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.bo_alloc_calls == 6u && stats.bo_free_calls == 6u);
    CHECK(stats.gfx_submits == 1u && stats.compute_submits == 0u);
    CHECK(stats.quarantine_trips == 0u && stats.iokit_calls_err == 0u);

    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1 && k.close_errors == 0);
    CHECK(k.live_bos_at_close == 0u && k.live_maps_at_close == 0u && k.ctx_at_close == 0u);
    CHECK(k.shape_errors == 0u && k.bad_selector_calls == 0u);
    fake_cleanup(&k);
}

static void test_core_runtime_quarantine(void)
{
    fake_kext k;
    fake_init(&k);
    nvmtl_phx_transport *tr = NULL;
    CHECK(create_with_fake(&k, &tr) == NVMTL_NATIVE_OK && tr != NULL);
    if (!tr) { fake_cleanup(&k); return; }

    nvmtl_native_core_runtime_config rcfg;
    nvmtl_native_core_runtime_config_init(&rcfg, nvmtl_phx_transport_ops(tr));
    rcfg.ring_slot_count = 4u;
    rcfg.max_ib_dwords = 1024u;
    rcfg.hang_timeout_threshold = 2u;
    rcfg.default_timeout_ns = 200ull * 1000ull * 1000ull;
    nvmtl_native_core_runtime *rt = NULL;
    CHECK(nvmtl_native_core_runtime_create(&rcfg, &rt) == NVMTL_CORE_RT_OK && rt != NULL);
    if (!rt) { nvmtl_phx_transport_destroy(tr); fake_cleanup(&k); return; }

    CHECK(nvmtl_native_core_runtime_quarantine(rt, NVMTL_NATIVE_QUEUE_COMPUTE,
                                               NVMTL_NATIVE_FAULT_REASON_HANG_STAGE2) == NVMTL_CORE_RT_OK);
    CHECK(nvmtl_native_core_runtime_is_quarantined(rt) == 1);
    CHECK(nvmtl_phx_transport_is_quarantined(tr) == 1);
    nvmtl_phx_transport_stats stats;
    nvmtl_phx_transport_get_stats(tr, &stats);
    CHECK(stats.quarantine_trips == 1u);

    uint64_t calls_before = k.total_calls;
    nvmtl_native_core_runtime_destroy(rt);
    CHECK(k.total_calls == calls_before);

    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_count == 1 && k.close_errors == 0);
    CHECK(k.total_calls == calls_before);
    CHECK(k.live_bos_at_close == 5u && k.ctx_at_close == 2u);
    fake_cleanup(&k);
}

int main(void)
{
    test_preferred_accelerator_port_open();
    test_proxy_fallback_and_diagnostics();
    test_golden_abi();
    test_hello_decode();
    test_va_validator();
    test_transport_create_and_verify();
    test_create_failure_matrix();
    test_bo_alloc_free();
    test_iosurface_import();
    test_submit_and_fences();
    test_device_cmdsched_roundtrip();
    test_cmdsched_hang_quarantine();
    test_core_runtime_roundtrip();
    test_core_runtime_quarantine();

    if (g_failures != 0) {
        fprintf(stderr, "test_native_phx_transport: FAILED (%d of %d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("test_native_phx_transport: OK (%d checks passed)\n", g_checks);
    return 0;
}
