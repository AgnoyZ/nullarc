// SPDX-License-Identifier: MIT
// test_vcn_vm.cpp — Stage 1/3C-2 mutable shared VCN 4-level page table, MC-identity VA resolution,
// timeout diagnostic latch, and per-BO VA allocator (host-only, ASan+UBSan).
//
// Covers:
//   * VcnVaAllocator bounds/alignment/overlap/reuse/full-table/overflow refusals;
//   * Stage 3C-2 Option 1 MC-identity VA policy (resolveHighUmaMcIdentityVa: va == fbMcBase + vramOffset,
//     disjoint high-UMA allocations, quarantine preservation, non-MC/misaligned/OOB refusals);
//   * TimeoutDiagLatch record/snapshot/reset semantics;
//   * mutable VcnVmTable mapLocal/mapMem/unmap/remap on the shared root, PTE/PDE policy (kLocalRw / kSysPage,
//     kPdeFlags=7, MTYPE=4), scatter-gather SYS_PAGES resolution, per-line cache flush visibility;
//   * overlap refusal, argument/range validation, rollback on table-chunk allocation failure, clean destroy.
#include <cstring>
#include <vector>

#include "os_sim_harness.h"

#include "PhxUmaPool.h"
#include "phx_vm.h"
#include "vcn/vcn_vm.h"

using namespace phx;
using namespace phx::vcn;

namespace {
constexpr uint64_t kBasePhys = 0x7800000000ull;   // frame-buffer PA base

uint64_t pagePhys(phx_os_ctx *os, const phx_os_mem *mem, uint64_t off) {
    struct phx_os_mem_info info{};
    CHECK_EQ(phx_os_mem_info(os, mem, off, &info), 0);
    CHECK(info.phys != 0 && (info.phys & 4095ull) == 0);
    return info.phys;
}
} // namespace

static phx_os_ctx *makeOs(bool scatter) {
    struct phx_os_pci_info info{};
    info.bar5_len = 1u << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.log_to_stderr = 0;
    cfg.mmio_dwords = 4096;
    cfg.sys_page_scatter = scatter ? 1 : 0;
    phx_os_sim_configure(os, &cfg);
    return os;
}

static void testVaAllocator() {
    VcnVaAllocator va;
    uint64_t out = 0;
    CHECK(va.alloc(0, 0, &out) == Status::BadArgument);
    CHECK(va.alloc(4096, 0, nullptr) == Status::BadArgument);
    CHECK(va.alloc(4096, 3000, &out) == Status::BadArgument);      // not a power of two
    CHECK(va.alloc(4096, 2048, &out) == Status::BadArgument);      // below 4 KiB
    CHECK(va.alloc(4096, 4ull << 20, &out) == Status::BadArgument);   // above 2 MiB
    CHECK(va.alloc(~0ull, 4096, &out) == Status::BadArgument);     // rounding overflow
    CHECK(va.alloc(kVcnGpuVmVaBytes + 4096, 4096, &out) == Status::BadArgument);
    CHECK_EQ(va.liveCount(), 0u);

    uint64_t list[160] = {};
    for (uint32_t i = 0; i < 160; i++) {
        CHECK(va.alloc(4096, 4096, &list[i]) == Status::Ok);
        CHECK(list[i] >= kVcnGpuVmVaBase);
        CHECK(list[i] + 4096 <= kVcnGpuVmVaBase + kVcnGpuVmVaBytes);
        CHECK_EQ(list[i] & 4095ull, 0ull);
        for (uint32_t j = 0; j < i; j++) CHECK(list[i] != list[j]);
    }
    CHECK_EQ(va.liveCount(), 160u);
    CHECK_EQ(va.usedBytes(), uint64_t(160) * 4096ull);

    // Free middle, then allocate 8 KiB aligned: must not overlap any live record and must reuse the gap if it fits.
    CHECK(va.free(list[10] + 8, 4096) == Status::BadArgument);
    CHECK(va.free(list[10], 8192) == Status::NotFound);
    CHECK(va.free(list[10], 4096) == Status::Ok);
    CHECK(va.free(list[10], 4096) == Status::NotFound);
    uint64_t reused = 0;
    CHECK(va.alloc(4096, 4096, &reused) == Status::Ok);
    CHECK_EQ(reused, list[10]);

    // Free three adjacent records (page-aligned) and place one 12 KiB allocation across the merged gap.
    const uint64_t merged = list[20];
    CHECK(va.free(list[20], 4096) == Status::Ok);
    CHECK(va.free(list[21], 4096) == Status::Ok);
    CHECK(va.free(list[22], 4096) == Status::Ok);
    uint64_t multi = 0;
    CHECK(va.alloc(12288, 4096, &multi) == Status::Ok);
    CHECK_EQ(multi, merged);
    for (uint32_t i = 0; i < 160; i++) {
        if (i == 10 || i == 20 || i == 21 || i == 22) continue;
        if (list[i] >= multi && list[i] < multi + 12288) CHECK(false);   // impossible: freed above
    }

    // Alignment larger than page: allocation address must honour it.
    uint64_t aligned = 0;
    CHECK(va.alloc(8192, 2ull << 20, &aligned) == Status::Ok);
    CHECK_EQ(aligned & ((2ull << 20) - 1ull), 0ull);
    CHECK(va.usedBytes() > 0);

    // Table capacity is fixed: exhaust all slots and get NoResources, then reset frees everything.
    va.reset();
    CHECK_EQ(va.liveCount(), 0u);
    CHECK_EQ(va.usedBytes(), 0ull);
    for (uint32_t i = 0; i < kVcnGpuVmMaxAllocs; i++) {
        uint64_t v = 0;
        CHECK(va.alloc(4096, 4096, &v) == Status::Ok);
    }
    CHECK(va.alloc(4096, 4096, &out) == Status::NoResources);
}

