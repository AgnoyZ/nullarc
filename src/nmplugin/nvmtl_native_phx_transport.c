/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_phx_transport.c - Direct PhxBringup ('N48N') kernel transport
 * adapter implementation (Item 194 / P9-4).
 *
 * Pure C11. The only platform dependency is the optional macOS system IOKit
 * table (nvmtl_phx_iokit_ops_system), compiled under #ifdef __APPLE__ and
 * disabled unless explicitly opted in. Every unit-test path injects an
 * offline stateful simulator through nvmtl_phx_iokit_ops.
 */
#include "nvmtl_native_phx_transport.h"

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <unistd.h>
#endif

/* ---- Internal constants ---------------------------------------------------------------------------------------- */

#define NVMTL_PHX_BO_TABLE_CAP       PHXN_MAX_BOS            /* handles 1..4095 */
#define NVMTL_PHX_COOKIE_CAP         64u
#define NVMTL_PHX_TICKET_CAP         64u
#define NVMTL_PHX_VA_STRIDE          (64ull * 1024ull)       /* 64 KiB separation between BOs */
#define NVMTL_PHX_MAX_MAP_ALIGN      (2ull << 20)            /* PhxBringup doBoCreate alignment cap */
#define NVMTL_PHX_MAX_BO_BYTES       NVMTL_NATIVE_MAX_BO_BYTES
#define NVMTL_PHX_MAX_IB_BYTES       (0xFFFFFull * 4ull)     /* doSubmit ib_bytes cap */
#define NVMTL_PHX_WAIT_SLICE_NS      (50ull * 1000ull * 1000ull)

/* ---- Small helpers --------------------------------------------------------------------------------------------- */

static uint64_t phx_align_up(uint64_t v, uint64_t a)
{
    if (a <= 1ull) return v;
    return (v + (a - 1ull)) & ~(a - 1ull);
}

static int phx_u64_pow2(uint64_t x)
{
    return x != 0ull && (x & (x - 1ull)) == 0ull;
}

static int phx_seq_reached(uint64_t observed, uint64_t target)
{
    /* Wrap-safe signed distance: stale erased memory (0xFF..FF) reads as behind any live target. */
    return (int64_t)(observed - target) >= 0;
}

static int phx_fence_va_ok(uint64_t va)
{
    return va != 0ull && (va & (NVMTL_NATIVE_FENCE_ALIGN - 1ull)) == 0ull &&
           nvmtl_native_va_is_canonical_48(va);
}

/* ---- Golden selector table & ABI fingerprint ------------------------------------------------------------------- */

static const nvmtl_phx_selector_spec g_phx_selectors[] = {
    { PHXN_SEL_HELLO,      "HELLO",      2u, 4u, 0u, 0u, 0u },
    { PHXN_SEL_QUERYINFO,  "QUERYINFO",  0u, 0u, 0u, 0u, (uint32_t)sizeof(struct phxn_info) },
    { PHXN_SEL_BOCREATE,   "BOCREATE",   0u, 4u, (uint32_t)sizeof(struct phxn_gem_create_in),
      (uint32_t)sizeof(struct phxn_gem_create_in), 0u },
    { PHXN_SEL_BOFREE,     "BOFREE",     1u, 0u, 0u, 0u, 0u },
    { PHXN_SEL_GEMVA,      "GEMVA",      0u, 0u, (uint32_t)sizeof(struct phxn_gem_va),
      (uint32_t)sizeof(struct phxn_gem_va), 0u },
    { PHXN_SEL_CTX,        "CTX",        0u, 0u, (uint32_t)sizeof(struct phxn_ctx),
      (uint32_t)sizeof(struct phxn_ctx), (uint32_t)sizeof(struct phxn_ctx) },
    { PHXN_SEL_SUBMIT,     "SUBMIT",     0u, 1u, (uint32_t)sizeof(struct phxn_cs_in),
      (uint32_t)(sizeof(struct phxn_cs_in) + sizeof(struct phxn_cs_ib) * PHXN_MAX_IBS), 0u },
    { PHXN_SEL_WAITSEQ,    "WAITSEQ",    3u, 3u, 0u, 0u, 0u },
    { PHXN_SEL_SURF_SHARE, "SURF_SHARE", 0u, 0u, (uint32_t)sizeof(struct phxn_surf_share),
      (uint32_t)sizeof(struct phxn_surf_share), (uint32_t)sizeof(struct phxn_surf_share) },
};

const nvmtl_phx_selector_spec *nvmtl_phx_selector_table(size_t *out_count)
{
    if (out_count) *out_count = sizeof(g_phx_selectors) / sizeof(g_phx_selectors[0]);
    return g_phx_selectors;
}

static int phx_selector_table_ok(void)
{
    if (sizeof(g_phx_selectors) / sizeof(g_phx_selectors[0]) != 9u) return 0;
    const nvmtl_phx_selector_spec *s = g_phx_selectors;
    return s[0].selector == PHXN_SEL_HELLO && s[0].scalar_in == 2u && s[0].scalar_out == 4u &&
           s[1].selector == PHXN_SEL_QUERYINFO && s[1].struct_out == 192u &&
           s[2].selector == PHXN_SEL_BOCREATE && s[2].scalar_out == 4u &&
           s[2].struct_in_min == 32u && s[2].struct_in_max == 32u &&
           s[3].selector == PHXN_SEL_BOFREE && s[3].scalar_in == 1u &&
           s[4].selector == PHXN_SEL_GEMVA && s[4].struct_in_min == 64u &&
           s[5].selector == PHXN_SEL_CTX && s[5].struct_in_min == 16u && s[5].struct_out == 16u &&
           s[6].selector == PHXN_SEL_SUBMIT && s[6].scalar_out == 1u &&
           s[6].struct_in_min == 32u && s[6].struct_in_max == 32u + 64u * 32u &&
           s[7].selector == PHXN_SEL_WAITSEQ && s[7].scalar_in == 3u && s[7].scalar_out == 3u &&
           s[8].selector == PHXN_SEL_SURF_SHARE && s[8].struct_in_min == 96u && s[8].struct_out == 96u;
}

static int phx_struct_layouts_ok(void)
{
    return sizeof(struct phxn_gem_create_in) == 32u &&
           sizeof(struct phxn_gem_va) == 64u &&
           sizeof(struct phxn_ctx) == 16u &&
           sizeof(struct phxn_cs_ib) == 32u &&
           sizeof(struct phxn_cs_in) == 32u &&
           sizeof(struct phxn_info) == 192u &&
           sizeof(struct phxn_surf_share) == 96u &&
           offsetof(struct phxn_info, abi_version) == 0u &&
           offsetof(struct phxn_info, kext_build) == 4u &&
           offsetof(struct phxn_info, flags) == 8u &&
           offsetof(struct phxn_info, vmid) == 12u &&
           offsetof(struct phxn_info, ring_size_dw) == 24u &&
           offsetof(struct phxn_info, max_ibs) == 28u &&
           offsetof(struct phxn_info, vram_vis_total) == 32u &&
           offsetof(struct phxn_info, gtt_cap) == 64u &&
           offsetof(struct phxn_info, va_low_first) == 120u &&
           offsetof(struct phxn_info, va_high_first) == 136u &&
           offsetof(struct phxn_info, max_bos) == 152u &&
           offsetof(struct phxn_info, fence_slots) == 156u &&
           offsetof(struct phxn_info, reserved) == 160u &&
           offsetof(struct phxn_gem_va, handle) == 0u &&
           offsetof(struct phxn_gem_va, va_address) == 16u &&
           offsetof(struct phxn_gem_va, map_size) == 32u &&
           offsetof(struct phxn_cs_in, ctx_id) == 4u &&
           offsetof(struct phxn_cs_in, num_ibs) == 8u &&
           offsetof(struct phxn_cs_in, flags) == 12u &&
           offsetof(struct phxn_cs_in, fence_handle) == 16u &&
           offsetof(struct phxn_cs_ib, va_start) == 8u &&
           offsetof(struct phxn_cs_ib, ib_bytes) == 16u &&
           offsetof(struct phxn_cs_ib, ip_type) == 20u &&
           offsetof(struct phxn_surf_share, cookie) == 48u &&
           offsetof(struct phxn_surf_share, bo_handle) == 64u &&
           offsetof(struct phxn_surf_share, status) == 68u &&
           sizeof(struct phxn_info) == sizeof(nvmtl_phxn_info) &&
           sizeof(struct phxn_gem_va) == sizeof(nvmtl_phxn_gem_va) &&
           sizeof(struct phxn_cs_in) == sizeof(nvmtl_phxn_cs_in) &&
           sizeof(struct phxn_cs_ib) == sizeof(nvmtl_phxn_cs_ib);
}

static uint64_t phx_abi_fingerprint(void)
{
    uint64_t h = 1469598103934665603ull;
#define PHX_FNV_MIX(v) do { h ^= (uint64_t)(v); h *= 1099511628211ull; } while (0)
    size_t n = sizeof(g_phx_selectors) / sizeof(g_phx_selectors[0]);
    for (size_t i = 0; i < n; i++) {
        const nvmtl_phx_selector_spec *s = &g_phx_selectors[i];
        PHX_FNV_MIX(s->selector);
        if (s->name) {
            for (const char *p = s->name; *p; p++) PHX_FNV_MIX((unsigned char)*p);
        }
        PHX_FNV_MIX(s->scalar_in);
        PHX_FNV_MIX(s->scalar_out);
        PHX_FNV_MIX(s->struct_in_min);
        PHX_FNV_MIX(s->struct_in_max);
        PHX_FNV_MIX(s->struct_out);
    }
    PHX_FNV_MIX(sizeof(struct phxn_gem_create_in));
    PHX_FNV_MIX(sizeof(struct phxn_gem_va));
    PHX_FNV_MIX(sizeof(struct phxn_ctx));
    PHX_FNV_MIX(sizeof(struct phxn_cs_ib));
    PHX_FNV_MIX(sizeof(struct phxn_cs_in));
    PHX_FNV_MIX(sizeof(struct phxn_info));
    PHX_FNV_MIX(sizeof(struct phxn_surf_share));
    PHX_FNV_MIX(PHXN_ABI_VERSION);
    PHX_FNV_MIX(PHXN_ABI_MINOR);
    PHX_FNV_MIX(NVMTL_PHXN_KEXT_BUILD);
    PHX_FNV_MIX(PHXN_MAX_IBS);
    PHX_FNV_MIX(PHXN_VMID);
#undef PHX_FNV_MIX
    return h;
}

/* ---- Handshake & VA pure validators ---------------------------------------------------------------------------- */

nvmtl_native_status nvmtl_phx_parse_hello(const uint64_t hello_out[4], nvmtl_phx_handshake *out_hs)
{
    if (!hello_out || !out_hs) return NVMTL_NATIVE_ERR_INVALID;
    memset(out_hs, 0, sizeof(*out_hs));
    const uint64_t word = hello_out[0];
    /* scalarOutput[0] = abi_version (bits 0..7) | granted capability bits (8..12) | minor << 16.
     * Reject any bits outside the known layout (upper 32 bits must be zero). */
    if ((word >> 32) != 0ull) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    const uint32_t low32 = (uint32_t)word;
    if ((low32 & 0xFFu) != PHXN_ABI_VERSION) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    const uint32_t caps = low32 & (uint32_t)NVMTL_PHX_HELLO_KNOWN_CAPS;
    /* No unknown capability bits may appear in bits 8..15 (the version occupies bits 0..7 and the minor lives in
     * bits 16..31). */
    if ((low32 & 0xFF00u & ~(uint32_t)NVMTL_PHX_HELLO_KNOWN_CAPS) != 0u)
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if ((caps & PHXN_HELLO_F_LIVEDIAG) && !(caps & PHXN_HELLO_F_SURFSHARE))
        return NVMTL_NATIVE_ERR_INVALID;
    if (caps & (PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB)) {
        /* This adapter never requests VCN; an unsolicited grant is a reply shape this kernel cannot produce. */
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    }
    const uint32_t minor = (low32 >> 16) & 0xFFFFu;
    out_hs->abi_version = (low32 & 0xFFu);
    out_hs->abi_minor = minor;
    out_hs->hello_flags = caps;
    out_hs->kext_build = (uint32_t)hello_out[1];
    out_hs->max_ibs = (uint32_t)hello_out[2];
    out_hs->vmid = (uint32_t)hello_out[3];
    if (hello_out[1] > 0xFFFFFFFFull || hello_out[2] > 0xFFFFFFFFull || hello_out[3] > 0xFFFFFFFFull)
        return NVMTL_NATIVE_ERR_OVERFLOW;
    return nvmtl_phx_verify_handshake(out_hs);
}

