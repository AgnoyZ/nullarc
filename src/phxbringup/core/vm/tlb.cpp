// SPDX-License-Identifier: MIT
// vm/tlb.cpp — TLB invalidation on GC 11.0.1 and the VMID register sequence. The register writes are the live
// kext's (vmFlushTlb, vmBind), verbatim. What changes is the contract: vmFlushTlb() was void and silently gave
// up after 1000 us, leaving a possibly-stale TLB behind; tlbFlush() says so.
#include "phx_vm.h"

namespace phx {
namespace vm {

Status tlbFlush(phx_os_ctx *os, uint32_t vmid) {
    if (!os || vmid < kFirstHwVmid || vmid >= kFirstHwVmid + kNumHwVmids) return Status::BadArgument;
    atomic_mfence();
    // 0x00F80000 | (1 << vmid) | 1: the live request word. (vmid is 8..15, so 1 << vmid never reaches the
    // reserved 0x00F80000 field; the shift is on a 64-bit value so a bad vmid cannot be undefined behaviour.)
    const uint32_t req = 0x00F80000u | static_cast<uint32_t>(1ull << vmid) | 1u;
    phx_os_mmio_write(os, kRegInvEng17Req, req);
    // Spin, 1 us at a time, for the ack bit of this VMID. Only phx_os_delay_us is used, and each call is under
    // the under-lock cap, so this is legal while the caller holds gpuLock (the live kext does the same).
    for (uint32_t i = 0; i < kTlbPollUs; i++) {
        const uint32_t ack = phx_os_mmio_read(os, kRegInvEng17Ack);
        if (ack & (1u << vmid)) return Status::Ok;
        phx_os_delay_us(os, 1);
    }
    phx_os_log(os, PHX_OS_LOG_ERROR, "vm: TLB invalidation of VMID %u not acked in %u us", vmid, kTlbPollUs);
    return Status::Timeout;
}

Status tlbFlushBatch(phx_os_ctx *os, const uint32_t *vmids, uint32_t count, uint32_t *flushedCountOut) {
    if (flushedCountOut) *flushedCountOut = 0;
    if (!os || !vmids || !count) return Status::BadArgument;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (vmids[i] < kFirstHwVmid || vmids[i] >= kFirstHwVmid + kNumHwVmids) return Status::BadArgument;
        mask |= 1u << (vmids[i] - kFirstHwVmid);
    }
    for (uint32_t i = 0; i < kNumHwVmids; i++) if (mask & (1u << i)) {
        const Status r = tlbFlush(os, kFirstHwVmid + i);
        if (r != Status::Ok) return r;
        if (flushedCountOut) (*flushedCountOut)++;
    }
    return Status::Ok;
}

Status vmidProgram(phx_os_ctx *os, uint32_t vmid, uint64_t rootPhys) {
    if (!os || vmid < kFirstHwVmid || vmid >= kFirstHwVmid + kNumHwVmids) return Status::BadArgument;
    if (!rootPhys || (rootPhys & ~kPtAddrMask)) return Status::BadArgument;
    // vmBind's seven register writes, in its order.
    phx_os_mmio_write(os, kRegCtx0BaseLo + 2 * vmid,     static_cast<uint32_t>(rootPhys | 3));
    phx_os_mmio_write(os, kRegCtx0BaseLo + 2 * vmid + 1, static_cast<uint32_t>(rootPhys >> 32));
    phx_os_mmio_write(os, kRegCtx0Cntl + vmid,           kCtxCntlValue);
    phx_os_mmio_write(os, kRegCtx0StartLo + 2 * vmid,     0);
    phx_os_mmio_write(os, kRegCtx0StartLo + 2 * vmid + 1, 0);
    phx_os_mmio_write(os, kRegCtx0EndLo + 2 * vmid,       kCtxEndLoValue);
    phx_os_mmio_write(os, kRegCtx0EndLo + 2 * vmid + 1,   kCtxEndHiValue);
    return tlbFlush(os, vmid);
}

} // namespace phx::vm
} // namespace phx