static void testMapLocalAndRemap(phx_os_ctx *os) {
    VcnVmTable pt;
    CHECK(!pt.ready());
    CHECK(pt.mapLocal(kVcnGpuVmVaBase, kBasePhys, 4096) == Status::NotReady);   // no os/root yet
    CHECK(pt.init(os) == Status::Ok);
    CHECK(pt.ready());
    CHECK(pt.rootPhys() != 0 && (pt.rootPhys() & 4095ull) == 0);
    CHECK_EQ(pt.tableCount(), 1u);
    CHECK_EQ(pt.rootPhys() & 3ull, 0ull);

    // Argument refusals before touching the table.
    CHECK(pt.mapLocal(kVcnGpuVmVaBase, kBasePhys, 0) == Status::BadArgument);
    CHECK(pt.mapLocal(kVcnGpuVmVaBase + 1, kBasePhys, 4096) == Status::BadArgument);
    CHECK(pt.mapLocal(kVcnGpuVmVaBase, kBasePhys + 1, 4096) == Status::BadArgument);
    CHECK(pt.mapLocal(kVcnGpuVmVaBase, 0, 4096) == Status::BadArgument);
    CHECK(pt.mapLocal(0xFFFFFFFFFFFFF000ull, kBasePhys, 0x2000) == Status::BadArgument);
    CHECK(pt.mapLocal(kVcnGpuVmVaBase, 0xFFFFFFFFFFFFF000ull, 0x2000) == Status::BadArgument);
    CHECK(pt.unmap(kVcnGpuVmVaBase + 1, 4096) == Status::BadArgument);
    CHECK(pt.unmap(kVcnGpuVmVaBase, 0) == Status::BadArgument);

    // Map two pages: leaf carries the RESOLVED PA (not the VA), with kLocalRw (0x71 | MTYPE4).
    const uint64_t va = kVcnGpuVmVaBase + 0x20ull * 4096ull;
    phx_os_sim_cache_reset(os);
    CHECK(pt.mapLocal(va, kBasePhys + 0x4000ull, 8192ull) == Status::Ok);
    CHECK_EQ(pt.readEntry(va, 3), vm::encode(kBasePhys + 0x4000ull, vm::kLocalRw));
    CHECK_EQ(pt.readEntry(va + 4096ull, 3), vm::encode(kBasePhys + 0x5000ull, vm::kLocalRw));
    const vm::PteInfo leaf = vm::decode(pt.readEntry(va, 3));
    CHECK_EQ(leaf.phys, kBasePhys + 0x4000ull);
    CHECK(leaf.flags.valid && leaf.flags.exec && leaf.flags.read && leaf.flags.write);
    CHECK(!leaf.flags.sys && !leaf.flags.snooped);
    CHECK(leaf.flags.mtype == vm::Mtype::M4);
    // The PDB2/PDB1/PDB0 entries are `child | 7` (VALID | SYSTEM | SNOOPED).
    for (uint32_t lvl = 0; lvl < 3; lvl++) {
        const uint64_t e = pt.readEntry(va, lvl);
        CHECK(e != 0);
        CHECK_EQ(e & 7ull, uint64_t(vm::kPdeFlags));
        CHECK((e & vm::kPtAddrMask) != 0);
    }
    struct phx_os_sim_cache_counters cc{};
    phx_os_sim_cache_stats(os, &cc);
    CHECK(cc.flush_line_calls > 0);
    CHECK(cc.flush_line_bytes > 0);

    // Overlap is refused and leaves the existing mapping untouched.
    CHECK(pt.mapLocal(va, kBasePhys, 4096) == Status::BadArgument);
    CHECK_EQ(pt.readEntry(va, 3), vm::encode(kBasePhys + 0x4000ull, vm::kLocalRw));

    // Unmap clears exactly the requested range and flushes; outside the range stays mapped.
    const uint64_t keepVa = va + 16384ull;
    CHECK(pt.mapLocal(keepVa, kBasePhys + 0x9000ull, 4096) == Status::Ok);
    CHECK(pt.unmap(va + 4096ull, 4096) == Status::Ok);
    CHECK_EQ(pt.readEntry(va, 3), vm::encode(kBasePhys + 0x4000ull, vm::kLocalRw));
    CHECK_EQ(pt.readEntry(va + 4096ull, 3), 0ull);
    CHECK_EQ(pt.readEntry(keepVa, 3), vm::encode(kBasePhys + 0x9000ull, vm::kLocalRw));

    // Remap the freed page at the same VA with a different physical page: mutable table must take the new PTE.
    CHECK(pt.mapLocal(va + 4096ull, kBasePhys + 0x7000ull, 4096) == Status::Ok);
    CHECK_EQ(pt.readEntry(va + 4096ull, 3), vm::encode(kBasePhys + 0x7000ull, vm::kLocalRw));
    CHECK(pt.unmap(va, 8192ull) == Status::Ok);
    CHECK_EQ(pt.readEntry(va, 3), 0ull);
    CHECK_EQ(pt.readEntry(va + 4096ull, 3), 0ull);

    // A remap across a new 2 MiB window allocates a new leaf table and preserves the PDE chain.
    const uint64_t farVa = kVcnGpuVmVaBase + (3ull << 20);
    CHECK(pt.mapLocal(farVa, kBasePhys + (7ull << 20), 4096) == Status::Ok);
    CHECK_EQ(pt.readEntry(farVa, 3), vm::encode(kBasePhys + (7ull << 20), vm::kLocalRw));
    CHECK(pt.tableCount() >= 4u);
    CHECK(pt.unmap(farVa, 4096) == Status::Ok);
    CHECK_EQ(pt.readEntry(farVa, 3), 0ull);

    pt.destroy();
    CHECK(!pt.ready());
    CHECK_EQ(pt.rootPhys(), 0ull);
    pt.destroy();   // idempotent
}