nvmtl_native_status nvmtl_phx_verify_handshake(const nvmtl_phx_handshake *hs)
{
    if (!hs) return NVMTL_NATIVE_ERR_INVALID;
    if (hs->abi_version != PHXN_ABI_VERSION) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (hs->abi_minor != PHXN_ABI_MINOR) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    /* Fail closed on any build other than the host contract's build 36. */
    if (hs->kext_build != NVMTL_PHXN_KEXT_BUILD) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if (hs->max_ibs != PHXN_MAX_IBS) return NVMTL_NATIVE_ERR_INVALID;
    if (hs->vmid != PHXN_VMID) return NVMTL_NATIVE_ERR_INVALID;
    if ((hs->hello_flags & ~(uint32_t)NVMTL_PHX_HELLO_KNOWN_CAPS) != 0u) return NVMTL_NATIVE_ERR_UNSUPPORTED;
    if ((hs->hello_flags & PHXN_HELLO_F_LIVEDIAG) && !(hs->hello_flags & PHXN_HELLO_F_SURFSHARE))
        return NVMTL_NATIVE_ERR_INVALID;
    if (hs->hello_flags & (PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB))
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_phx_validate_gpu_va(uint64_t va, uint64_t size, uint64_t align,
                                              uint64_t window_first, uint64_t window_last)
{
    if (size == 0ull || size > NVMTL_PHX_MAX_BO_BYTES) return NVMTL_NATIVE_ERR_INVALID;
    if (align == 0ull) align = NVMTL_NATIVE_PAGE_SIZE;
    if (!phx_u64_pow2(align) || align < NVMTL_NATIVE_PAGE_SIZE || align > NVMTL_PHX_MAX_MAP_ALIGN)
        return NVMTL_NATIVE_ERR_INVALID;
    if ((size & (NVMTL_NATIVE_PAGE_SIZE - 1ull)) != 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (va == 0ull || !nvmtl_native_va_is_canonical_48(va)) return NVMTL_NATIVE_ERR_INVALID;
    if ((va & (align - 1ull)) != 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (window_first == 0ull || window_last < window_first) return NVMTL_NATIVE_ERR_INVALID;
    if (va < window_first || va > window_last) return NVMTL_NATIVE_ERR_INVALID;
    if (size - 1ull > window_last - va) return NVMTL_NATIVE_ERR_INVALID;
    if (va > UINT64_MAX - size) return NVMTL_NATIVE_ERR_OVERFLOW;
    return NVMTL_NATIVE_OK;
}

/* ---- IOReturn classification ----------------------------------------------------------------------------------- */

static nvmtl_native_status phx_map_io_error(int rc, int *out_fatal)
{
    if (out_fatal) *out_fatal = 0;
    if (rc == 0) return NVMTL_NATIVE_OK;
    switch ((uint32_t)rc) {
    case (uint32_t)NVMTL_PHX_IO_NO_MEMORY:
        return NVMTL_NATIVE_ERR_NOMEM;
    case (uint32_t)NVMTL_PHX_IO_NO_RESOURCES:
    case (uint32_t)NVMTL_PHX_KR_RESOURCE_SHORTAGE:
    case (uint32_t)NVMTL_PHX_IO_BUSY:
        return NVMTL_NATIVE_ERR_BUSY;
    case (uint32_t)NVMTL_PHX_IO_BAD_ARGUMENT:
    case (uint32_t)NVMTL_PHX_KR_INVALID_ARGUMENT:
        return NVMTL_NATIVE_ERR_INVALID;
    case (uint32_t)NVMTL_PHX_IO_UNSUPPORTED:
    case (uint32_t)NVMTL_PHX_KR_NOT_SUPPORTED:
    case (uint32_t)NVMTL_PHX_IO_NOT_PRIVILEGED:
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    case (uint32_t)NVMTL_PHX_IO_NOT_FOUND:
        return NVMTL_NATIVE_ERR_STALE;
    case (uint32_t)NVMTL_PHX_IO_TIMEOUT:
        return NVMTL_NATIVE_ERR_TIMEOUT;
    case (uint32_t)NVMTL_PHX_IO_NOT_OPEN:
    case (uint32_t)NVMTL_PHX_IO_NO_DEVICE:
    case (uint32_t)NVMTL_PHX_IO_NOT_READY:
    case (uint32_t)NVMTL_PHX_IO_ABORTED:
    case (uint32_t)NVMTL_PHX_KR_ABORTED:
    case (uint32_t)NVMTL_PHX_IO_ERROR:
        if (out_fatal) *out_fatal = 1;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    default:
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
}

/* ---- Transport state ------------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t live;
    uint32_t is_shared;
    uint32_t flags;
    uint32_t surface_id;
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t size;
    uint64_t align;
    void    *cpu_ptr;
    uint64_t cpu_map_bytes;
} phx_bo_slot;

typedef struct {
    uint32_t surface_id;
    uint32_t plane;
    uint64_t cookie;
    int      used;
} phx_surface_cookie;

typedef struct {
    uint64_t fence_seq;
    uint64_t ticket;
} phx_ticket_entry;

struct nvmtl_phx_transport {
    pthread_mutex_t lock;
    nvmtl_phx_iokit_ops iokit;
    uint64_t conn;
    int      open;
    int      borrowed_conn;  /* 1 = external connection (never closed on destroy) */
    int      owns_conn;      /* 1 = opened by this transport (closed on destroy) */
    int      submit_capable; /* 1 = owns GFX+COMPUTE contexts and permits PHXN_SEL_SUBMIT */
    int      quarantined;
    uint32_t last_fault_queue;
    uint32_t last_fault_reason;

    nvmtl_phx_handshake hs;
    uint32_t ctx_id[NVMTL_NATIVE_QUEUE_COUNT];
    uint32_t surfshare_granted;

    nvmtl_phxbringup_transport_desc desc;
    nvmtl_phxn_info info;
    uint64_t low_next;

    phx_bo_slot *bos;
    uint32_t     bo_capacity;

    phx_surface_cookie cookies[NVMTL_PHX_COOKIE_CAP];

    phx_ticket_entry tickets[NVMTL_NATIVE_QUEUE_COUNT][NVMTL_PHX_TICKET_CAP];
    uint32_t         ticket_head[NVMTL_NATIVE_QUEUE_COUNT];
    uint32_t         ticket_count[NVMTL_NATIVE_QUEUE_COUNT];
    uint64_t         last_ticket[NVMTL_NATIVE_QUEUE_COUNT];

    nvmtl_phx_transport_stats stats;
};

static int phx_do_call(nvmtl_phx_transport *tr, uint32_t selector,
                       const uint64_t *scalar_in, uint32_t scalar_in_count,
                       const void *struct_in, size_t struct_in_size,
                       uint64_t *scalar_out, uint32_t *scalar_out_count,
                       void *struct_out, size_t *struct_out_size)
{
    nvmtl_phx_call c;
    memset(&c, 0, sizeof(c));
    c.scalar_in = (scalar_in && scalar_in_count) ? scalar_in : NULL;
    c.scalar_in_count = scalar_in_count;
    c.struct_in = (struct_in && struct_in_size) ? struct_in : NULL;
    c.struct_in_size = struct_in_size;
    const uint32_t sc_cap = (scalar_out && scalar_out_count) ? *scalar_out_count : 0u;
    const size_t st_cap = (struct_out && struct_out_size) ? *struct_out_size : (size_t)0u;
    c.scalar_out = (scalar_out && sc_cap) ? scalar_out : NULL;
    c.scalar_out_capacity = sc_cap;
    c.scalar_out_count = scalar_out_count;
    c.struct_out = (struct_out && st_cap) ? struct_out : NULL;
    c.struct_out_capacity = st_cap;
    c.struct_out_size = struct_out_size;
    const int rc = tr->iokit.call_method(tr->iokit.ctx, tr->conn, selector, &c);
    if (rc == 0) tr->stats.iokit_calls_ok++;
    else tr->stats.iokit_calls_err++;
    return rc;
}

static nvmtl_native_status phx_handle_io_error(nvmtl_phx_transport *tr, int rc)
{
    int fatal = 0;
    nvmtl_native_status st = phx_map_io_error(rc, &fatal);
    if (fatal && tr && !tr->quarantined) {
        tr->quarantined = 1;
        tr->stats.quarantine_trips++;
        tr->last_fault_reason = NVMTL_NATIVE_FAULT_REASON_TRANSPORT;
    }
    return st;
}

static nvmtl_native_status phx_map_phx_status(nvmtl_phx_transport *tr, uint32_t status)
{
    switch (status) {
    case NVMTL_PHX_STATUS_OK:          return NVMTL_NATIVE_OK;
    case NVMTL_PHX_STATUS_NO_MEMORY:
    case NVMTL_PHX_STATUS_NO_RESOURCES: return NVMTL_NATIVE_ERR_NOMEM;
    case NVMTL_PHX_STATUS_BAD_ARGUMENT: return NVMTL_NATIVE_ERR_INVALID;
    case NVMTL_PHX_STATUS_NOT_FOUND:
    case NVMTL_PHX_STATUS_STALE_HANDLE: return NVMTL_NATIVE_ERR_STALE;
    case NVMTL_PHX_STATUS_BUSY:         return NVMTL_NATIVE_ERR_BUSY;
    case NVMTL_PHX_STATUS_UNSUPPORTED:  return NVMTL_NATIVE_ERR_UNSUPPORTED;
    case NVMTL_PHX_STATUS_TIMEOUT:      return NVMTL_NATIVE_ERR_TIMEOUT;
    case NVMTL_PHX_STATUS_FAULTED:
    case NVMTL_PHX_STATUS_NOT_READY:
        if (tr && !tr->quarantined) {
            tr->quarantined = 1;
            tr->stats.quarantine_trips++;
            tr->last_fault_reason = NVMTL_NATIVE_FAULT_REASON_TRANSPORT;
        }
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    default:
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
}

/* ---- BO lookup helpers ----------------------------------------------------------------------------------------- */

static phx_bo_slot *phx_bo_lookup(nvmtl_phx_transport *tr, uint32_t handle)
{
    if (!tr || !tr->bos || handle == 0u || handle >= tr->bo_capacity) return NULL;
    return &tr->bos[handle];
}

static uint64_t phx_attr_ring_va(const nvmtl_phx_transport *tr, uint64_t size, uint64_t align)
{
    /* GFX11 requires this 4 GiB window. Use its last quarter on a borrowed
     * connection to keep these mappings separate from the owner at its base. */
    const uint64_t reserved = NVMTL_NATIVE_VA_HIGH_BASE + (tr->owns_conn ? 0ull : 0xC0000000ull);
    const uint64_t limit = NVMTL_NATIVE_VA_HIGH_BASE + (tr->owns_conn ? 0xBFFFFFFFull : 0xFFFFFFFFull);
    const uint64_t first = tr->desc.va_high_first > reserved ? tr->desc.va_high_first : reserved;
    const uint64_t last = tr->desc.va_high_last < limit ? tr->desc.va_high_last : limit;
    if (first > last) return 0ull;
    uint64_t va = phx_align_up(first, align);
    while (nvmtl_phx_validate_gpu_va(va, size, align, first, last) == NVMTL_NATIVE_OK) {
        uint64_t next = va;
        for (uint32_t i = 0; i < tr->bo_capacity; i++) {
            const phx_bo_slot *bo = &tr->bos[i];
            if (!bo->live || !(bo->flags & NVMTL_NATIVE_BO_HIGH_VA)) continue;
            const uint64_t end = bo->gpu_va + bo->size;
            if (va < end && bo->gpu_va < va + size && end > next) next = end;
        }
        if (next == va) return va;
        va = phx_align_up(next, align);
    }
    return 0ull;
}

static int phx_va_in_live_bo(const nvmtl_phx_transport *tr, uint64_t va, uint64_t size, int require_exec)
{
    if (!tr || !tr->bos || !nvmtl_native_va_is_canonical_48(va) || size == 0ull) return 0;
    for (uint32_t h = 1u; h < tr->bo_capacity; h++) {
        const phx_bo_slot *s = &tr->bos[h];
        if (!s->live) continue;
        if (require_exec && s->is_shared) continue; /* shared IOSurface BOs are mapped R|W, never executable */
        if (va < s->gpu_va) continue;
        const uint64_t off = va - s->gpu_va;
        if (off > s->size || s->size - off < size) continue;
        return 1;
    }
    return 0;
}

static uint64_t *phx_fence_mapped_ptr(const nvmtl_phx_transport *tr, uint64_t fence_va)
{
    if (!tr || !tr->bos) return NULL;
    for (uint32_t h = 1u; h < tr->bo_capacity; h++) {
        const phx_bo_slot *s = &tr->bos[h];
        if (!s->live || !s->cpu_ptr) continue;
        if (fence_va < s->gpu_va) continue;
        const uint64_t off = fence_va - s->gpu_va;
        if (off > s->size || s->size - off < 8ull) continue;
        if ((off & 7ull) != 0ull) continue;
        if (((uintptr_t)s->cpu_ptr & 7u) != 0u) continue;
        return (uint64_t *)(void *)((uint8_t *)s->cpu_ptr + (size_t)off);
    }
    return NULL;
}

static void phx_record_ticket(nvmtl_phx_transport *tr, uint32_t q, uint64_t fence_seq, uint64_t ticket)
{
    if (q >= (uint32_t)NVMTL_NATIVE_QUEUE_COUNT) return;
    const uint32_t idx = tr->ticket_head[q] % NVMTL_PHX_TICKET_CAP;
    tr->tickets[q][idx].fence_seq = fence_seq;
    tr->tickets[q][idx].ticket = ticket;
    tr->ticket_head[q] = (tr->ticket_head[q] + 1u) % NVMTL_PHX_TICKET_CAP;
    if (tr->ticket_count[q] < NVMTL_PHX_TICKET_CAP) tr->ticket_count[q]++;
    tr->last_ticket[q] = ticket;
}

static uint64_t phx_ticket_for_seq(const nvmtl_phx_transport *tr, uint32_t q, uint64_t target_seq)
{
    if (!tr || q >= (uint32_t)NVMTL_NATIVE_QUEUE_COUNT) return 0ull;
    /* Exact match only: waiting on a fence sequence that was never submitted (or has fallen out of the
     * bounded ticket ring) must fail closed instead of aliasing an earlier ticket that may retire early. */
    for (uint32_t i = 0u; i < NVMTL_PHX_TICKET_CAP; i++) {
        const phx_ticket_entry *e = &tr->tickets[q][i];
        if (e->ticket != 0ull && e->fence_seq == target_seq) return e->ticket;
    }
    return 0ull;
}

static uint64_t phx_seq_for_retired_ticket(const nvmtl_phx_transport *tr, uint32_t q, uint64_t retired_ticket)
{
    if (!tr || q >= (uint32_t)NVMTL_NATIVE_QUEUE_COUNT) return 0ull;
    uint64_t best_seq = 0ull;
    for (uint32_t i = 0u; i < NVMTL_PHX_TICKET_CAP; i++) {
        const phx_ticket_entry *e = &tr->tickets[q][i];
        if (e->ticket != 0ull && e->ticket <= retired_ticket && e->fence_seq > best_seq)
            best_seq = e->fence_seq;
    }
    return best_seq;
}

static uint64_t phx_find_cookie(const nvmtl_phx_transport *tr, uint32_t surface_id, uint32_t plane)
{
    for (uint32_t i = 0u; i < NVMTL_PHX_COOKIE_CAP; i++) {
        if (tr->cookies[i].used && tr->cookies[i].surface_id == surface_id &&
            tr->cookies[i].plane == plane && tr->cookies[i].cookie != 0ull) {
            return tr->cookies[i].cookie;
        }
    }
    return 0ull;
}

/* ---- Low-level PhxBringup selector wrappers -------------------------------------------------------------------- */

static nvmtl_native_status phx_ctx_alloc(nvmtl_phx_transport *tr, uint32_t *out_ctx)
{
    struct phxn_ctx in;
    struct phxn_ctx out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.op = PHX_AMDGPU_CTX_OP_ALLOC_CTX;
    size_t outsz = sizeof(out);
    const int rc = phx_do_call(tr, PHXN_SEL_CTX, NULL, 0u, &in, sizeof(in), NULL, NULL, &out, &outsz);
    if (rc != 0) return phx_handle_io_error(tr, rc);
    if (outsz != sizeof(out) || out.op == 0u || out.op > PHXN_MAX_CTX) {
        tr->stats.abi_mismatch_rejects++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    *out_ctx = out.op;
    return NVMTL_NATIVE_OK;
}

static void phx_ctx_free(nvmtl_phx_transport *tr, uint32_t ctx_id)
{
    if (!tr || !tr->open || ctx_id == 0u || tr->quarantined) return;
    struct phxn_ctx in;
    struct phxn_ctx out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.op = PHX_AMDGPU_CTX_OP_FREE_CTX;
    in.ctx_id = ctx_id;
    size_t outsz = sizeof(out);
    (void)phx_do_call(tr, PHXN_SEL_CTX, NULL, 0u, &in, sizeof(in), NULL, NULL, &out, &outsz);
}

static nvmtl_native_status phx_shared_release(nvmtl_phx_transport *tr, uint32_t bo_handle)
{
    if (!tr || !tr->open || tr->quarantined) return NVMTL_NATIVE_ERR_DEVICE_LOST;
    struct phxn_surf_share in;
    struct phxn_surf_share out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.version = PHXN_SURF_SHARE_VERSION;
    in.op = PHXN_SS_OP_RELEASE;
    in.bo_handle = bo_handle;
    size_t outsz = sizeof(out);
    const int rc = phx_do_call(tr, PHXN_SEL_SURF_SHARE, NULL, 0u, &in, sizeof(in), NULL, NULL, &out, &outsz);
    if (rc != 0) return phx_handle_io_error(tr, rc);
    if (outsz != sizeof(out)) {
        tr->stats.abi_mismatch_rejects++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    if (out.status != NVMTL_PHX_STATUS_OK) return phx_map_phx_status(tr, out.status);
    tr->stats.bo_shared_releases++;
    return NVMTL_NATIVE_OK;
}

static void phx_rollback_alloc(nvmtl_phx_transport *tr, uint32_t handle, void *cpu_ptr)
{
    if (!tr || !tr->open || handle == 0u) return;
    if (cpu_ptr) tr->iokit.unmap_memory(tr->iokit.ctx, tr->conn, handle, cpu_ptr);
    if (tr->quarantined) return;
    const uint64_t in[1] = { (uint64_t)handle };
    (void)phx_do_call(tr, PHXN_SEL_BOFREE, in, 1u, NULL, 0u, NULL, NULL, NULL, NULL);
}

/* ---- nvmtl_native_transport_ops callbacks --------------------------------------------------------------------- */

static int tr_op_bo_alloc_locked(nvmtl_phx_transport *tr, uint64_t size, uint64_t align, uint32_t flags,
                                 uint32_t *out_bo_handle, uint64_t *out_gpu_va, void **out_cpu_ptr)
{
    if (!tr || !out_bo_handle || !out_gpu_va || !out_cpu_ptr || !tr->open) return NVMTL_NATIVE_ERR_INVALID;
    *out_bo_handle = 0u;
    *out_gpu_va = 0ull;
    *out_cpu_ptr = NULL;
    if (tr->quarantined) {
        tr->stats.post_quarantine_rejects++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (size == 0ull || size > NVMTL_PHX_MAX_BO_BYTES) return NVMTL_NATIVE_ERR_INVALID;
    if ((flags & ~NVMTL_NATIVE_BO_KNOWN_MASK) != 0u || (flags & NVMTL_NATIVE_BO_IOSURFACE) != 0u)
        return NVMTL_NATIVE_ERR_INVALID;
    uint64_t a = align ? align : NVMTL_NATIVE_PAGE_SIZE;
    if (!phx_u64_pow2(a) || a < NVMTL_NATIVE_PAGE_SIZE || a > NVMTL_PHX_MAX_MAP_ALIGN)
        return NVMTL_NATIVE_ERR_INVALID;
    if (size > UINT64_MAX - (a - 1ull)) return NVMTL_NATIVE_ERR_OVERFLOW;
    const uint64_t asize = phx_align_up(size, a);
    if (asize == 0ull || asize > NVMTL_PHX_MAX_BO_BYTES) return NVMTL_NATIVE_ERR_OVERFLOW;

    /* Only an explicit CPU_MAPPED request allocates a host map. The scheduler's fence BO is RING-only and must
     * stay unmapped so fence queries go through the kernel WAITSEQ ticket path. */
    const int need_cpu = (flags & NVMTL_NATIVE_BO_CPU_MAPPED) != 0u;
    struct phxn_gem_create_in cin;
    memset(&cin, 0, sizeof(cin));
    cin.bo_size = asize;
    cin.alignment = a;
    cin.domains = (flags & NVMTL_NATIVE_BO_VRAM) != 0u
                      ? (uint64_t)(PHX_AMDGPU_GEM_DOMAIN_VRAM | PHX_AMDGPU_GEM_DOMAIN_GTT)
                      : (uint64_t)PHX_AMDGPU_GEM_DOMAIN_GTT;
    cin.domain_flags = need_cpu ? (uint64_t)PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED : 0ull;

    uint64_t bout[4] = { 0ull, 0ull, 0ull, 0ull };
    uint32_t boutn = 4u;
    tr->stats.bo_alloc_calls++;
    int rc = phx_do_call(tr, PHXN_SEL_BOCREATE, NULL, 0u, &cin, sizeof(cin), bout, &boutn, NULL, NULL);
    if (rc != 0) return phx_handle_io_error(tr, rc);
    if (boutn != 4u) {
        tr->stats.abi_mismatch_rejects++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    const uint32_t handle = (uint32_t)bout[0];
    const uint64_t ksize = bout[1];
    if (handle == 0u || handle >= NVMTL_PHX_BO_TABLE_CAP) return NVMTL_NATIVE_ERR_TRANSPORT;
    phx_bo_slot *slot = phx_bo_lookup(tr, handle);
    if (!slot) return NVMTL_NATIVE_ERR_TRANSPORT;
    if (slot->live) {
        /* Kernel returned a handle that is already live on this connection: fail closed. */
        phx_rollback_alloc(tr, handle, NULL);
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    /* Kext geometry sanity: page-aligned, >= requested, bounded. A misaligned/short BO from a buggy kext is
     * rejected fail-closed before any VA is handed out. */
    if (ksize == 0ull || (ksize & (NVMTL_NATIVE_PAGE_SIZE - 1ull)) != 0ull ||
        ksize < asize || ksize > NVMTL_PHX_MAX_BO_BYTES) {
        phx_rollback_alloc(tr, handle, NULL);
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }

    const uint64_t stride_align = a > NVMTL_PHX_VA_STRIDE ? a : NVMTL_PHX_VA_STRIDE;
    const int high_va = (flags & NVMTL_NATIVE_BO_HIGH_VA) != 0u;
    const uint64_t va = high_va ? phx_attr_ring_va(tr, ksize, stride_align) : phx_align_up(tr->low_next, stride_align);
    if (!va || (!high_va &&
        nvmtl_phx_validate_gpu_va(va, ksize, a, tr->desc.va_low_first, tr->desc.va_low_last) != NVMTL_NATIVE_OK)) {
        phx_rollback_alloc(tr, handle, NULL);
        return NVMTL_NATIVE_ERR_NOMEM;
    }

    void *cpu = NULL;
    uint64_t mapped_bytes = 0ull;
    if (need_cpu) {
        const int mrc = tr->iokit.map_memory(tr->iokit.ctx, tr->conn, handle, &cpu, &mapped_bytes);
        if (mrc != 0 || !cpu || mapped_bytes < asize) {
            if (cpu) tr->iokit.unmap_memory(tr->iokit.ctx, tr->conn, handle, cpu);
            phx_rollback_alloc(tr, handle, NULL);
            if (mrc != 0) return phx_handle_io_error(tr, mrc);
            return NVMTL_NATIVE_ERR_TRANSPORT;
        }
    }

    struct phxn_gem_va v;
    memset(&v, 0, sizeof(v));
    v.handle = handle;
    v.operation = PHX_AMDGPU_VA_OP_MAP;
    v.flags = PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE | PHX_AMDGPU_VM_PAGE_EXECUTABLE;
    v.va_address = va;
    v.offset_in_bo = 0ull;
    v.map_size = ksize;
    rc = phx_do_call(tr, PHXN_SEL_GEMVA, NULL, 0u, &v, sizeof(v), NULL, NULL, NULL, NULL);
    if (rc != 0) {
        phx_rollback_alloc(tr, handle, cpu);
        return phx_handle_io_error(tr, rc);
    }

    memset(slot, 0, sizeof(*slot));
    slot->live = 1u;
    slot->is_shared = 0u;
    slot->flags = flags;
    slot->surface_id = 0u;
    slot->handle = handle;
    slot->gpu_va = va;
    slot->size = ksize;
    slot->align = a;
    slot->cpu_ptr = cpu;
    slot->cpu_map_bytes = mapped_bytes;
    if (!high_va) tr->low_next = phx_align_up(va + ksize, NVMTL_PHX_VA_STRIDE);

    *out_bo_handle = handle;
    *out_gpu_va = va;
    *out_cpu_ptr = cpu;
    return NVMTL_NATIVE_OK;
}

static int tr_op_bo_alloc(void *ctx, uint64_t size, uint64_t align, uint32_t flags,
                          uint32_t *out_bo_handle, uint64_t *out_gpu_va, void **out_cpu_ptr)
{
    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)ctx;
    if (!tr) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    const int rc = tr_op_bo_alloc_locked(tr, size, align, flags, out_bo_handle, out_gpu_va, out_cpu_ptr);
    pthread_mutex_unlock(&tr->lock);
    return rc;
}

static int tr_op_bo_free_locked(nvmtl_phx_transport *tr, uint32_t bo_handle)
{
    if (!tr || !tr->bos) return NVMTL_NATIVE_ERR_INVALID;
    phx_bo_slot *slot = phx_bo_lookup(tr, bo_handle);
    if (tr->quarantined) {
        if (slot && slot->live) memset(slot, 0, sizeof(*slot));
        tr->stats.post_quarantine_rejects++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (!slot || !slot->live) return NVMTL_NATIVE_ERR_STALE;
    tr->stats.bo_free_calls++;

    if (slot->is_shared) {
        nvmtl_native_status rrc = phx_shared_release(tr, bo_handle);
        if (rrc != NVMTL_NATIVE_OK) return rrc;
        memset(slot, 0, sizeof(*slot));
        return NVMTL_NATIVE_OK;
    }

    if (slot->cpu_ptr) {
        tr->iokit.unmap_memory(tr->iokit.ctx, tr->conn, bo_handle, slot->cpu_ptr);
        slot->cpu_ptr = NULL;
        slot->cpu_map_bytes = 0ull;
    }

    struct phxn_gem_va v;
    memset(&v, 0, sizeof(v));
    v.handle = bo_handle;
    v.operation = PHX_AMDGPU_VA_OP_UNMAP;
    v.va_address = slot->gpu_va;
    v.map_size = slot->size;
    const int urc = phx_do_call(tr, PHXN_SEL_GEMVA, NULL, 0u, &v, sizeof(v), NULL, NULL, NULL, NULL);
    if (urc != 0) {
        (void)phx_handle_io_error(tr, urc);
        if (tr->quarantined) {
            memset(slot, 0, sizeof(*slot));
            return NVMTL_NATIVE_ERR_DEVICE_LOST;
        }
    }

    const uint64_t in[1] = { (uint64_t)bo_handle };
    const int rc = phx_do_call(tr, PHXN_SEL_BOFREE, in, 1u, NULL, 0u, NULL, NULL, NULL, NULL);
    if (rc != 0) {
        /* The kernel still owns the handle: keep the slot live so destroy()/close retries and never frees twice. */
        return phx_handle_io_error(tr, rc);
    }
    memset(slot, 0, sizeof(*slot));
    return NVMTL_NATIVE_OK;
}

static int tr_op_bo_free(void *ctx, uint32_t bo_handle)
{
    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)ctx;
    if (!tr) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    const int rc = tr_op_bo_free_locked(tr, bo_handle);
    pthread_mutex_unlock(&tr->lock);
    return rc;
}

static int tr_share_iosurface_locked(nvmtl_phx_transport *tr, uint32_t surface_id, uint64_t size,
                                            uint64_t align, uint32_t flags, const nvmtl_native_iosurface_layout *layout,
                                            uint32_t *out_bo_handle, uint64_t *out_gpu_va)
{
    if (!tr || !out_bo_handle || !out_gpu_va || !tr->open) return NVMTL_NATIVE_ERR_INVALID;
    *out_bo_handle = 0u;
    *out_gpu_va = 0ull;
    if (tr->quarantined) {
        tr->stats.post_quarantine_rejects++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (surface_id == 0u || size == 0ull || size > NVMTL_PHX_MAX_BO_BYTES) return NVMTL_NATIVE_ERR_INVALID;
    if ((flags & NVMTL_NATIVE_BO_CPU_MAPPED) != 0u || (flags & NVMTL_NATIVE_BO_IOSURFACE) == 0u)
        return NVMTL_NATIVE_ERR_INVALID;
    if ((flags & ~NVMTL_NATIVE_BO_KNOWN_MASK) != 0u) return NVMTL_NATIVE_ERR_INVALID;
    uint64_t a = align ? align : NVMTL_NATIVE_PAGE_SIZE;
    if (!phx_u64_pow2(a) || a < NVMTL_NATIVE_PAGE_SIZE || a > NVMTL_PHX_MAX_MAP_ALIGN)
        return NVMTL_NATIVE_ERR_INVALID;
    if (size > UINT64_MAX - (a - 1ull)) return NVMTL_NATIVE_ERR_OVERFLOW;
    const uint64_t asize = phx_align_up(size, a);
    if (asize == 0ull || asize > NVMTL_PHX_MAX_BO_BYTES) return NVMTL_NATIVE_ERR_OVERFLOW;
    if (!tr->surfshare_granted) return NVMTL_NATIVE_ERR_UNSUPPORTED;

    const uint64_t cookie = layout ? 0 : phx_find_cookie(tr, surface_id, 0u);
    if (!layout && cookie == 0ull) return NVMTL_NATIVE_ERR_UNSUPPORTED;

    struct phxn_surf_share in;
    struct phxn_surf_share out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.version = PHXN_SURF_SHARE_VERSION;
    in.op = layout ? PHXN_SS_OP_EXPORT : PHXN_SS_OP_IMPORT;
    in.surfaceID = surface_id;
    in.plane = 0u;
    in.flags = PHXN_SS_PERM_READ | PHXN_SS_PERM_WRITE;
    in.cookie = cookie;
    if (layout) {
        in.length = asize;
        in.pitch = layout->pitch;
        in.width = layout->width;
        in.height = layout->height;
        in.format = layout->format;
    }
    size_t outsz = sizeof(out);
    tr->stats.iosurface_import_calls++;
    const int rc = phx_do_call(tr, PHXN_SEL_SURF_SHARE, NULL, 0u, &in, sizeof(in), NULL, NULL, &out, &outsz);
    if (rc != 0) return phx_handle_io_error(tr, rc);
    if (outsz != sizeof(out)) {
        tr->stats.abi_mismatch_rejects++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    if (out.status != NVMTL_PHX_STATUS_OK) return phx_map_phx_status(tr, out.status);

    const uint32_t handle = out.bo_handle;
    if (handle == 0u || handle >= NVMTL_PHX_BO_TABLE_CAP) return NVMTL_NATIVE_ERR_TRANSPORT;
    phx_bo_slot *slot = phx_bo_lookup(tr, handle);
    if (!slot || slot->live) {
        (void)phx_shared_release(tr, handle);
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    if (out.length == 0ull || (out.length & (NVMTL_NATIVE_PAGE_SIZE - 1ull)) != 0ull ||
        (out.offset & (NVMTL_NATIVE_PAGE_SIZE - 1ull)) != 0ull ||
        out.length < asize || out.length > NVMTL_PHX_MAX_BO_BYTES ||
        (layout && (out.offset != 0 || out.length != asize))) {
        (void)phx_shared_release(tr, handle);
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }

    const uint64_t stride_align = a > NVMTL_PHX_VA_STRIDE ? a : NVMTL_PHX_VA_STRIDE;
    const uint64_t va = phx_align_up(tr->low_next, stride_align);
    if (nvmtl_phx_validate_gpu_va(va, out.length, a, tr->desc.va_low_first, tr->desc.va_low_last) !=
        NVMTL_NATIVE_OK) {
        (void)phx_shared_release(tr, handle);
        return NVMTL_NATIVE_ERR_NOMEM;
    }

    /* Shared IOSurface BOs are data-only: map R|W, never executable (the kernel refuses EXEC on Shared). */
    struct phxn_gem_va v;
    memset(&v, 0, sizeof(v));
    v.handle = handle;
    v.operation = PHX_AMDGPU_VA_OP_MAP;
    v.flags = PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE;
    v.va_address = va;
    v.offset_in_bo = 0ull;
    v.map_size = out.length;
    const int mrc = phx_do_call(tr, PHXN_SEL_GEMVA, NULL, 0u, &v, sizeof(v), NULL, NULL, NULL, NULL);
    if (mrc != 0) {
        nvmtl_native_status mst = phx_handle_io_error(tr, mrc);
        if (!tr->quarantined) (void)phx_shared_release(tr, handle);
        return mst;
    }

    memset(slot, 0, sizeof(*slot));
    slot->live = 1u;
    slot->is_shared = 1u;
    slot->flags = flags | NVMTL_NATIVE_BO_IOSURFACE;
    slot->surface_id = surface_id;
    slot->handle = handle;
    slot->gpu_va = va;
    slot->size = out.length;
    slot->align = a;
    slot->cpu_ptr = NULL;
    slot->cpu_map_bytes = 0ull;
    tr->low_next = phx_align_up(va + out.length, NVMTL_PHX_VA_STRIDE);

    *out_bo_handle = handle;
    *out_gpu_va = va;
    return NVMTL_NATIVE_OK;
}

static int tr_op_bo_export_iosurface(void *ctx, uint32_t surface_id, uint64_t size, uint64_t align,
    uint32_t flags, const nvmtl_native_iosurface_layout *layout, uint32_t *handle, uint64_t *va)
{
    nvmtl_phx_transport *tr = ctx;
    if (!tr || !layout) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    const int rc = tr_share_iosurface_locked(tr, surface_id, size, align, flags, layout, handle, va);
    pthread_mutex_unlock(&tr->lock);
    return rc;
}

static int tr_op_bo_import_iosurface(void *ctx, uint32_t surface_id, uint64_t size, uint64_t align,
                                     uint32_t flags, uint32_t *out_bo_handle, uint64_t *out_gpu_va)
{
    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)ctx;
    if (!tr) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    const int rc = tr_share_iosurface_locked(tr, surface_id, size, align, flags, NULL, out_bo_handle, out_gpu_va);
    pthread_mutex_unlock(&tr->lock);
    return rc;
}

static int tr_op_submit_ib_locked(nvmtl_phx_transport *tr, nvmtl_native_queue_kind queue_kind, uint64_t ib_va,
                                  uint32_t ib_dwords, uint64_t fence_va, uint64_t fence_seq,
                                  uint64_t *out_submit_id)
{
    if (!tr || !out_submit_id) return NVMTL_NATIVE_ERR_INVALID;
    *out_submit_id = 0ull;
    if (tr->quarantined) {
        tr->stats.post_quarantine_rejects++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (!tr->open || !tr->submit_capable || (unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT)
        return NVMTL_NATIVE_ERR_INVALID;
    if (ib_dwords == 0u || fence_seq == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (ib_dwords > tr->desc.max_ib_dwords) return NVMTL_NATIVE_ERR_OVERFLOW;
    const uint64_t ib_bytes = (uint64_t)ib_dwords * 4ull;
    if (ib_bytes == 0ull || ib_bytes > NVMTL_PHX_MAX_IB_BYTES) return NVMTL_NATIVE_ERR_OVERFLOW;
    if ((ib_va & 3ull) != 0ull || !nvmtl_native_va_is_canonical_48(ib_va))
        return NVMTL_NATIVE_ERR_INVALID;
    if (!phx_fence_va_ok(fence_va)) return NVMTL_NATIVE_ERR_INVALID;
    if (!phx_va_in_live_bo(tr, ib_va, ib_bytes, 1)) return NVMTL_NATIVE_ERR_INVALID;
    if (!phx_va_in_live_bo(tr, fence_va, 8ull, 0)) return NVMTL_NATIVE_ERR_INVALID;

    struct {
        struct phxn_cs_in h;
        struct phxn_cs_ib ib;
    } req;
    memset(&req, 0, sizeof(req));
    req.h.abi = PHXN_ABI_VERSION;
    req.h.ctx_id = tr->ctx_id[(uint32_t)queue_kind];
    req.h.num_ibs = 1u;
    /* PHXN_CS_HAS_FENCE stays clear: the trailing RELEASE_MEM packet emitted by nvmtl_native_cmdsched writes the
     * per-queue fence_seq directly to fence_va, so the kernel's global ticket must not alias that slot. */
    req.h.flags = 0u;
    req.h.fence_handle = 0u;
    req.h.fence_offset = 0u;
    req.h.reserved = 0ull;
    req.ib.va_start = ib_va;
    req.ib.ib_bytes = (uint32_t)ib_bytes;
    req.ib.ip_type = (queue_kind == NVMTL_NATIVE_QUEUE_GFX) ? PHX_AMDGPU_HW_IP_GFX
                                                            : PHX_AMDGPU_HW_IP_COMPUTE;
    req.ib.ip_instance = 0u;
    req.ib.ring = 0u;

    uint64_t seq = 0ull;
    uint32_t seqn = 1u;
    const int rc = phx_do_call(tr, PHXN_SEL_SUBMIT, NULL, 0u, &req, sizeof(req), &seq, &seqn, NULL, NULL);
    if (rc != 0) return phx_handle_io_error(tr, rc);
    if (seqn != 1u || seq == 0ull || seq == PHXN_SEQ_LAST) {
        tr->stats.abi_mismatch_rejects++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }

    if (queue_kind == NVMTL_NATIVE_QUEUE_GFX) tr->stats.gfx_submits++;
    else tr->stats.compute_submits++;
    phx_record_ticket(tr, (uint32_t)queue_kind, fence_seq, seq);
    *out_submit_id = seq;
    return NVMTL_NATIVE_OK;
}

static int tr_op_submit_ib(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t ib_va,
                           uint32_t ib_dwords, uint64_t fence_va, uint64_t fence_seq,
                           uint64_t *out_submit_id)
{
    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)ctx;
    if (!tr) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    const int rc = tr_op_submit_ib_locked(tr, queue_kind, ib_va, ib_dwords, fence_va, fence_seq, out_submit_id);
    pthread_mutex_unlock(&tr->lock);
    return rc;
}

static int tr_op_query_fence_locked(nvmtl_phx_transport *tr, nvmtl_native_queue_kind queue_kind, uint64_t fence_va,
                                    uint64_t *out_completed_seq)
{
    if (!tr || !out_completed_seq) return NVMTL_NATIVE_ERR_INVALID;
    *out_completed_seq = 0ull;
    if (tr->quarantined) {
        tr->stats.post_quarantine_rejects++;
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (!tr->open || (unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT)
        return NVMTL_NATIVE_ERR_INVALID;
    if (!phx_fence_va_ok(fence_va)) return NVMTL_NATIVE_ERR_INVALID;

    const uint64_t *ptr = phx_fence_mapped_ptr(tr, fence_va);
    if (ptr) {
        const uint64_t observed = __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
        *out_completed_seq = observed;
        return NVMTL_NATIVE_OK;
    }

    /* Fallback when the fence slot has no CPU mapping: ask the kernel about the queue's last ticket. An untouched
     * queue has no ticket and therefore reports zero completed sequence. */
    const uint64_t ticket = tr->last_ticket[(uint32_t)queue_kind];
    if (ticket == 0ull) {
        *out_completed_seq = 0ull;
        return NVMTL_NATIVE_OK;
    }
    const uint64_t in[3] = { ticket, 0ull, 0ull };
    uint64_t out[3] = { 0ull, 0ull, 0ull };
    uint32_t outn = 3u;
    const int rc = phx_do_call(tr, PHXN_SEL_WAITSEQ, in, 3u, NULL, 0u, out, &outn, NULL, NULL);
    if (rc != 0) return phx_handle_io_error(tr, rc);
    if (outn != 3u) {
        tr->stats.abi_mismatch_rejects++;
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    *out_completed_seq = phx_seq_for_retired_ticket(tr, (uint32_t)queue_kind, out[1]);
    return NVMTL_NATIVE_OK;
}

static int tr_op_query_fence(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t fence_va,
                             uint64_t *out_completed_seq)
{
    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)ctx;
    if (!tr) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    const int rc = tr_op_query_fence_locked(tr, queue_kind, fence_va, out_completed_seq);
    pthread_mutex_unlock(&tr->lock);
    return rc;
}

static int tr_op_wait_fence(void *ctx, nvmtl_native_queue_kind queue_kind, uint64_t fence_va,
                            uint64_t target_seq, uint64_t timeout_ns)
{
    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)ctx;
    if (!tr) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    if (!tr->open) {
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (tr->quarantined) {
        tr->stats.post_quarantine_rejects++;
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if ((unsigned)queue_kind >= (unsigned)NVMTL_NATIVE_QUEUE_COUNT || target_seq == 0ull || !phx_fence_va_ok(fence_va)) {
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_INVALID;
    }

    tr->stats.fence_waits++;
    const uint64_t *ptr = phx_fence_mapped_ptr(tr, fence_va);
    const uint64_t ticket = phx_ticket_for_seq(tr, (uint32_t)queue_kind, target_seq);
    if (!ptr && ticket == 0ull) {
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_INVALID;
    }

    const uint64_t start = tr->iokit.monotonic_time_ns(tr->iokit.ctx);
    const uint64_t deadline = (timeout_ns > UINT64_MAX - start) ? UINT64_MAX : start + timeout_ns;

    for (;;) {
        if (!tr->open || tr->quarantined) {
            pthread_mutex_unlock(&tr->lock);
            return NVMTL_NATIVE_ERR_DEVICE_LOST;
        }
        if (ptr) {
            /* Mapped EOP fence slot: the 64-bit value the GPU wrote is authoritative. */
            const uint64_t observed = __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
            if (phx_seq_reached(observed, target_seq)) {
                pthread_mutex_unlock(&tr->lock);
                return NVMTL_NATIVE_OK;
            }
        } else {
            /* Unmapped fence slot (cmdsched ring fence BO): poll the kernel ticket with a zero-timeout probe. */
            const uint64_t in[3] = { ticket, 0ull, 0ull };
            uint64_t out[3] = { 0ull, 0ull, 0ull };
            uint32_t outn = 3u;
            const int rc = phx_do_call(tr, PHXN_SEL_WAITSEQ, in, 3u, NULL, 0u, out, &outn, NULL, NULL);
            if (rc != 0) {
                const int st = (int)phx_handle_io_error(tr, rc);
                pthread_mutex_unlock(&tr->lock);
                return st;
            }
            if (outn != 3u) {
                tr->stats.abi_mismatch_rejects++;
                pthread_mutex_unlock(&tr->lock);
                return NVMTL_NATIVE_ERR_TRANSPORT;
            }
            if (out[0] == 0ull && out[1] >= ticket) {
                pthread_mutex_unlock(&tr->lock);
                return NVMTL_NATIVE_OK;
            }
        }
        const uint64_t now = tr->iokit.monotonic_time_ns(tr->iokit.ctx);
        if (timeout_ns == 0ull || now >= deadline) {
            tr->stats.fence_timeouts++;
            pthread_mutex_unlock(&tr->lock);
            return NVMTL_NATIVE_ERR_TIMEOUT;
        }
        const uint64_t remaining = deadline - now;
        const uint64_t slice = remaining < NVMTL_PHX_WAIT_SLICE_NS ? remaining : NVMTL_PHX_WAIT_SLICE_NS;
        if (ptr) {
            void (*sleep_fn)(void *, uint64_t) = tr->iokit.sleep_ns;
            void *sleep_ctx = tr->iokit.ctx;
            pthread_mutex_unlock(&tr->lock);
            if (sleep_fn) sleep_fn(sleep_ctx, slice);
#ifdef __APPLE__
            else {
                struct timespec ts;
                ts.tv_sec = (time_t)(slice / 1000000000ull);
                ts.tv_nsec = (long)(slice % 1000000000ull);
                (void)nanosleep(&ts, NULL);
            }
#endif
            pthread_mutex_lock(&tr->lock);
            ptr = phx_fence_mapped_ptr(tr, fence_va);
        } else {
            /* Bounded kernel wait slice; the kernel caps this at PHXN_WAIT_CAP_NS (2 s). */
            const uint64_t in[3] = { ticket, slice, 0ull };
            uint64_t out[3] = { 0ull, 0ull, 0ull };
            uint32_t outn = 3u;
            const int rc = phx_do_call(tr, PHXN_SEL_WAITSEQ, in, 3u, NULL, 0u, out, &outn, NULL, NULL);
            if (rc != 0) {
                const int st = (int)phx_handle_io_error(tr, rc);
                pthread_mutex_unlock(&tr->lock);
                return st;
            }
            if (outn != 3u) {
                tr->stats.abi_mismatch_rejects++;
                pthread_mutex_unlock(&tr->lock);
                return NVMTL_NATIVE_ERR_TRANSPORT;
            }
            if (out[0] == 0ull && out[1] >= ticket) {
                pthread_mutex_unlock(&tr->lock);
                return NVMTL_NATIVE_OK;
            }
        }
    }
}

static int tr_op_query_device_caps(void *ctx, nvmtl_native_device_caps *out_caps)
{
    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)ctx;
    if (!tr || !out_caps) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    if (tr->quarantined) {
        tr->stats.post_quarantine_rejects++;
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    const nvmtl_phxbringup_transport_desc desc = tr->desc;
    pthread_mutex_unlock(&tr->lock);
    return (int)nvmtl_phxbringup_desc_to_caps(&desc, out_caps);
}

static int tr_op_reset_or_quarantine(void *ctx, nvmtl_native_queue_kind queue_kind, uint32_t reason_code)
{
    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)ctx;
    if (!tr) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    tr->quarantined = 1;
    tr->stats.quarantine_trips++;
    tr->last_fault_queue = (uint32_t)queue_kind;
    tr->last_fault_reason = reason_code;
    pthread_mutex_unlock(&tr->lock);
    return NVMTL_NATIVE_OK;
}

/* ---- Lifecycle ------------------------------------------------------------------------------------------------- */

void nvmtl_phx_transport_config_init(nvmtl_phx_transport_config *cfg, nvmtl_phx_iokit_ops iokit)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->iokit = iokit;
    cfg->cu_count = NVMTL_NATIVE_GFX1103_CU_COUNT;
    cfg->supports_wave64 = 1u;
}

static int phx_iokit_ops_complete(const nvmtl_phx_iokit_ops *io)
{
    return io && io->open_service && io->close_service && io->call_method && io->map_memory &&
           io->unmap_memory && io->monotonic_time_ns;
}

static nvmtl_native_status phx_transport_create_impl(const nvmtl_phx_transport_config *cfg,
                                                     int owns_conn,
                                                     int submit_capable,
                                                     uint64_t va_low_base_override,
                                                     nvmtl_phx_transport **out_tr)
{
    if (out_tr) *out_tr = NULL;
    if (!cfg || !out_tr) return NVMTL_NATIVE_ERR_INVALID;
    if (!phx_iokit_ops_complete(&cfg->iokit)) {
        if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 0u; cfg->bootstrap_diag->status = NVMTL_NATIVE_ERR_INVALID; }
        return NVMTL_NATIVE_ERR_INVALID;
    }
    if (nvmtl_phx_iokit_ops_is_system(&cfg->iokit)) {
        if (!cfg->allow_system_iokit || !nvmtl_phx_iokit_system_is_enabled()) {
            if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 0u; cfg->bootstrap_diag->status = NVMTL_NATIVE_ERR_UNSUPPORTED; }
            return NVMTL_NATIVE_ERR_UNSUPPORTED;
        }
    }
    if (cfg->bootstrap_diag) memset(cfg->bootstrap_diag, 0, sizeof(*cfg->bootstrap_diag));
    const uint32_t cu_count = cfg->cu_count ? cfg->cu_count : NVMTL_NATIVE_GFX1103_CU_COUNT;
    if (cu_count == 0u || cu_count > 256u) { if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 0u; cfg->bootstrap_diag->status = NVMTL_NATIVE_ERR_INVALID; } return NVMTL_NATIVE_ERR_INVALID; }
    if (cfg->supports_wave64 > 1u) { if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 0u; cfg->bootstrap_diag->status = NVMTL_NATIVE_ERR_INVALID; } return NVMTL_NATIVE_ERR_INVALID; }
    const uint32_t wave64 = cfg->supports_wave64 ? cfg->supports_wave64 : 1u;

    nvmtl_phx_transport *tr = (nvmtl_phx_transport *)calloc(1u, sizeof(*tr));
    if (!tr) return NVMTL_NATIVE_ERR_NOMEM;
    if (pthread_mutex_init(&tr->lock, NULL) != 0) {
        free(tr);
        return NVMTL_NATIVE_ERR_NOMEM;
    }
    tr->iokit = cfg->iokit;
    if (cfg->bootstrap_diag) {
        memset(cfg->bootstrap_diag, 0, sizeof(*cfg->bootstrap_diag));
        cfg->bootstrap_diag->stage = 1u;
    }
    tr->owns_conn = owns_conn ? 1 : 0;
    tr->borrowed_conn = tr->owns_conn ? 0 : 1;
    tr->submit_capable = submit_capable ? 1 : 0;
    tr->bo_capacity = NVMTL_PHX_BO_TABLE_CAP;
    tr->bos = (phx_bo_slot *)calloc((size_t)tr->bo_capacity, sizeof(*tr->bos));
    if (!tr->bos) {
        pthread_mutex_destroy(&tr->lock);
        free(tr);
        return NVMTL_NATIVE_ERR_NOMEM;
    }

    if (cfg->bootstrap_diag) cfg->bootstrap_diag->stage = 1u;
    int rc = NVMTL_PHX_IO_NO_DEVICE;
    if (cfg->preferred_service_port != 0ull && tr->iokit.open_service_port) {
        if (cfg->bootstrap_diag) cfg->bootstrap_diag->open_path = 1u;
        rc = tr->iokit.open_service_port(tr->iokit.ctx, cfg->preferred_service_port,
                                         PHXN_UC_TYPE, &tr->conn);
        if (rc != 0 && (rc == NVMTL_PHX_IO_UNSUPPORTED || rc == NVMTL_PHX_IO_NOT_FOUND ||
                        rc == NVMTL_PHX_IO_NO_DEVICE)) {
            if (cfg->bootstrap_diag) cfg->bootstrap_diag->open_path = 2u;
            rc = tr->iokit.open_service(tr->iokit.ctx, PHXN_UC_TYPE, &tr->conn);
        }
    } else {
        if (cfg->bootstrap_diag) cfg->bootstrap_diag->open_path = 2u;
        rc = tr->iokit.open_service(tr->iokit.ctx, PHXN_UC_TYPE, &tr->conn);
    }
    if (rc != 0 || tr->conn == 0ull) {
        if (cfg->bootstrap_diag) {
            cfg->bootstrap_diag->status = rc;
            cfg->bootstrap_diag->kern_return = rc;
        }
        free(tr->bos);
        pthread_mutex_destroy(&tr->lock);
        free(tr);
        return phx_map_io_error(rc != 0 ? rc : NVMTL_PHX_IO_NOT_OPEN, NULL);
    }
    tr->open = 1;

    nvmtl_native_status fail_st = NVMTL_NATIVE_ERR_TRANSPORT;

    /* 1. HELLO handshake (ABI 1.12 + SURFSHARE capability request). */
    const uint64_t hello_in[2] = { (uint64_t)PHXN_ABI_VERSION,
                                   (uint64_t)(PHXN_HELLO_F_MINOR | PHXN_HELLO_F_SURFSHARE) };
    uint64_t hello_out[4] = { 0ull, 0ull, 0ull, 0ull };
    uint32_t hello_n = 4u;
    rc = phx_do_call(tr, PHXN_SEL_HELLO, hello_in, 2u, NULL, 0u, hello_out, &hello_n, NULL, NULL);
    if (rc != 0) {
        if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 2u; cfg->bootstrap_diag->status = rc; cfg->bootstrap_diag->kern_return = rc; }
        fail_st = phx_handle_io_error(tr, rc);
        goto fail;
    }
    if (hello_n != 4u) {
        if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 3u; cfg->bootstrap_diag->status = NVMTL_NATIVE_ERR_TRANSPORT; cfg->bootstrap_diag->mismatch_mask = 1u; }
        tr->stats.abi_mismatch_rejects++;
        fail_st = NVMTL_NATIVE_ERR_TRANSPORT;
        goto fail;
    }
    nvmtl_native_status vrc = nvmtl_phx_parse_hello(hello_out, &tr->hs);
    if (vrc != NVMTL_NATIVE_OK) {
        if (cfg->bootstrap_diag) {
            cfg->bootstrap_diag->stage = 4u;
            cfg->bootstrap_diag->status = vrc;
            cfg->bootstrap_diag->observed_abi_version = (uint32_t)(hello_out[0] & 0xffu);
            cfg->bootstrap_diag->observed_abi_minor = (uint32_t)((hello_out[0] >> 16) & 0xffffu);
            cfg->bootstrap_diag->observed_kext_build = (uint32_t)hello_out[1];
            cfg->bootstrap_diag->observed_max_ibs = (uint32_t)hello_out[2];
            cfg->bootstrap_diag->observed_vmid = (uint32_t)hello_out[3];
            cfg->bootstrap_diag->mismatch_mask = 2u;
        }
        tr->stats.abi_mismatch_rejects++;
        fail_st = vrc;
        goto fail;
    }
    tr->surfshare_granted = (tr->hs.hello_flags & PHXN_HELLO_F_SURFSHARE) ? 1u : 0u;

    /* 2. QUERYINFO (192-byte struct snapshot, exact size). */
    struct phxn_info raw_info;
    memset(&raw_info, 0, sizeof(raw_info));
    size_t info_sz = sizeof(raw_info);
    rc = phx_do_call(tr, PHXN_SEL_QUERYINFO, NULL, 0u, NULL, 0u, NULL, NULL, &raw_info, &info_sz);
    if (rc != 0) {
        if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 5u; cfg->bootstrap_diag->status = rc; cfg->bootstrap_diag->kern_return = rc; }
        fail_st = phx_handle_io_error(tr, rc);
        goto fail;
    }
    if (info_sz != sizeof(raw_info)) {
        if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 6u; cfg->bootstrap_diag->status = NVMTL_NATIVE_ERR_TRANSPORT; cfg->bootstrap_diag->mismatch_mask = 4u; }
        tr->stats.abi_mismatch_rejects++;
        fail_st = NVMTL_NATIVE_ERR_TRANSPORT;
        goto fail;
    }
    if (raw_info.abi_version != PHXN_ABI_VERSION || raw_info.kext_build != NVMTL_PHXN_KEXT_BUILD ||
        raw_info.vmid != PHXN_VMID || raw_info.max_ibs != PHXN_MAX_IBS ||
        raw_info.reserved[2] != PHXN_ABI_MINOR ||
        (raw_info.flags & ~(uint32_t)NVMTL_PHX_INFO_KNOWN_FLAGS) != 0u) {
        if (cfg->bootstrap_diag) {
            cfg->bootstrap_diag->stage = 7u;
            cfg->bootstrap_diag->status = NVMTL_NATIVE_ERR_UNSUPPORTED;
            cfg->bootstrap_diag->observed_abi_version = raw_info.abi_version;
            cfg->bootstrap_diag->observed_abi_minor = raw_info.reserved[2];
            cfg->bootstrap_diag->observed_kext_build = raw_info.kext_build;
            cfg->bootstrap_diag->observed_max_ibs = raw_info.max_ibs;
            cfg->bootstrap_diag->observed_vmid = raw_info.vmid;
            cfg->bootstrap_diag->observed_flags = raw_info.flags;
            cfg->bootstrap_diag->mismatch_mask =
                (raw_info.abi_version != PHXN_ABI_VERSION ? 0x10u : 0u) |
                (raw_info.kext_build != NVMTL_PHXN_KEXT_BUILD ? 0x20u : 0u) |
                (raw_info.reserved[2] != PHXN_ABI_MINOR ? 0x40u : 0u) |
                (raw_info.max_ibs != PHXN_MAX_IBS ? 0x80u : 0u) |
                (raw_info.vmid != PHXN_VMID ? 0x100u : 0u) |
                ((raw_info.flags & ~(uint32_t)NVMTL_PHX_INFO_KNOWN_FLAGS) != 0u ? 0x200u : 0u);
        }
        tr->stats.abi_mismatch_rejects++;
        fail_st = NVMTL_NATIVE_ERR_UNSUPPORTED;
        goto fail;
    }
    nvmtl_phxn_info minfo;
    memset(&minfo, 0, sizeof(minfo));
    memcpy(&minfo, &raw_info, sizeof(minfo));
    nvmtl_phxbringup_transport_desc desc;
    vrc = nvmtl_phxbringup_desc_from_info(&desc, &minfo, cu_count, 1u, wave64);
    if (vrc != NVMTL_NATIVE_OK) {
        if (cfg->bootstrap_diag) { cfg->bootstrap_diag->stage = 8u; cfg->bootstrap_diag->status = vrc; cfg->bootstrap_diag->mismatch_mask |= 0x400u; }
        tr->stats.abi_mismatch_rejects++;
        fail_st = vrc;
        goto fail;
    }
    if (desc.va_low_first == 0ull || (desc.va_low_first & (NVMTL_NATIVE_PAGE_SIZE - 1ull)) != 0ull) {
        /* A misaligned/absent low VA window cannot anchor deterministic 48-bit BO placement. */
        tr->stats.abi_mismatch_rejects++;
        fail_st = NVMTL_NATIVE_ERR_INVALID;
        goto fail;
    }
    tr->desc = desc;
    tr->info = minfo;
    if (cfg->bootstrap_diag) {
        cfg->bootstrap_diag->observed_abi_version = raw_info.abi_version;
        cfg->bootstrap_diag->observed_abi_minor = raw_info.reserved[2];
        cfg->bootstrap_diag->observed_kext_build = raw_info.kext_build;
        cfg->bootstrap_diag->observed_max_ibs = raw_info.max_ibs;
        cfg->bootstrap_diag->observed_vmid = raw_info.vmid;
        cfg->bootstrap_diag->observed_flags = raw_info.flags;
        cfg->bootstrap_diag->status = 0;
        cfg->bootstrap_diag->kern_return = 0;
    }
    if (va_low_base_override != 0ull) {
        const uint64_t base = phx_align_up(va_low_base_override, NVMTL_PHX_VA_STRIDE);
        if (base < desc.va_low_first || base > desc.va_low_last) {
            fail_st = NVMTL_NATIVE_ERR_INVALID;
            goto fail;
        }
        tr->low_next = base;
    } else if (!tr->owns_conn && tr->submit_capable) {
        /* Carve the top quarter (3/4 span) of the low VA window for the shared-submit unified bus
         * transport on g_native_phxn so it stays disjoint from both g_native_phxn's bump allocator
         * (va_low_first) and borrowed IOSurface mappings (va_low_first + span/2). */
        const uint64_t span = desc.va_low_last - desc.va_low_first;
        const uint64_t q3 = phx_align_up(desc.va_low_first + ((span / 4ull) * 3ull), NVMTL_PHX_VA_STRIDE);
        tr->low_next = (q3 >= desc.va_low_first && q3 <= desc.va_low_last)
                           ? q3
                           : phx_align_up(desc.va_low_first, NVMTL_PHX_VA_STRIDE);
    } else if (!tr->owns_conn) {
        /* Carve the upper half of the low VA window so shared IOSurface mappings on a borrowed
         * connection never collide with the owner's low-window bump allocator at va_low_first. */
        const uint64_t span = desc.va_low_last - desc.va_low_first;
        const uint64_t half = phx_align_up(desc.va_low_first + (span / 2ull), NVMTL_PHX_VA_STRIDE);
        tr->low_next = (half >= desc.va_low_first && half <= desc.va_low_last)
                           ? half
                           : phx_align_up(desc.va_low_first, NVMTL_PHX_VA_STRIDE);
    } else {
        tr->low_next = phx_align_up(desc.va_low_first, NVMTL_PHX_VA_STRIDE);
    }
    if (tr->low_next > desc.va_low_last) {
        tr->stats.abi_mismatch_rejects++;
        fail_st = NVMTL_NATIVE_ERR_INVALID;
        goto fail;
    }

    /* 3. Allocate one context per hardware queue (GFX + Compute) for submit-capable transports. */
    if (tr->submit_capable) {
        for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
            uint32_t cid = 0u;
            vrc = phx_ctx_alloc(tr, &cid);
            if (vrc != NVMTL_NATIVE_OK) {
                fail_st = vrc;
                goto fail;
            }
            tr->ctx_id[qi] = cid;
        }
    }

    *out_tr = tr;
    if (cfg->bootstrap_diag) cfg->bootstrap_diag->stage = 9u;
    return NVMTL_NATIVE_OK;

fail:
    if (cfg->bootstrap_diag && cfg->bootstrap_diag->status == 0)
        cfg->bootstrap_diag->status = fail_st;
    if (tr->submit_capable) {
        for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
            if (tr->ctx_id[qi] != 0u) {
                phx_ctx_free(tr, tr->ctx_id[qi]);
                tr->ctx_id[qi] = 0u;
            }
        }
    }
    if (tr->owns_conn) {
        tr->iokit.close_service(tr->iokit.ctx, tr->conn);
    }
    tr->conn = 0ull;
    tr->open = 0;
    free(tr->bos);
    pthread_mutex_destroy(&tr->lock);
    free(tr);
    return fail_st;
}

nvmtl_native_status nvmtl_phx_transport_create(const nvmtl_phx_transport_config *cfg,
                                               nvmtl_phx_transport **out_tr)
{
    return phx_transport_create_impl(cfg, 1, 1, 0ull, out_tr);
}

nvmtl_native_status nvmtl_phx_transport_create_borrowed_with_ops(const nvmtl_phx_transport_config *cfg,
                                                                 uint64_t va_low_base_override,
                                                                 nvmtl_phx_transport **out_tr)
{
    return phx_transport_create_impl(cfg, 0, 0, va_low_base_override, out_tr);
}

nvmtl_native_status nvmtl_phx_transport_create_shared_submit_with_ops(const nvmtl_phx_transport_config *cfg,
                                                                      uint64_t va_low_base_override,
                                                                      nvmtl_phx_transport **out_tr)
{
    return phx_transport_create_impl(cfg, 0, 1, va_low_base_override, out_tr);
}

void nvmtl_phx_transport_destroy(nvmtl_phx_transport *tr)
{
    if (!tr) return;
    pthread_mutex_lock(&tr->lock);
    if (tr->open && !tr->quarantined && tr->bos) {
        for (uint32_t h = 1u; h < tr->bo_capacity; h++) {
            if (!tr->bos[h].live) continue;
            if (tr->bos[h].is_shared) {
                (void)phx_shared_release(tr, h);
                tr->bos[h].live = 0u;
            } else {
                if (tr->bos[h].cpu_ptr) {
                    tr->iokit.unmap_memory(tr->iokit.ctx, tr->conn, h, tr->bos[h].cpu_ptr);
                    tr->bos[h].cpu_ptr = NULL;
                }
                struct phxn_gem_va v;
                memset(&v, 0, sizeof(v));
                v.handle = h;
                v.operation = PHX_AMDGPU_VA_OP_UNMAP;
                v.va_address = tr->bos[h].gpu_va;
                v.map_size = tr->bos[h].size;
                (void)phx_do_call(tr, PHXN_SEL_GEMVA, NULL, 0u, &v, sizeof(v), NULL, NULL, NULL, NULL);
                const uint64_t in[1] = { (uint64_t)h };
                (void)phx_do_call(tr, PHXN_SEL_BOFREE, in, 1u, NULL, 0u, NULL, NULL, NULL, NULL);
                tr->bos[h].live = 0u;
            }
        }
    }
    if (tr->open) {
        if (tr->submit_capable) {
            for (uint32_t qi = 0u; qi < (uint32_t)NVMTL_NATIVE_QUEUE_COUNT; qi++) {
                if (tr->ctx_id[qi] != 0u) {
                    phx_ctx_free(tr, tr->ctx_id[qi]);
                    tr->ctx_id[qi] = 0u;
                }
            }
        }
        if (tr->owns_conn) {
            tr->iokit.close_service(tr->iokit.ctx, tr->conn);
        }
        tr->conn = 0ull;
        tr->open = 0;
    }
    free(tr->bos);
    tr->bos = NULL;
    pthread_mutex_unlock(&tr->lock);
    pthread_mutex_destroy(&tr->lock);
    memset(tr, 0, sizeof(*tr));
    free(tr);
}

nvmtl_native_transport_ops nvmtl_phx_transport_ops(nvmtl_phx_transport *tr)
{
    nvmtl_native_transport_ops ops;
    memset(&ops, 0, sizeof(ops));
    if (!tr) return ops;
    ops.bo_alloc = tr_op_bo_alloc;
    ops.bo_free = tr_op_bo_free;
    ops.bo_import_iosurface = tr_op_bo_import_iosurface;
    ops.bo_export_iosurface = tr_op_bo_export_iosurface;
    ops.submit_ib = tr_op_submit_ib;
    ops.query_fence = tr_op_query_fence;
    ops.wait_fence = tr_op_wait_fence;
    ops.query_device_caps = tr_op_query_device_caps;
    ops.reset_or_quarantine = tr_op_reset_or_quarantine;
    ops.ctx = tr;
    return ops;
}

nvmtl_native_status nvmtl_phx_transport_desc(const nvmtl_phx_transport *tr,
                                             nvmtl_phxbringup_transport_desc *out_desc)
{
    if (!tr || !out_desc) return NVMTL_NATIVE_ERR_INVALID;
    nvmtl_phx_transport *mtr = (nvmtl_phx_transport *)tr;
    pthread_mutex_lock(&mtr->lock);
    *out_desc = mtr->desc;
    pthread_mutex_unlock(&mtr->lock);
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_phx_transport_query_info(nvmtl_phx_transport *tr, nvmtl_phxn_info *out_info)
{
    if (!tr || !out_info) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    if (tr->quarantined) {
        tr->stats.post_quarantine_rejects++;
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_DEVICE_LOST;
    }
    if (!tr->open) {
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_INVALID;
    }
    struct phxn_info raw;
    memset(&raw, 0, sizeof(raw));
    size_t outsz = sizeof(raw);
    const int rc = phx_do_call(tr, PHXN_SEL_QUERYINFO, NULL, 0u, NULL, 0u, NULL, NULL, &raw, &outsz);
    if (rc != 0) {
        const nvmtl_native_status st = phx_handle_io_error(tr, rc);
        pthread_mutex_unlock(&tr->lock);
        return st;
    }
    if (outsz != sizeof(raw)) {
        tr->stats.abi_mismatch_rejects++;
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_TRANSPORT;
    }
    if (raw.abi_version != PHXN_ABI_VERSION || raw.kext_build != NVMTL_PHXN_KEXT_BUILD ||
        raw.vmid != PHXN_VMID || raw.max_ibs != PHXN_MAX_IBS ||
        raw.reserved[2] != PHXN_ABI_MINOR) {
        tr->stats.abi_mismatch_rejects++;
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    }
    memset(out_info, 0, sizeof(*out_info));
    memcpy(out_info, &raw, sizeof(*out_info));
    pthread_mutex_unlock(&tr->lock);
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_phx_transport_verify_abi(nvmtl_phx_transport *tr,
                                                   nvmtl_phx_abi_report *out_report)
{
    nvmtl_phx_abi_report rep;
    memset(&rep, 0, sizeof(rep));
    rep.expected_abi_version = PHXN_ABI_VERSION;
    rep.expected_abi_minor = PHXN_ABI_MINOR;
    rep.expected_kext_build = NVMTL_PHXN_KEXT_BUILD;
    rep.expected_max_ibs = PHXN_MAX_IBS;
    rep.expected_vmid = PHXN_VMID;
    rep.selector_table_ok = (uint32_t)(phx_selector_table_ok() ? 1 : 0);
    rep.struct_layouts_ok = (uint32_t)(phx_struct_layouts_ok() ? 1 : 0);
    rep.abi_fingerprint = phx_abi_fingerprint();

    nvmtl_native_status st = NVMTL_NATIVE_OK;
    if (!rep.selector_table_ok || !rep.struct_layouts_ok) st = NVMTL_NATIVE_ERR_TRANSPORT;

    if (tr) {
        pthread_mutex_lock(&tr->lock);
        rep.observed_abi_version = tr->hs.abi_version;
        rep.observed_abi_minor = tr->hs.abi_minor;
        rep.observed_kext_build = tr->hs.kext_build;
        rep.observed_max_ibs = tr->hs.max_ibs;
        rep.observed_vmid = tr->hs.vmid;
        rep.surfshare_granted = tr->surfshare_granted;
        nvmtl_native_status hst = nvmtl_phx_verify_handshake(&tr->hs);
        if (hst != NVMTL_NATIVE_OK) {
            tr->stats.abi_mismatch_rejects++;
            if (st == NVMTL_NATIVE_OK) st = hst;
        } else if (rep.selector_table_ok && rep.struct_layouts_ok) {
            rep.handshake_ok = 1u;
        }
        pthread_mutex_unlock(&tr->lock);
    }
    if (out_report) *out_report = rep;
    return st;
}

nvmtl_native_status nvmtl_phx_transport_register_surface_cookie(nvmtl_phx_transport *tr,
                                                                uint32_t surface_id, uint32_t plane,
                                                                uint64_t cookie)
{
    if (!tr || surface_id == 0u || plane != 0u || cookie == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    int free_idx = -1;
    for (uint32_t i = 0u; i < NVMTL_PHX_COOKIE_CAP; i++) {
        if (tr->cookies[i].used && tr->cookies[i].surface_id == surface_id &&
            tr->cookies[i].plane == plane) {
            tr->cookies[i].cookie = cookie;
            pthread_mutex_unlock(&tr->lock);
            return NVMTL_NATIVE_OK;
        }
        if (!tr->cookies[i].used && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx < 0) {
        pthread_mutex_unlock(&tr->lock);
        return NVMTL_NATIVE_ERR_NOMEM;
    }
    tr->cookies[free_idx].used = 1;
    tr->cookies[free_idx].surface_id = surface_id;
    tr->cookies[free_idx].plane = plane;
    tr->cookies[free_idx].cookie = cookie;
    pthread_mutex_unlock(&tr->lock);
    return NVMTL_NATIVE_OK;
}

nvmtl_native_status nvmtl_phx_transport_unregister_surface_cookie(nvmtl_phx_transport *tr,
                                                                  uint32_t surface_id, uint32_t plane)
{
    if (!tr || surface_id == 0u || plane != 0u) return NVMTL_NATIVE_ERR_INVALID;
    pthread_mutex_lock(&tr->lock);
    for (uint32_t i = 0u; i < NVMTL_PHX_COOKIE_CAP; i++) {
        if (tr->cookies[i].used && tr->cookies[i].surface_id == surface_id &&
            tr->cookies[i].plane == plane) {
            memset(&tr->cookies[i], 0, sizeof(tr->cookies[i]));
            break;
        }
    }
    pthread_mutex_unlock(&tr->lock);
    return NVMTL_NATIVE_OK;
}

void nvmtl_phx_transport_get_stats(const nvmtl_phx_transport *tr, nvmtl_phx_transport_stats *out_stats)
{
    if (!out_stats) return;
    if (!tr) {
        memset(out_stats, 0, sizeof(*out_stats));
        return;
    }
    nvmtl_phx_transport *mtr = (nvmtl_phx_transport *)tr;
    pthread_mutex_lock(&mtr->lock);
    *out_stats = mtr->stats;
    pthread_mutex_unlock(&mtr->lock);
}

int nvmtl_phx_transport_is_quarantined(const nvmtl_phx_transport *tr)
{
    if (!tr) return 0;
    nvmtl_phx_transport *mtr = (nvmtl_phx_transport *)tr;
    pthread_mutex_lock(&mtr->lock);
    const int q = mtr->quarantined;
    pthread_mutex_unlock(&mtr->lock);
    return q;
}

/* ---- macOS system IOKit implementation (explicit opt-in only) -------------------------------------------------- */

static int g_phx_system_enabled = 0;

void nvmtl_phx_iokit_system_set_enabled(int enabled)
{
    g_phx_system_enabled = enabled ? 1 : 0;
}

int nvmtl_phx_iokit_system_is_enabled(void)
{
    return g_phx_system_enabled;
}

#ifdef __APPLE__

/* Lock our mirrored wire codes against the SDK's IOKit headers. */
NVMTL_NATIVE_ABI_ASSERT(kIOReturnSuccess == 0, "kIOReturnSuccess");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnError == NVMTL_PHX_IO_ERROR, "kIOReturnError");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnNoMemory == NVMTL_PHX_IO_NO_MEMORY, "kIOReturnNoMemory");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnNoResources == NVMTL_PHX_IO_NO_RESOURCES, "kIOReturnNoResources");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnNoDevice == NVMTL_PHX_IO_NO_DEVICE, "kIOReturnNoDevice");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnNotPrivileged == NVMTL_PHX_IO_NOT_PRIVILEGED, "kIOReturnNotPrivileged");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnBadArgument == NVMTL_PHX_IO_BAD_ARGUMENT, "kIOReturnBadArgument");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnUnsupported == NVMTL_PHX_IO_UNSUPPORTED, "kIOReturnUnsupported");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnNotOpen == NVMTL_PHX_IO_NOT_OPEN, "kIOReturnNotOpen");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnBusy == NVMTL_PHX_IO_BUSY, "kIOReturnBusy");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnTimeout == NVMTL_PHX_IO_TIMEOUT, "kIOReturnTimeout");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnNotReady == NVMTL_PHX_IO_NOT_READY, "kIOReturnNotReady");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnAborted == NVMTL_PHX_IO_ABORTED, "kIOReturnAborted");
NVMTL_NATIVE_ABI_ASSERT(kIOReturnNotFound == NVMTL_PHX_IO_NOT_FOUND, "kIOReturnNotFound");
NVMTL_NATIVE_ABI_ASSERT(KERN_INVALID_ARGUMENT == NVMTL_PHX_KR_INVALID_ARGUMENT, "KERN_INVALID_ARGUMENT");
NVMTL_NATIVE_ABI_ASSERT(KERN_RESOURCE_SHORTAGE == NVMTL_PHX_KR_RESOURCE_SHORTAGE, "KERN_RESOURCE_SHORTAGE");
NVMTL_NATIVE_ABI_ASSERT(KERN_ABORTED == NVMTL_PHX_KR_ABORTED, "KERN_ABORTED");
NVMTL_NATIVE_ABI_ASSERT(KERN_NOT_SUPPORTED == NVMTL_PHX_KR_NOT_SUPPORTED, "KERN_NOT_SUPPORTED");

