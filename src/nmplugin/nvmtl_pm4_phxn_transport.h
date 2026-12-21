/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_phxn_transport.h - the LIVE transport: nvmtl_pm4_transport over the real PhxBringup ABI.
 *
 * This is the adapter that actually reaches hardware. It is deliberately NOT nvmtl_pm4_r3n_transport.h: that one
 * targets R3nUserClient in src/uapi, which is a pure in-memory mock (it makes no IOConnectCallMethod or
 * IOServiceOpen call at all) and therefore cannot drive a device. The live ABI is src/phxbringup/PhxNativeABI.h,
 * the "N48N" user client the shipped RADV backend speaks, and the sequence below follows
 * tools/upstream34_layout/ib_preamble_probe.cpp, the one probe in this tree that has driven real hardware.
 *
 * Access: unprivileged. IOServiceOpen(PhxBringup, task, PHXN_UC_TYPE) succeeds as an ordinary user (verified:
 * euid 501, kr 0x0, build 36), and selectors 0..8 are not behind the root-only debug gate. No sudo is needed.
 *
 * The five operations map onto the ABI as:
 *
 *   bo_alloc   -> PHXN_SEL_BOCREATE, then IOConnectMapMemory64 (CPU map), then PHXN_SEL_GEMVA (GPU map)
 *   bo_free    -> PHXN_SEL_BOFREE
 *   ctx_create -> PHXN_SEL_CTX (PHX_AMDGPU_CTX_OP_ALLOC_CTX)
 *   submit_ib  -> PHXN_SEL_SUBMIT (one IB, PHX_AMDGPU_HW_IP_COMPUTE)
 *   wait_seq   -> PHXN_SEL_WAITSEQ
 *
 * C++ because the ABI header is C++-includable and this is a userspace tool. Nothing here is part of the shipped
 * bundle: the probe links it directly.
 */
#ifndef NVMTL_PM4_PHXN_TRANSPORT_H
#define NVMTL_PM4_PHXN_TRANSPORT_H

#include "nvmtl_pm4_compute.h"
#include "nvmtl_phxn_wait_policy.h"

#ifdef __cplusplus

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <string.h>
#include <stdio.h>

extern "C" {
#include "PhxNativeABI.h"
}

namespace nvmtl_live {

/* One live connection plus the CPU mappings it handed out. Fixed capacity so nothing allocates. */
struct PhxnState {
    io_connect_t connection = IO_OBJECT_NULL;
    uint32_t     context = 0;
    struct Entry {
        uint32_t handle = 0;
        uint64_t gpu_va = 0;
        uint64_t size = 0;
        mach_vm_address_t cpu = 0;
        mach_vm_size_t cpu_bytes = 0;
        int      live = 0;
    } entries[16];
    uint32_t n_entries = 0;

    /* Stage 2C: the placement window. A 32-bit descriptor-set pointer can only name 0xFFFF8000_xxxxxxxx, so a
     * Set-0 table must be mapped in the kernel's high window (PHXN_SEL_QUERYINFO va_high_first..va_high_last).
     * `high_next` is the next free address there; it stays 0 until phxn_set_high_window is called, and every
     * allocation keeps using the low window until then, so the Stage 1B/1C/2 layout is byte-for-byte unchanged. */
    uint64_t high_first = 0;
    uint64_t high_last = 0;
    uint64_t high_next = 0;