static void testMapMemScatterGather(phx_os_ctx *os) {
    phx_os_mem *mem = nullptr;
    const uint64_t bytes = 3ull * 4096ull;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, bytes, 4096ull, &mem), 0);
    CHECK(mem != nullptr);

    VcnVmTable pt;
    CHECK(pt.init(os) == Status::Ok);
    const uint64_t va = kVcnGpuVmVaBase + (1ull << 20);
    CHECK(pt.mapMem(va, mem, 0, bytes) == Status::Ok);
    // With sys_page_scatter each page has its own physical address (extra page stride).
    const uint64_t p0 = pagePhys(os, mem, 0), p1 = pagePhys(os, mem, 4096), p2 = pagePhys(os, mem, 8192);
    CHECK(p1 == p0 + 8192ull && p2 == p1 + 8192ull);
    CHECK_EQ(pt.readEntry(va, 3), vm::encode(p0, vm::kSysPage));
    CHECK_EQ(pt.readEntry(va + 4096ull, 3), vm::encode(p1, vm::kSysPage));
    CHECK_EQ(pt.readEntry(va + 8192ull, 3), vm::encode(p2, vm::kSysPage));
    const vm::PteInfo leaf = vm::decode(pt.readEntry(va + 4096ull, 3));
    CHECK(leaf.flags.sys && leaf.flags.snooped && leaf.flags.valid && leaf.flags.exec &&
          leaf.flags.read && leaf.flags.write);
    CHECK(leaf.flags.mtype == vm::Mtype::M4);
    CHECK(leaf.phys != ((va + 4096ull) & vm::kPtAddrMask));   // VA is never mistaken for the PA

    // mem bounds/offset validation.
    CHECK(pt.mapMem(va + 8192ull, mem, 4096ull, 8192ull) == Status::BadArgument);   // off+bytes > head.bytes
    CHECK(pt.mapMem(va + 8192ull, mem, 1ull, 4096ull) == Status::BadArgument);      // unaligned off
    CHECK(pt.mapMem(va + 8192ull, nullptr, 0, 4096ull) == Status::BadArgument);
    CHECK(pt.unmap(va, bytes) == Status::Ok);
    CHECK_EQ(pt.readEntry(va, 3), 0ull);
    CHECK_EQ(pt.readEntry(va + 8192ull, 3), 0ull);
    pt.destroy();
    phx_os_mem_free(os, mem);
}