static int sys_open_service(void *ctx, uint32_t uc_type, uint64_t *out_conn)
{
    (void)ctx;
    if (!out_conn) return NVMTL_PHX_IO_BAD_ARGUMENT;
    *out_conn = 0ull;
    if (!g_phx_system_enabled) return NVMTL_PHX_IO_NOT_OPEN; /* explicit opt-in required */
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) return NVMTL_PHX_IO_NO_DEVICE;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), uc_type, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL)
        return kr != KERN_SUCCESS ? (int)kr : NVMTL_PHX_IO_ERROR;
    *out_conn = (uint64_t)conn;
    return NVMTL_PHX_IO_SUCCESS;
}

static int sys_open_service_port(void *ctx, uint64_t service_port, uint32_t uc_type,
                                 uint64_t *out_conn)
{
    (void)ctx;
    if (!out_conn || service_port == 0ull) return NVMTL_PHX_IO_BAD_ARGUMENT;
    *out_conn = 0ull;
    if (!g_phx_system_enabled) return NVMTL_PHX_IO_NOT_OPEN;
    io_connect_t conn = IO_OBJECT_NULL;
    const kern_return_t kr = IOServiceOpen((io_service_t)service_port, mach_task_self(),
                                           uc_type, &conn);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL)
        return kr != KERN_SUCCESS ? (int)kr : NVMTL_PHX_IO_ERROR;
    *out_conn = (uint64_t)conn;
    return NVMTL_PHX_IO_SUCCESS;
}