    /* When set, the NEXT allocation is placed in the high window instead of the low one. The Set-0 probe raises
     * it for the descriptor-table BO and the buffers its descriptors name, then lowers it. */
    int      next_high = 0;
};

/* A thin wrapper over IOConnectCallMethod that checks the exact shape, the way the ABI header documents it. */
inline int phxn_call(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t in_n,
                     const void *data, size_t data_bytes, uint64_t *out, uint32_t out_n,
                     void *reply, size_t reply_bytes)
{
    uint32_t count = out_n;
    size_t size = reply_bytes;
    const kern_return_t kr = IOConnectCallMethod(c, sel, in, in_n, data, data_bytes,
                                                 out, out_n ? &count : nullptr,
                                                 reply, reply_bytes ? &size : nullptr);
    if (kr != KERN_SUCCESS) return 0;
    if (out_n && count != out_n) return 0;
    if (reply_bytes && size != reply_bytes) return 0;
    return 1;
}

/* Learn the kernel's high window from PHXN_SEL_QUERYINFO and prepare to place BOs there. Returns 1 when the window
 * was reported and is usable, 0 otherwise (in which case a Set-0 run must fall back rather than guess). */
inline int phxn_set_high_window(PhxnState *st)
{
    if (!st || !st->connection) return 0;
    phxn_info info;
    memset(&info, 0, sizeof info);
    if (!phxn_call(st->connection, PHXN_SEL_QUERYINFO, nullptr, 0, nullptr, 0, nullptr, 0, &info, sizeof info))
        return 0;
    if (!info.va_high_first || info.va_high_last <= info.va_high_first) return 0;
    st->high_first = info.va_high_first;
    st->high_last = info.va_high_last;
    /* Place the first high BO a little way in, page aligned, so a zero offset is never mistaken for "unset". */
    st->high_next = (info.va_high_first + 0xFFFFull) & ~0xFFFFull;
    return st->high_next <= st->high_last;
}

inline int phxn_open(PhxnState *st)
{
    if (!st) return 0;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) return 0;
    const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &st->connection);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || st->connection == IO_OBJECT_NULL) { st->connection = IO_OBJECT_NULL; return 0; }

    const uint64_t hi[2] = { PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR };
    uint64_t hello[4] = { 0, 0, 0, 0 };
    if (!phxn_call(st->connection, PHXN_SEL_HELLO, hi, 2, nullptr, 0, hello, 4, nullptr, 0)) return 0;
    /* Refuse an ABI this probe was not written against rather than guess. */
    if (hello[0] != (PHXN_ABI_VERSION | (static_cast<uint64_t>(PHXN_ABI_MINOR) << 16))) return 0;
    if (hello[2] != PHXN_MAX_IBS || hello[3] != PHXN_VMID) return 0;

    phxn_ctx ctx{ PHX_AMDGPU_CTX_OP_ALLOC_CTX, 0, 0, 0 }, out{};
    if (!phxn_call(st->connection, PHXN_SEL_CTX, nullptr, 0, &ctx, sizeof ctx, nullptr, 0, &out, sizeof out))
        return 0;
    if (!out.op || out.op > PHXN_MAX_CTX) return 0;
    st->context = out.op;
    return 1;
}

inline void phxn_close(PhxnState *st)
{
    if (!st) return;
    if (st->connection != IO_OBJECT_NULL) { IOServiceClose(st->connection); st->connection = IO_OBJECT_NULL; }
    st->context = 0;
    st->n_entries = 0;
}

/* ---- the five transport operations ------------------------------------------------------------------------------- */

