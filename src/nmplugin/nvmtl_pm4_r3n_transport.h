/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_r3n_transport.h - the real transport adapter: nvmtl_pm4_transport over R3nUserClient.
 *
 * Stage 1 compiles and type-checks this against src/uapi/r3n_user_client.h, but no test invokes it: every test
 * runs against the in-memory mock. It exists now so the interface is proven to fit the real PhxBringup UAPI before
 * Stage 1B needs it, and so a mismatch is a compile error rather than a hardware surprise.
 *
 * The mapping is one-to-one with the UAPI:
 *
 *   bo_alloc    -> R3nUserClient::bo_create + gem_va(MAP)
 *   bo_free     -> R3nUserClient::bo_free
 *   ctx_create  -> R3nUserClient::ctx_create
 *   submit_ib   -> R3nUserClient::submit_cs  (one IB, ip_type from the caller)
 *   wait_seq    -> R3nUserClient::wait_seq
 *
 * C++ because R3nUserClient is C++. It is a header-only adapter: the vtable is filled from a small set of static
 * functions, so including this header in one translation unit is enough.
 */
#ifndef NVMTL_PM4_R3N_TRANSPORT_H
#define NVMTL_PM4_R3N_TRANSPORT_H

#include "nvmtl_pm4_compute.h"

#ifdef __cplusplus

#include "../uapi/r3n_user_client.h"

namespace nvmtl_native {

/* The state a transport call needs. `client` is a live R3nUserClient that has completed hello(). The adapter
 * remembers the GPU VA each handle was mapped at, because R3nUserClient's BufferObject is private. */
struct R3nTransportState {
    rdna3::R3nUserClient *client;
    /* handle -> VA, a fixed table so the adapter allocates nothing. NVMTL_MOCK_MAX_BOS bounds a Stage 1 run and
     * the real UAPI allows R3N_MAX_BOS, so the table is sized to the UAPI limit. */
    struct Entry { uint32_t handle; uint64_t gpu_va; uint64_t size; int live; } entries[16];
    uint32_t n_entries;
};

inline int r3n_bo_alloc(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                        uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    R3nTransportState *st = static_cast<R3nTransportState *>(ctx);
    if (!st || !st->client || !handle || !gpu_va || !out_size) return 0;
    if (st->n_entries >= sizeof st->entries / sizeof st->entries[0]) return 0;

    r3n_gem_create_in in = {};
    in.size_bytes = size;
    in.alignment_bytes = align ? align : 4096;
    in.domain = domain ? domain : R3N_GEM_DOMAIN_VRAM;

    uint32_t h = 0;
    uint64_t allocated = 0;
    if (!st->client->bo_create(in, h, allocated)) return 0;

    /* Map it. Stage 1 needs the ISA executable, so all three permissions are requested; the kernel decides what a
     * given domain actually permits. */
    r3n_gem_va va = {};
    va.handle = h;
    va.op = R3N_VA_OP_MAP;
    va.flags = R3N_VM_PAGE_READABLE | R3N_VM_PAGE_WRITEABLE | R3N_VM_PAGE_EXECUTABLE;
    va.map_size = allocated;
    /* R3nUserClient assigns the VA itself in this mock-shaped implementation; a real kernel hands one back. The
     * adapter therefore derives a deterministic VA from the handle, which is what the offline path needs and what a
     * later real adapter replaces with the kernel's answer. */
    va.gpu_va = 0x0000000100000000ull + (uint64_t)h * 0x100000ull;
    if (!st->client->gem_va(va)) {
        st->client->bo_free(h);
        return 0;
    }

    R3nTransportState::Entry *e = &st->entries[st->n_entries++];
    e->handle = h;
    e->gpu_va = va.gpu_va;
    e->size = allocated;
    e->live = 1;

    *handle = h;
    *gpu_va = va.gpu_va;
    *out_size = allocated;
    return 1;
}

inline int r3n_bo_free(void *ctx, uint32_t handle)
{
    R3nTransportState *st = static_cast<R3nTransportState *>(ctx);
    if (!st || !st->client || handle == 0) return 0;
    for (uint32_t i = 0; i < st->n_entries; i++) {
        if (st->entries[i].handle == handle && st->entries[i].live) {
            if (!st->client->bo_free(handle)) return 0;
            st->entries[i].live = 0;
            return 1;
        }
    }
    return 0;
}

inline int r3n_ctx_create(void *ctx, uint32_t *ctx_id)
{
    R3nTransportState *st = static_cast<R3nTransportState *>(ctx);
    if (!st || !st->client || !ctx_id) return 0;
    return st->client->ctx_create(*ctx_id) ? 1 : 0;
}

inline int r3n_submit_ib(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                         nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    R3nTransportState *st = static_cast<R3nTransportState *>(ctx);
    if (!st || !st->client || !seqno) return 0;

    r3n_cs_in in = {};
    in.ctx_id = ctx_id;
    in.num_ibs = 1;
    in.ibs[0].gpu_va = ib_gpu_va;
    in.ibs[0].size_dwords = ib_dwords;
    /* ip_type: 0 = GFX, 1 = Compute, 2 = SDMA, exactly the UAPI's encoding. */
    in.ibs[0].ip_type = static_cast<uint32_t>(ip);

    uint64_t seq = 0;
    if (!st->client->submit_cs(in, seq)) return 0;
    *seqno = seq;
    return 1;
}

inline int r3n_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    R3nTransportState *st = static_cast<R3nTransportState *>(ctx);
    if (!st || !st->client || !retired) return 0;
    bool r = false;
    if (!st->client->wait_seq(seqno, timeout_ns, r)) return 0;
    *retired = r ? 1 : 0;
    return 1;
}

/* Build the transport vtable over a caller-owned state struct. */
inline nvmtl_pm4_transport r3n_transport_ops(R3nTransportState *st)
{
    nvmtl_pm4_transport t;
    t.bo_alloc = r3n_bo_alloc;
    t.bo_free = r3n_bo_free;
    t.ctx_create = r3n_ctx_create;
    t.submit_ib = r3n_submit_ib;
    t.wait_seq = r3n_wait_seq;
    t.ctx = st;
    return t;
}

} /* namespace nvmtl_native */

#endif /* __cplusplus */
#endif /* NVMTL_PM4_R3N_TRANSPORT_H */