static void sys_close_service(void *ctx, uint64_t conn)
{
    (void)ctx;
    if (conn != 0ull) (void)IOServiceClose((io_connect_t)conn);
}

static int sys_call_method(void *ctx, uint64_t conn, uint32_t selector, nvmtl_phx_call *call)
{
    (void)ctx;
    if (!call || conn == 0ull) return NVMTL_PHX_IO_NOT_OPEN;
    uint32_t scalar_out_count = call->scalar_out_capacity;
    size_t struct_out_size = call->struct_out_capacity;
    uint64_t *scalar_out = (call->scalar_out && scalar_out_count) ? call->scalar_out : NULL;
    uint32_t *scalar_out_ptr = scalar_out ? &scalar_out_count : NULL;
    void *struct_out = (call->struct_out && struct_out_size) ? call->struct_out : NULL;
    size_t *struct_out_ptr = struct_out ? &struct_out_size : NULL;
    const kern_return_t kr = IOConnectCallMethod(
        (io_connect_t)conn, selector,
        (call->scalar_in_count && call->scalar_in) ? call->scalar_in : NULL, call->scalar_in_count,
        (call->struct_in_size && call->struct_in) ? call->struct_in : NULL, call->struct_in_size,
        scalar_out, scalar_out_ptr, struct_out, struct_out_ptr);
    if (call->scalar_out_count) *call->scalar_out_count = scalar_out_ptr ? scalar_out_count : 0u;
    if (call->struct_out_size) *call->struct_out_size = struct_out_ptr ? struct_out_size : 0u;
    return (int)kr;
}

