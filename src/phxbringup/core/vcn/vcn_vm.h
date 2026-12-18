// SPDX-License-Identifier: MIT
// vcn_vm.h — Stage 1 dynamic VCN GPUVM building blocks: the mutable shared 4-level VCN page table (the
// CoherentPageTable root extended with mapLocal/mapMem/unmap) and a fixed-capacity VA allocator for per-BO GPU
// virtual addresses. Pure C++ over os_iface; host-testable under ASan/UBSan and kernel-compilable with the same
// flags as the rest of core/vcn.
//
// VA window: 1 TiB .. 1 TiB + 64 GiB (0x0000010000000000 .. 0x0000011000000000), 4 KiB aligned, canonical low
// half and disjoint from the coherent arena/fence MC addresses (fbMcBase ~ 0x8000000000 = 512 GiB) and from any
// client GCVM Space VA. The shared table budget is CoherentPageTable::kMaxTables (3072 tables, ~6 GiB of sparse
// 2 MiB windows); allocations that cannot be mapped fail closed rather than truncating the address space.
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

} // namespace vcn
} // namespace phx
