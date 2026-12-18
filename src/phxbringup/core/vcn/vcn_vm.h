// SPDX-License-Identifier: MIT
// vcn_vm.h — Stage 1/3C-2 dynamic VCN GPUVM building blocks: the mutable shared 4-level VCN page table (the
// CoherentPageTable root extended with mapLocal/mapMem/unmap), a fixed-capacity VA allocator for per-BO GPU
// virtual addresses, and the pure MC-identity VA policy + timeout diagnostic latch helpers. Pure C++ over
// os_iface; host-testable under ASan/UBSan and kernel-compilable with the same flags as the rest of core/vcn.
//
// Stage 3C-2 Option 1 (MC-identity VA for high-UMA dynamic BOs):
// Live MMHUB 3.0.1 hardware inspection proved that UEFI leaves MMMC_VM_SYSTEM_APERTURE at [512 GiB, 32 TiB]
// and MMMC_VM_MX_L1_TLB_CNTL at SYSTEM_ACCESS_MODE=0 (PHYSICAL_ACCESS_ONLY). Because Stage 5F forbids writing
// MMHUB-global registers, VAs placed inside [512 GiB, 32 TiB] outside the 4 GiB FB aperture bypass VMID 8's
// page table and stall VCN. High-UMA dynamic BOs instead take their own real, disjoint, 4 KiB-aligned FB MC
// address (`va = a.mcBase = fbMcBase + a.vramOffset`, inside `[0x80_1000_0000, 0x80_FC00_0000)`) AND remain
// mapped in the shared 4-level page table via `mapLocal(va, a.physBase, bytes)`. Non-high-UMA `SYS_PAGES`
// fallback (`PHXN_VCN_BO_F_NO_HIGH_UMA` or unadmitted high-UMA pool) fails closed with Status::NoMemory so no
// untranslated VA outside the FB MC aperture is ever handed to VCN.
//
// `kVcnGpuVmVaBase` / `VcnVaAllocator` remain intact as pure building blocks for unit testing and any future
// Option 2 experiment once MMHUB page-table walks outside SYSTEM_APERTURE are separately silicon-proven.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "vcn_coherent_pt.h"

namespace phx {
namespace vcn {

using VcnVmTable = CoherentPageTable;

static constexpr uint64_t kVcnGpuVmVaBase = 0x0000010000000000ull;   // 1 TiB
static constexpr uint64_t kVcnGpuVmVaBytes = 64ull << 30;            // 64 GiB window
static constexpr uint64_t kVcnGpuVmPageBytes = 4096ull;
static constexpr uint32_t kVcnGpuVmMaxAllocs = 256u;

class VcnVaAllocator {
public:
    struct Record {
        bool used = false;
        uint64_t va = 0;
        uint64_t bytes = 0;
    };

    VcnVaAllocator() {}
    VcnVaAllocator(const VcnVaAllocator &) = delete;
    VcnVaAllocator &operator=(const VcnVaAllocator &) = delete;

    // Allocates a 4 KiB-aligned, page-rounded range of `bytes` aligned to `alignment` (0 = 4 KiB; power of two
    // 4 KiB..2 MiB). Returns BadArgument for a zero/overflowing/bad-alignment request or a full table, and
    // NoResources when the window has no gap. The returned VA is never reused while an allocation record owns it.
    Status alloc(uint64_t bytes, uint64_t alignment, uint64_t *vaOut);
    // Frees the exact range `va`/`bytes` recorded by alloc(); returns NotFound when no such record exists.
    Status free(uint64_t va, uint64_t bytes);
    // Drops every record (teardown only; callers must have unmapped the pages first).
    void reset();
    uint64_t usedBytes() const { return usedBytes_; }
    uint32_t liveCount() const { return liveCount_; }

private:
    Record records_[kVcnGpuVmMaxAllocs]{};
    uint64_t usedBytes_ = 0;
    uint32_t liveCount_ = 0;
};

// Stage 3C-2 Option 1: validate and resolve a high-UMA dynamic BO's MC-identity VA.
// Returns Ok and writes `*vaOut = mcBase` iff `mcBase == fbMcBase + vramOffset`, 4 KiB-aligned, aligned to
// `align`, non-zero, and `[mcBase, mcBase + bytes)` fits inside the framebuffer MC aperture
// `[fbMcBase, fbMcBase + fbSize)` (within 48-bit canonical address space). Any violation fails closed.
Status resolveHighUmaMcIdentityVa(uint64_t fbMcBase, uint64_t fbSize, uint64_t vramOffset,
                                  uint64_t mcBase, uint64_t bytes, uint64_t align, uint64_t *vaOut);

// Lock-free atomic latch for the most recent VCN wait/kick timeout diagnostic snapshot (published in IORegistry
// as phx-vcn-timeout-* so post-mortem state survives kern.msgbuf rollover and unified-log filtering).
struct TimeoutDiagSnapshot {
    uint32_t seq = 0;
    uint32_t rptr = 0;
    uint32_t wptr = 0;
    uint32_t status = 0;
    uint32_t vcpu = 0;
    uint32_t pwr = 0;
    uint32_t mmhubFault = 0;
    uint64_t mmhubAddr = 0;
    bool     valid = false;
};

class TimeoutDiagLatch {
public:
    void record(uint32_t seq, uint32_t rptr, uint32_t wptr, uint32_t status, uint32_t vcpu,
                uint32_t pwr, uint32_t mmhubFault, uint64_t mmhubAddr);
    TimeoutDiagSnapshot snapshot() const;
    void reset();

private:
    volatile uint32_t valid_ = 0;
    volatile uint32_t seq_ = 0;
    volatile uint32_t rptr_ = 0;
    volatile uint32_t wptr_ = 0;
    volatile uint32_t status_ = 0;
    volatile uint32_t vcpu_ = 0;
    volatile uint32_t pwr_ = 0;
    volatile uint32_t mmhubFault_ = 0;
    volatile uint64_t mmhubAddr_ = 0;
};

} // namespace vcn
} // namespace phx