inline int phxn_bo_alloc(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                         uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    PhxnState *st = static_cast<PhxnState *>(ctx);
    if (!st || !st->connection || !handle || !gpu_va || !out_size) return 0;
    if (size == 0 || st->n_entries >= sizeof st->entries / sizeof st->entries[0]) return 0;

    const uint64_t alignment = align ? align : 4096;
    /* GTT + CPU_ACCESS_REQUIRED is what the verified probe uses: the arena must be CPU-readable for readback. */
    const phxn_gem_create_in create{ size, alignment, domain ? domain : PHX_AMDGPU_GEM_DOMAIN_GTT,
                                     PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED };
    uint64_t bo[4] = { 0, 0, 0, 0 };
    if (!phxn_call(st->connection, PHXN_SEL_BOCREATE, nullptr, 0, &create, sizeof create, bo, 4, nullptr, 0))
        return 0;
    if (!bo[0] || bo[0] >= PHXN_MAX_BOS) return 0;

    /* The GPU VA comes from the range the kernel reports, so the probe never invents an address. */
    phxn_info info;
    memset(&info, 0, sizeof info);
    if (!phxn_call(st->connection, PHXN_SEL_QUERYINFO, nullptr, 0, nullptr, 0, nullptr, 0, &info, sizeof info))
        return 0;
    uint64_t va = 0;
    if (st->next_high) {
        /* Stage 2C: place this BO in the high window, which is the only place a 32-bit descriptor-set pointer can
         * name. The address still comes from the kernel's reported range, never from a constant. */
        if (!st->high_next) return 0;
        va = st->high_next;
        if (va + bo[1] - 1 > st->high_last) return 0;
        st->high_next = (va + bo[1] + 0xFFFFull) & ~0xFFFFull;
    } else {
        va = info.va_low_first;
        if (!va || (va & 4095u)) return 0;
        /* Place each allocation after the previous one, 64 KiB apart, inside the reported range. A high-window BO
         * does not advance this cursor, so a Set-0 table cannot collide with the Stage 1C/2 layout. */
        uint64_t low_next = va;
        for (uint32_t i = 0; i < st->n_entries; i++)
            if (st->entries[i].live && st->entries[i].gpu_va < st->high_first &&
                st->entries[i].gpu_va + 0x10000ull > low_next)
                low_next = st->entries[i].gpu_va + 0x10000ull;
        va = low_next;
        if (va + bo[1] - 1 > info.va_low_last) return 0;
    }

    mach_vm_address_t cpu = 0;
    mach_vm_size_t cpu_bytes = 0;
    if (IOConnectMapMemory64(st->connection, static_cast<uint32_t>(bo[0]), mach_task_self(), &cpu, &cpu_bytes,
                             kIOMapAnywhere) != KERN_SUCCESS) {
        /* Roll the BO back: a half-allocated BO would leak a handle for the life of the process. */
        const uint64_t sc[1] = { bo[0] };
        (void)phxn_call(st->connection, PHXN_SEL_BOFREE, sc, 1, nullptr, 0, nullptr, 0, nullptr, 0);
        return 0;
    }
    if (!cpu || (cpu & 4095u)) {
        (void)IOConnectUnmapMemory64(st->connection, static_cast<uint32_t>(bo[0]), mach_task_self(), cpu);
        const uint64_t sc[1] = { bo[0] };
        (void)phxn_call(st->connection, PHXN_SEL_BOFREE, sc, 1, nullptr, 0, nullptr, 0, nullptr, 0);
        return 0;
    }

    phxn_gem_va map;
    memset(&map, 0, sizeof map);
    map.handle = static_cast<uint32_t>(bo[0]);
    map.operation = PHX_AMDGPU_VA_OP_MAP;
    map.flags = PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE | PHX_AMDGPU_VM_PAGE_EXECUTABLE;
    map.va_address = va;
    map.map_size = bo[1];
    if (!phxn_call(st->connection, PHXN_SEL_GEMVA, nullptr, 0, &map, sizeof map, nullptr, 0, nullptr, 0)) {
        (void)IOConnectUnmapMemory64(st->connection, static_cast<uint32_t>(bo[0]), mach_task_self(), cpu);
        const uint64_t sc[1] = { bo[0] };
        (void)phxn_call(st->connection, PHXN_SEL_BOFREE, sc, 1, nullptr, 0, nullptr, 0, nullptr, 0);
        return 0;
    }

    PhxnState::Entry *e = &st->entries[st->n_entries++];
    e->handle = static_cast<uint32_t>(bo[0]);
    e->gpu_va = va;
    e->size = bo[1];
    e->cpu = cpu;
    e->cpu_bytes = cpu_bytes;
    e->live = 1;

    *handle = e->handle;
    *gpu_va = va;
    *out_size = bo[1];
    return 1;
}