static int sys_map_memory(void *ctx, uint64_t conn, uint32_t memory_type, void **out_ptr, uint64_t *out_size)
{
    (void)ctx;
    if (!out_ptr || !out_size || conn == 0ull) return NVMTL_PHX_IO_BAD_ARGUMENT;
    *out_ptr = NULL;
    *out_size = 0ull;
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    const kern_return_t kr = IOConnectMapMemory64((io_connect_t)conn, memory_type, mach_task_self(),
                                                  &addr, &size, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) return (int)kr;
    *out_ptr = (void *)(uintptr_t)addr;
    *out_size = (uint64_t)size;
    return NVMTL_PHX_IO_SUCCESS;
}

static void sys_unmap_memory(void *ctx, uint64_t conn, uint32_t memory_type, void *ptr)
{
    (void)ctx;
    if (conn == 0ull || !ptr) return;
    (void)IOConnectUnmapMemory64((io_connect_t)conn, memory_type, mach_task_self(),
                                 (mach_vm_address_t)(uintptr_t)ptr);
}

static uint64_t sys_monotonic_time_ns(void *ctx)
{
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ull;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sys_sleep_ns(void *ctx, uint64_t ns)
{
    (void)ctx;
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    (void)nanosleep(&ts, NULL);
}

static const nvmtl_phx_iokit_ops g_phx_system_iokit_ops = {
    sys_open_service_port,
    sys_open_service,
    sys_close_service,
    sys_call_method,
    sys_map_memory,
    sys_unmap_memory,
    sys_monotonic_time_ns,
    sys_sleep_ns,
    NULL,
};

#else /* !__APPLE__ */

static int sys_open_service(void *ctx, uint32_t uc_type, uint64_t *out_conn)
{
    (void)ctx; (void)uc_type;
    if (out_conn) *out_conn = 0ull;
    return NVMTL_PHX_IO_UNSUPPORTED;
}
static void sys_close_service(void *ctx, uint64_t conn) { (void)ctx; (void)conn; }
static int sys_call_method(void *ctx, uint64_t conn, uint32_t selector, nvmtl_phx_call *call)
{
    (void)ctx; (void)conn; (void)selector; (void)call;
    return NVMTL_PHX_IO_UNSUPPORTED;
}
static int sys_map_memory(void *ctx, uint64_t conn, uint32_t memory_type, void **out_ptr, uint64_t *out_size)
{
    (void)ctx; (void)conn; (void)memory_type;
    if (out_ptr) *out_ptr = NULL;
    if (out_size) *out_size = 0ull;
    return NVMTL_PHX_IO_UNSUPPORTED;
}
static void sys_unmap_memory(void *ctx, uint64_t conn, uint32_t memory_type, void *ptr)
{
    (void)ctx; (void)conn; (void)memory_type; (void)ptr;
}
static uint64_t sys_monotonic_time_ns(void *ctx) { (void)ctx; return 0ull; }

static const nvmtl_phx_iokit_ops g_phx_system_iokit_ops = {
    NULL,
    sys_open_service,
    sys_close_service,
    sys_call_method,
    sys_map_memory,
    sys_unmap_memory,
    sys_monotonic_time_ns,
    NULL,
    NULL,
};

#endif /* __APPLE__ */

const nvmtl_phx_iokit_ops *nvmtl_phx_iokit_ops_system(void)
{
    return &g_phx_system_iokit_ops;
}

int nvmtl_phx_iokit_ops_is_system(const nvmtl_phx_iokit_ops *ops)
{
    if (!ops) return 0;
    return ops->open_service == g_phx_system_iokit_ops.open_service &&
           ops->call_method == g_phx_system_iokit_ops.call_method &&
           ops->map_memory == g_phx_system_iokit_ops.map_memory;
}

static int borrowed_sys_open_service(void *ctx, uint32_t uc_type, uint64_t *out_conn)
{
    (void)uc_type;
    if (!out_conn) return NVMTL_PHX_IO_BAD_ARGUMENT;
    *out_conn = 0ull;
    if (!g_phx_system_enabled) return NVMTL_PHX_IO_NOT_OPEN;
    const uint64_t conn = (uint64_t)(uintptr_t)ctx;
    if (conn == 0ull) return NVMTL_PHX_IO_NOT_OPEN;
    *out_conn = conn;
    return NVMTL_PHX_IO_SUCCESS;
}

static void borrowed_sys_close_service(void *ctx, uint64_t conn)
{
    (void)ctx;
    (void)conn;
}

nvmtl_native_status nvmtl_phx_transport_create_borrowed(uint64_t borrowed_conn,
                                                        uint64_t va_low_base_override,
                                                        int allow_system_iokit,
                                                        nvmtl_phx_transport **out_tr)
{
    if (out_tr) *out_tr = NULL;
    if (!out_tr || borrowed_conn == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (!allow_system_iokit || !nvmtl_phx_iokit_system_is_enabled())
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    nvmtl_phx_iokit_ops io = g_phx_system_iokit_ops;
    io.open_service = borrowed_sys_open_service;
    io.close_service = borrowed_sys_close_service;
    io.ctx = (void *)(uintptr_t)borrowed_conn;
    nvmtl_phx_transport_config cfg;
    nvmtl_phx_transport_config_init(&cfg, io);
    cfg.allow_system_iokit = 1;
    return nvmtl_phx_transport_create_borrowed_with_ops(&cfg, va_low_base_override, out_tr);
}

nvmtl_native_status nvmtl_phx_transport_create_shared_submit(uint64_t shared_conn,
                                                             uint64_t va_low_base_override,
                                                             int allow_system_iokit,
                                                             nvmtl_phx_transport **out_tr)
{
    if (out_tr) *out_tr = NULL;
    if (!out_tr || shared_conn == 0ull) return NVMTL_NATIVE_ERR_INVALID;
    if (!allow_system_iokit || !nvmtl_phx_iokit_system_is_enabled())
        return NVMTL_NATIVE_ERR_UNSUPPORTED;
    nvmtl_phx_iokit_ops io = g_phx_system_iokit_ops;
    io.open_service = borrowed_sys_open_service;
    io.close_service = borrowed_sys_close_service;
    io.ctx = (void *)(uintptr_t)shared_conn;
    nvmtl_phx_transport_config cfg;
    nvmtl_phx_transport_config_init(&cfg, io);
    cfg.allow_system_iokit = 1;
    return nvmtl_phx_transport_create_shared_submit_with_ops(&cfg, va_low_base_override, out_tr);
}

/* ---- Narrow pure-C borrowed IOSurface transport bridge (no nvmtl_native_device.h enum clash) ------------------- */

int nvmtl_phx_iosurface_transport_open_borrowed(uint64_t borrowed_conn,
                                                uint64_t va_low_base_override,
                                                int allow_system_iokit,
                                                nvmtl_phx_transport **out_tr)
{
    if (out_tr) *out_tr = NULL;
    if (allow_system_iokit) nvmtl_phx_iokit_system_set_enabled(1);
    const nvmtl_native_status st =
        nvmtl_phx_transport_create_borrowed(borrowed_conn, va_low_base_override, allow_system_iokit, out_tr);
    return (st == NVMTL_NATIVE_OK) ? 0 : (int)st;
}

void nvmtl_phx_iosurface_transport_close(nvmtl_phx_transport *tr)
{
    nvmtl_phx_transport_destroy(tr);
}

int nvmtl_phx_iosurface_transport_register_cookie(nvmtl_phx_transport *tr,
                                                  uint32_t surface_id,
                                                  uint32_t plane,
                                                  uint64_t cookie)
{
    const nvmtl_native_status st = nvmtl_phx_transport_register_surface_cookie(tr, surface_id, plane, cookie);
    return (st == NVMTL_NATIVE_OK) ? 0 : (int)st;
}

int nvmtl_phx_iosurface_transport_unregister_cookie(nvmtl_phx_transport *tr,
                                                    uint32_t surface_id,
                                                    uint32_t plane)
{
    const nvmtl_native_status st = nvmtl_phx_transport_unregister_surface_cookie(tr, surface_id, plane);
    return (st == NVMTL_NATIVE_OK) ? 0 : (int)st;
}

int nvmtl_phx_iosurface_transport_bind_ops(nvmtl_phx_transport *tr,
                                           int (**out_import_fn)(void *, uint32_t, uint64_t, uint64_t, uint32_t,
                                                                 uint32_t *, uint64_t *),
                                           int (**out_free_fn)(void *, uint32_t),
                                           void **out_ctx)
{
    if (!tr || !out_import_fn || !out_free_fn || !out_ctx) return -1;
    *out_import_fn = tr_op_bo_import_iosurface;
    *out_free_fn = tr_op_bo_free;
    *out_ctx = tr;
    return 0;
}