static void testRollbackOnChunkFailure(phx_os_ctx *os) {
    // A 34 MiB range crosses the first 64 KiB table chunk (16 tables: root + dirs + 13 leaf tables): the second
    // chunk allocation fails under fault injection. Every leaf written so far must roll back to 0 and destroy must
    // not leak chunks.
    VcnVmTable pt;
    CHECK(pt.init(os) == Status::Ok);
    const uint64_t va = kVcnGpuVmVaBase + (16ull << 20);
    const uint64_t bytes = 34ull << 20;
    phx_os_sim_fail_next_alloc(os, 1);
    const Status st = pt.mapLocal(va, kBasePhys, bytes);
    CHECK(st == Status::NoMemory || st == Status::NoResources);
    // No leaf in the range may remain mapped after rollback.
    for (uint64_t p = va; p < va + bytes; p += (2ull << 20)) CHECK_EQ(pt.readEntry(p, 3), 0ull);
    CHECK_EQ(pt.readEntry(va + bytes - 4096ull, 3), 0ull);
    // With the fault gone, the same range maps and unmaps cleanly.
    CHECK(pt.mapLocal(va, kBasePhys, bytes) == Status::Ok);
    CHECK_EQ(pt.readEntry(va, 3), vm::encode(kBasePhys, vm::kLocalRw));
    CHECK_EQ(pt.readEntry(va + bytes - 4096ull, 3), vm::encode(kBasePhys + bytes - 4096ull, vm::kLocalRw));
    CHECK(pt.unmap(va, bytes) == Status::Ok);
    CHECK_EQ(pt.readEntry(va, 3), 0ull);
    pt.destroy();
}