inline int phxn_bo_free(void *ctx, uint32_t handle)
{
    PhxnState *st = static_cast<PhxnState *>(ctx);
    if (!st || !st->connection || handle == 0) return 0;
    for (uint32_t i = 0; i < st->n_entries; i++) {
        if (st->entries[i].handle == handle && st->entries[i].live) {
            /* Tear down in the order the hardware-proven probe uses: unmap the CPU view, unmap GPUVM, free the
             * BO. Skipping the GPUVM unmap leaves the VA range owned by the VMID until the client closes. */
            if (st->entries[i].cpu)
                (void)IOConnectUnmapMemory64(st->connection, handle, mach_task_self(), st->entries[i].cpu);
            phxn_gem_va unmap;
            memset(&unmap, 0, sizeof unmap);
            unmap.handle = handle;
            unmap.operation = PHX_AMDGPU_VA_OP_UNMAP;
            unmap.va_address = st->entries[i].gpu_va;
            unmap.map_size = st->entries[i].size;
            (void)phxn_call(st->connection, PHXN_SEL_GEMVA, nullptr, 0, &unmap, sizeof unmap, nullptr, 0,
                            nullptr, 0);
            const uint64_t sc[1] = { handle };
            if (!phxn_call(st->connection, PHXN_SEL_BOFREE, sc, 1, nullptr, 0, nullptr, 0, nullptr, 0)) return 0;
            st->entries[i].live = 0;
            return 1;
        }
    }
    return 0;
}

inline int phxn_ctx_create(void *ctx, uint32_t *ctx_id)
{
    PhxnState *st = static_cast<PhxnState *>(ctx);
    if (!st || !st->context || !ctx_id) return 0;
    *ctx_id = st->context;
    return 1;
}

inline int phxn_submit_ib(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                          nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    PhxnState *st = static_cast<PhxnState *>(ctx);
    if (!st || !st->connection || !seqno) return 0;
    if (ctx_id != st->context || ib_dwords == 0 || (ib_gpu_va & 3u)) return 0;

    struct Request { phxn_cs_in header; phxn_cs_ib ib; } req;
    memset(&req, 0, sizeof req);
    req.header.abi = PHXN_ABI_VERSION;
    req.header.ctx_id = ctx_id;
    req.header.num_ibs = 1;
    req.header.flags = 0;   /* no fence: the probe waits on the sequence instead */
    req.ib.va_start = ib_gpu_va;
    req.ib.ib_bytes = ib_dwords * 4u;
    req.ib.ip_type = static_cast<uint32_t>(ip);

    uint64_t seq = 0;
    if (!phxn_call(st->connection, PHXN_SEL_SUBMIT, nullptr, 0, &req, sizeof req, &seq, 1, nullptr, 0)) return 0;
    if (!seq || seq == PHXN_SEQ_LAST) return 0;
    *seqno = seq;
    return 1;
}

inline int phxn_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    PhxnState *st = static_cast<PhxnState *>(ctx);
    if (!st || !st->connection || !retired) return 0;
    const uint64_t in[3] = { seqno, nvmtl_phxn_wait_timeout_ns(timeout_ns), 0 };
    uint64_t out[3] = { 0, 0, 0 };
    if (!phxn_call(st->connection, PHXN_SEL_WAITSEQ, in, 3, nullptr, 0, out, 3, nullptr, 0)) return 0;
    /* out[0] is the busy flag, out[1] the retired sequence, out[2] the sequence asked about. */
    *retired = (out[0] == 0 && out[2] == seqno && out[1] >= seqno) ? 1 : 0;
    return 1;
}

inline nvmtl_pm4_transport phxn_transport_ops(PhxnState *st)
{
    nvmtl_pm4_transport t;
    t.bo_alloc = phxn_bo_alloc;
    t.bo_free = phxn_bo_free;
    t.ctx_create = phxn_ctx_create;
    t.submit_ib = phxn_submit_ib;
    t.wait_seq = phxn_wait_seq;
    t.ctx = st;
    return t;
}

} /* namespace nvmtl_live */

#endif /* __cplusplus */
#endif /* NVMTL_PM4_PHXN_TRANSPORT_H */