static void testHighUmaMcIdentityPolicy(phx_os_ctx *os) {
    // Live Radeon 780M geometry: 4 GiB FB at MC 0x80_0000_0000 (512 GiB), PA 0x7_8000_0000 (30 GiB),
    // high-UMA window [256 MiB, 4 GiB - 64 MiB) -> MC [0x80_1000_0000, 0x80_FC00_0000).
    constexpr uint64_t kFbMc = 0x8000000000ull;
    constexpr uint64_t kFbPhys = 0x780000000ull;
    constexpr uint64_t kFbSize = 4ull << 30;
    constexpr uint64_t kBar0 = 256ull << 20;
    constexpr uint64_t kOwner = 0x56434E47ull;

    phx::uma::Geometry geom{kFbMc, kFbPhys, kFbSize, kBar0};
    phx::uma::Range win{kBar0, kFbSize - kBar0 - (64ull << 20)};
    phx::uma::Range disc{kFbSize - (64ull << 20), 64ull << 10};
    phx::uma::HighUmaAllocator pool;
    CHECK(pool.admit(geom, win, disc, phx::uma::HostExclusionStatus::ReservedTypeOnly, true));

    VcnVmTable pt;
    CHECK(pt.init(os) == Status::Ok);

    // Three disjoint high-UMA allocations with different alignments: each receives va == fbMcBase + vramOffset
    // and maps cleanly into the shared 4-level page table via mapLocal(va, physBase, bytes).
    phx::uma::HighUmaAllocator::Allocation a1{}, a2{}, a3{};
    CHECK(pool.allocate(kOwner, 4096, 4096, a1));
    CHECK(pool.allocate(kOwner, 8192, 65536, a2));
    CHECK(pool.allocate(kOwner, 16384, 4096, a3));
    uint64_t va1 = 0, va2 = 0, va3 = 0;
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a1.vramOffset, a1.mcBase, a1.bytes, 4096, &va1) == Status::Ok);
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a2.vramOffset, a2.mcBase, a2.bytes, 65536, &va2) == Status::Ok);
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a3.vramOffset, a3.mcBase, a3.bytes, 4096, &va3) == Status::Ok);
    CHECK_EQ(va1, kFbMc + a1.vramOffset);
    CHECK_EQ(va2, kFbMc + a2.vramOffset);
    CHECK_EQ(va3, kFbMc + a3.vramOffset);
    CHECK(va1 >= kFbMc + kBar0 && va1 + a1.bytes <= kFbMc + kFbSize);
    CHECK(va2 >= kFbMc + kBar0 && va2 + a2.bytes <= kFbMc + kFbSize);
    CHECK(va3 >= kFbMc + kBar0 && va3 + a3.bytes <= kFbMc + kFbSize);
    CHECK(va1 + a1.bytes <= va2 || va2 + a2.bytes <= va1);
    CHECK(va2 + a2.bytes <= va3 || va3 + a3.bytes <= va2);
    CHECK(va1 + a1.bytes <= va3 || va3 + a3.bytes <= va1);
    CHECK_EQ(va2 & 65535ull, 0ull);
    CHECK(pt.mapLocal(va1, a1.physBase, a1.bytes) == Status::Ok);
    CHECK(pt.mapLocal(va2, a2.physBase, a2.bytes) == Status::Ok);
    CHECK(pt.mapLocal(va3, a3.physBase, a3.bytes) == Status::Ok);
    CHECK_EQ(pt.readEntry(va1, 3), vm::encode(a1.physBase, vm::kLocalRw));
    CHECK_EQ(pt.readEntry(va2, 3), vm::encode(a2.physBase, vm::kLocalRw));
    CHECK_EQ(pt.readEntry(va3, 3), vm::encode(a3.physBase, vm::kLocalRw));

    // Freeing a2 unmaps its PTEs and returns its range; a fresh allocation can reuse it cleanly without overlap.
    CHECK(pt.unmap(va2, a2.bytes) == Status::Ok);
    CHECK_EQ(pt.readEntry(va2, 3), 0ull);
    CHECK(pool.release(kOwner, a2.slot, a2.serial));
    phx::uma::HighUmaAllocator::Allocation a2b{};
    CHECK(pool.allocate(kOwner, 8192, 65536, a2b));
    uint64_t va2b = 0;
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a2b.vramOffset, a2b.mcBase, a2b.bytes, 65536, &va2b) == Status::Ok);
    CHECK_EQ(va2b, kFbMc + a2b.vramOffset);
    CHECK(pt.mapLocal(va2b, a2b.physBase, a2b.bytes) == Status::Ok);

    // Quarantine preservation: quarantining a1 keeps its PTE and backing intact and blocks reuse/release.
    CHECK(pool.quarantine(kOwner, a1.slot, a1.serial));
    CHECK(!pool.release(kOwner, a1.slot, a1.serial));
    CHECK_EQ(pt.readEntry(va1, 3), vm::encode(a1.physBase, vm::kLocalRw));

    // Fail-closed validation refusals for resolveHighUmaMcIdentityVa.
    uint64_t badVa = 0;
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a3.vramOffset, a3.mcBase, a3.bytes, 4096, nullptr) ==
          Status::BadArgument);
    CHECK(resolveHighUmaMcIdentityVa(0, kFbSize, a3.vramOffset, a3.mcBase, a3.bytes, 4096, &badVa) ==
          Status::BadArgument);
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, 0, a3.vramOffset, a3.mcBase, a3.bytes, 4096, &badVa) ==
          Status::BadArgument);
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a3.vramOffset, kVcnGpuVmVaBase, a3.bytes, 4096, &badVa) ==
          Status::BadArgument);   // non-MC 1 TiB VA refused
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, kFbSize - 4096, kFbMc + kFbSize - 4096, 8192, 4096, &badVa) ==
          Status::BadArgument);   // crosses FB top
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a3.vramOffset, a3.mcBase, 0, 4096, &badVa) ==
          Status::BadArgument);
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a3.vramOffset, a3.mcBase, 1000, 4096, &badVa) ==
          Status::BadArgument);
    CHECK(resolveHighUmaMcIdentityVa(kFbMc, kFbSize, a3.vramOffset, a3.mcBase, 4096, 3000, &badVa) ==
          Status::BadArgument);
    CHECK_EQ(badVa, 0ull);

    CHECK(pt.unmap(va2b, a2b.bytes) == Status::Ok);
    CHECK(pt.unmap(va3, a3.bytes) == Status::Ok);
    pt.destroy();
}

static void testTimeoutDiagLatch() {
    TimeoutDiagLatch latch;
    TimeoutDiagSnapshot s = latch.snapshot();
    CHECK(!s.valid);
    CHECK_EQ(s.seq, 0u);
    CHECK_EQ(s.rptr, 0u);
    CHECK_EQ(s.wptr, 0u);
    CHECK_EQ(s.mmhubFault, 0u);
    CHECK_EQ(s.mmhubAddr, 0ull);

    latch.record(7u, 64u, 128u, 0x00000002u, 0x00000101u, 0x00000105u, 0x12345678u, 0x00008011A00000ull);
    s = latch.snapshot();
    CHECK(s.valid);
    CHECK_EQ(s.seq, 7u);
    CHECK_EQ(s.rptr, 64u);
    CHECK_EQ(s.wptr, 128u);
    CHECK_EQ(s.status, 0x00000002u);
    CHECK_EQ(s.vcpu, 0x00000101u);
    CHECK_EQ(s.pwr, 0x00000105u);
    CHECK_EQ(s.mmhubFault, 0x12345678u);
    CHECK_EQ(s.mmhubAddr, 0x00008011A00000ull);

    // Subsequent timeout overwrites the latch with the newest snapshot.
    latch.record(8u, 128u, 192u, 0x00000003u, 0x00000102u, 0x00000105u, 0u, 0ull);
    s = latch.snapshot();
    CHECK(s.valid);
    CHECK_EQ(s.seq, 8u);
    CHECK_EQ(s.rptr, 128u);
    CHECK_EQ(s.wptr, 192u);
    CHECK_EQ(s.mmhubFault, 0u);
    CHECK_EQ(s.mmhubAddr, 0ull);

    latch.reset();
    s = latch.snapshot();
    CHECK(!s.valid);
    CHECK_EQ(s.seq, 0u);
}

int main() {
    testVaAllocator();
    testTimeoutDiagLatch();
    phx_os_ctx *os = makeOs(true);
    testMapLocalAndRemap(os);
    testMapMemScatterGather(os);
    testRollbackOnChunkFailure(os);
    testHighUmaMcIdentityPolicy(os);
    // The simulator aborts on a leaked phx_os_mem at destroy; every table chunk is owned by the destroyed table.
    uint32_t objects = 0;
    uint64_t bytes = 0;
    phx_os_sim_leaks(os, &objects, &bytes);
    CHECK_EQ(objects, 0u);
    CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
    printf("test_vcn_vm: OK\n");
    return 0;
}
