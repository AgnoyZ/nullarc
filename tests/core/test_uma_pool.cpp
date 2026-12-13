// SPDX-License-Identifier: MIT
// test_uma_pool.cpp — the high-UMA pool over the sim carve-out (G2): probe + host-exclusion classification
// (ReservedTypeOnly vs HostUsableOverlap / Incomplete / BootArgsUnavailable), admission, alloc + mandatory zeroing
// with the WB_INV, the dirty-cache NEGATIVE test (a zeroing that skips the publish leaves the GPU reading stale
// bytes; the live fix does not), quarantine on a zeroing failure, the bounded wait + quarantine in free(), PTE
// encoding, and leak-freedom.
#include "harness.h"

#include "phx_vm.h"
#include "vcn/vcn_coherent_pt.h"

using namespace phx;
using namespace phx::test;

static void testProbeClassification() {
    // the harness's default map: the pilot window is reserved -> ReservedTypeOnly (asserted in the ctor)
    SimDev dev;
    mm::UmaPool::Probe p{};
    CHECK(dev.pool.probeResult().pilotHostStatus == uma::HostExclusionStatus::ReservedTypeOnly);
    // a host-usable descriptor overlapping the window -> HostUsableOverlap, and the pool must refuse to admit
    std::vector<phx_os_efi_desc> d;
    const uint64_t kMapPhys = 0x7FFE0000ull;
    auto push = [&](uint64_t phys, uint64_t pages, uint32_t type, uint64_t attrs) {
        phx_os_efi_desc e{}; e.physical = phys; e.pages = pages; e.type = type; e.attributes = attrs; e.map_physical = kMapPhys; d.push_back(e);
    };
    push(0x100000, (SimDev::kFbPhys - 0x100000) / 4096, 2, 0);
    push(SimDev::kFbPhys + SimDev::kPilotOff, 16, 2, 0);   // CONVENTIONAL inside the window: the host may use it
    for (uint64_t o = 16 * 4096; o < SimDev::kPilotBytes; o += 128ull << 20) {
        const uint64_t n = SimDev::kPilotBytes - o < (128ull << 20) ? SimDev::kPilotBytes - o : (128ull << 20);
        push(SimDev::kFbPhys + SimDev::kPilotOff + o, n / 4096, 0, 0);
    }
    phx_os_sim_set_efi_map(dev.os, d.data(), static_cast<uint32_t>(d.size()));
    mm::FbGeometry fb{SimDev::kFbPhys, SimDev::kMcBase, SimDev::kFbBytes, SimDev::kBar0, true};
    CHECK(dev.pool.probe(fb, &p));
    CHECK(p.pilotHostStatus == uma::HostExclusionStatus::HostUsableOverlap);
    dev.pool.setMode(1);
    phx::uma::HighUmaAllocator::Allocation a{};
    CHECK(dev.pool.alloc(7, 4096, 4096, &a) == Status::NoMemory);   // refused: not ReservedTypeOnly
    // a runtime-only overlap (type 0 but the runtime bit) -> OtherOverlap
    d[1].type = 0; d[1].attributes = 1ull << 63;
    phx_os_sim_set_efi_map(dev.os, d.data(), static_cast<uint32_t>(d.size()));
    CHECK(dev.pool.probe(fb, &p));
    CHECK(p.pilotHostStatus == uma::HostExclusionStatus::OtherOverlap);
    // no map at all -> BootArgsUnavailable
    phx_os_sim_set_efi_map(dev.os, nullptr, 0);
    CHECK(dev.pool.probe(fb, &p));
    CHECK(p.pilotHostStatus == uma::HostExclusionStatus::BootArgsUnavailable);
    // an invalid geometry -> probe false, the pool stays unaistatic
    mm::FbGeometry bad{SimDev::kFbPhys, 0x1234, SimDev::kFbBytes, SimDev::kBar0, true};
    CHECK(!dev.pool.probe(bad, &p));
    // an alias that did not match: the shell reports it, admission refuses
    dev.installReservedEfiMap(SimDev::kFbPhys + SimDev::kPilotOff, SimDev::kPilotBytes);
    mm::FbGeometry noAlias{SimDev::kFbPhys, SimDev::kMcBase, SimDev::kFbBytes, SimDev::kBar0, false};
    CHECK(dev.pool.probe(noAlias, &p));
    CHECK(dev.pool.alloc(7, 4096, 4096, &a) == Status::NoMemory);
}

static void testAllocZeroFree() {
    SimDev dev(true /* dirty cache */);   // the dirty-line model on: zeroing must publish
    dev.pool.setMode(1);
    // pre-fill the carve-out with GPU-visible garbage so "zeroed" is a real claim
    const uint64_t kPilot = SimDev::kPilotBytes;
    std::vector<uint8_t> junk(kPilot, 0xEE);
    phx_os_sim_carveout_gpu_write(dev.os, 0, junk.data(), kPilot);
    CHECK_EQ(gpuView(dev.os)[0], 0xEEu);

    phx::uma::HighUmaAllocator::Allocation a{}, b{};
    CHECK(dev.pool.alloc(1, 4096, 4096, &a) == Status::Ok);
    CHECK(dev.pool.alloc(1, 65536, 65536, &b) == Status::Ok);
    CHECK(a.serial != 0 && b.serial != 0);
    CHECK_EQ(a.bytes, 4096ull); CHECK_EQ(b.bytes, 65536ull);
    CHECK_EQ(a.vramOffset % 65536ull, 0ull);   // alignment honoured
    CHECK(a.vramOffset + a.bytes <= b.vramOffset || b.vramOffset + b.bytes <= a.vramOffset);   // disjoint
    // the GPU sees zeros: the WB_INV published every line before the window closed
    const uint8_t *g = gpuView(dev.os);
    for (uint64_t i = 0; i < a.bytes; i++) CHECK_EQ(g[a.vramOffset - SimDev::kPilotOff + i], 0u);
    for (uint64_t i = 0; i < b.bytes; i++) CHECK_EQ(g[b.vramOffset - SimDev::kPilotOff + i], 0u);
    // and no window was closed over dirty lines: the live fix
    CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(dev.os), 0u);
    CHECK_EQ(phx_os_sim_hdp_flush_count(dev.os) >= 2u, true);   // hdpFlush after every zeroing
    // the HDP flush ran BEFORE the next doorbell: the sim's assert saw no violation
    CHECK(phx_os_sim_last_violation(dev.os) == nullptr);
    // PTE encoding: the physical page and the local VRAM flags
    uint64_t pte = 0;
    CHECK(dev.pool.encodePagePte(1, a.slot, a.serial, 0, true, &pte));
    CHECK_EQ(pte & uma::kPtAddrMask, a.physBase & uma::kPtAddrMask);
    CHECK_EQ(pte & uma::kPteLocalRwFlags, uma::kPteLocalRwFlags);
    CHECK(dev.pool.encodePagePte(1, a.slot, a.serial, 0, false, &pte));
    CHECK_EQ(pte & uma::kPteLocalReadFlags, uma::kPteLocalReadFlags);
    // a stale serial encodes nothing
    CHECK(!dev.pool.encodePagePte(1, a.slot, a.serial + 1, 0, true, &pte));
    // free: the GPU is past it (retired >= lastSeq), so it is released now
    dev.gpu.retired = 10;
    CHECK(dev.pool.free(1, a.slot, a.serial, 10) == Status::Ok);
    CHECK_EQ(dev.pool.stats().liveCount, 1u);
    CHECK(dev.pool.free(1, a.slot, a.serial, 10) == Status::NotFound);   // already gone
    // free with the GPU behind: a bounded wait, then quarantine (the GPU never retires here)
    CHECK(dev.pool.free(1, b.slot, b.serial, 11) == Status::Busy);
    const auto st = dev.pool.stats();
    CHECK_EQ(st.quarantinedCount, 1u);
    CHECK(st.faulted);
    // a faulted pool refuses everything and reports zero free
    phx::uma::HighUmaAllocator::Allocation c{};
    CHECK(dev.pool.alloc(1, 4096, 4096, &c) == Status::NoMemory);
    CHECK_EQ(dev.pool.freeBytes(), 0ull);
    CHECK(dev.gpu.ptes.empty());   // nothing mapped in this test
    dev.expectNoLeaks();
}

// The NEGATIVE test: the exact bug class zeroUmaRange's clflush fix addresses. A zeroing that closes the WC
// window WITHOUT the WB_INV leaves the lines dirty; the GPU then reads what was there before. The pool's own
// zeroRange does publish; here the same steps are replayed by hand with the publish skipped, to prove the model
// catches it and that the pool's counter (wc_closed_dirty_lines) is the signal.
static void testDirtyCacheNegative() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    struct phx_os_sim_config cfg{};
    cfg.dirty_cache = 1; cfg.strict_lock_order = 1; cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg);
    const uint64_t kCarve = 0x300000000ull, kBytes = 4096;
    phx_os_sim_carveout_set(os, kCarve, kBytes);
    std::vector<uint8_t> junk(4096, 0xEE);
    phx_os_sim_carveout_gpu_write(os, 0, junk.data(), 4096);
    // (1) the buggy sequence: open, bzero, close -- no publish
    {
        phx_os_mem *w = nullptr;
        CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 4096, kCarve, &w), 0);
        struct phx_os_mem_info wi{}; CHECK_EQ(phx_os_mem_info(os, w, 0, &wi), 0);
        volatile uint8_t *va = static_cast<volatile uint8_t *>(wi.kva);
        for (int i = 0; i < 4096; i++) va[i] = 0;
        phx_os_mem_free(os, w);
        CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 64u);        // the signal: 64 lines closed dirty
        CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0xEEu);        // the GPU still reads the OLD bytes
        CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[4095], 0xEEu);
    }
    // (2) the live fix: open, bzero, WB_INV, close
    phx_os_sim_carveout_set(os, kCarve, kBytes);   // reset the model
    phx_os_sim_carveout_gpu_write(os, 0, junk.data(), 4096);
    phx_os_sim_reset_wc_closed_dirty_lines(os);
    {
        phx_os_mem *w = nullptr;
        CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_WC_ALIAS, 4096, kCarve, &w), 0);
        struct phx_os_mem_info wi{}; CHECK_EQ(phx_os_mem_info(os, w, 0, &wi), 0);
        volatile uint8_t *va = static_cast<volatile uint8_t *>(wi.kva);
        for (int i = 0; i < 4096; i++) va[i] = 0;
        __asm__ __volatile__("sfence" ::: "memory");
        CHECK_EQ(phx_os_cache_maint(os, PHX_OS_CACHE_WB_INV, wi.kva, 4096), 0);
        phx_os_mem_free(os, w);
        CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(os), 0u);
        CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[0], 0u);           // zeroed, as the GPU must see it
        CHECK_EQ(phx_os_sim_carveout_gpu_view(os)[4095], 0u);
    }
    uint32_t obj; uint64_t bytes; phx_os_sim_leaks(os, &obj, &bytes); CHECK_EQ(obj, 0u);
    phx_os_ctx_destroy(os);
}

static void testObserverAndSuspended() {
    SimDev dev;
    dev.pool.setMode(1);
    struct Obs : mm::UmaObserver {
        int allocs = 0, frees = 0, deferred = 0; uint32_t lastSlot = 0;
        void onAllocated(uint32_t s, uint64_t, uint64_t, uint64_t, uint64_t) override { allocs++; lastSlot = s; }
        void onFreed(uint32_t, uint64_t, uint64_t) override { frees++; }
        void onFreeDeferred(uint32_t s, uint64_t, uint64_t) override { deferred++; lastSlot = s; }
    } obs;
    dev.pool.setObserver(&obs);
    phx::uma::HighUmaAllocator::Allocation a{};
    CHECK(dev.pool.alloc(1, 4096, 4096, &a) == Status::Ok);
    CHECK_EQ(obs.allocs, 1); CHECK_EQ(obs.lastSlot, a.slot);
    // while suspended: alloc refuses, free is deferred (Busy), the slot stays the pool's
    dev.pool.setSuspended(true);
    phx::uma::HighUmaAllocator::Allocation b{};
    CHECK(dev.pool.alloc(1, 4096, 4096, &b) == Status::NoMemory);
    CHECK(dev.pool.free(1, a.slot, a.serial, 0) == Status::Busy);
    CHECK_EQ(obs.deferred, 1);
    CHECK_EQ(dev.pool.stats().liveCount, 1u);
    dev.pool.setSuspended(false);
    CHECK(dev.pool.free(1, a.slot, a.serial, 0) == Status::Ok);
    CHECK_EQ(obs.frees, 1);
    CHECK_EQ(dev.pool.stats().liveCount, 0u);
    dev.pool.setObserver(nullptr);
}

// The pinned ensureUmaAdmittedLocked re-runs verifyUmaAliasReadOnly when the cold-boot probe missed the alias.
// Here the shell's verifier starts false (black screen), then reports a match once scanout is live: the pool must
// ask it again on the next alloc and admit without a new probe().
struct FakeAlias final : mm::AliasVerifier {
    bool result = false;
    uint32_t same = 0, total = 0, nonZero = 0;
    int calls = 0;
    bool verifyAlias(uint32_t *s, uint32_t *t, uint32_t *n) override {
        calls++;
        if (s) *s = same;
        if (t) *t = total;
        if (n) *n = nonZero;
        return result;
    }
};

static void testAliasReverifyAdmits() {
    SimDev dev;
    mm::UmaPool::Probe p{};
    mm::FbGeometry noAlias{SimDev::kFbPhys, SimDev::kMcBase, SimDev::kFbBytes, SimDev::kBar0, false};
    CHECK(dev.pool.probe(noAlias, &p));
    dev.pool.setMode(1);
    FakeAlias v;
    dev.pool.setAliasVerifier(&v);
    phx::uma::HighUmaAllocator::Allocation a{};
    CHECK(dev.pool.alloc(1, 4096, 4096, &a) == Status::NoMemory);   // alias still false: refused
    CHECK(v.calls >= 1);
    v.result = true;
    v.same = 4096; v.total = 4096; v.nonZero = 100;
    CHECK(dev.pool.alloc(1, 4096, 4096, &a) == Status::Ok);         // the on-demand re-check admitted it
    CHECK(dev.pool.probeResult().aliasMatched);
    CHECK_EQ(dev.pool.probeResult().aliasSame, 4096u);
    CHECK_EQ(dev.pool.probeResult().aliasTotal, 4096u);
    CHECK_EQ(dev.pool.probeResult().aliasNonZero, 100u);
    CHECK(dev.pool.free(1, a.slot, a.serial, 0) == Status::Ok);
    dev.pool.setAliasVerifier(nullptr);
}

// Stage 10F: the exact backing the shell builds for the VCN coherent arena. A 128 MiB slice of the high-UMA pool
// (mode 2, full high window reserved) is allocated under the dedicated owner id, zeroed by the pool, then mapped as
// ONE contiguous kLocalRw span (SYSTEM=0, SNOOPED=0, MTYPE=4) whose leaves carry physBase + off. Releasing it at
// teardown returns the bytes and leaves nothing allocated.
static void testVcnArenaUmaSlice() {
    SimDev dev;
    // The full high window must be ReservedTypeOnly for mode 2, and the dirty-cache/carve model must cover the
    // 128 MiB slice the allocation will zero (the pilot window is exactly its start).
    phx_os_sim_carveout_set(dev.os, SimDev::kFbPhys + SimDev::kPilotOff, 128ull << 20);
    dev.installReservedEfiMap(SimDev::kFbPhys + SimDev::kPilotOff, SimDev::kFbBytes - SimDev::kPilotOff);
    mm::FbGeometry fb{SimDev::kFbPhys, SimDev::kMcBase, SimDev::kFbBytes, SimDev::kBar0, true};
    mm::UmaPool::Probe p{};
    CHECK(dev.pool.probe(fb, &p));
    CHECK(p.fullHostStatus == uma::HostExclusionStatus::ReservedTypeOnly);
    dev.pool.setMode(2);

    const uint64_t kOwner = 0x56434E41ull;   // VcnHw::kVcnUmaOwnerId ('VCNA')
    phx::uma::HighUmaAllocator::Allocation a{};
    CHECK(dev.pool.alloc(kOwner, 128ull << 20, 2ull << 20, &a) == Status::Ok);
    CHECK_EQ(a.bytes, 128ull << 20);          // one contiguous slice, not 8 chunks
    CHECK_EQ(a.vramOffset & ((2ull << 20) - 1ull), 0ull);
    CHECK_EQ(a.physBase, SimDev::kFbPhys + a.vramOffset);
    CHECK_EQ(a.mcBase, SimDev::kMcBase + a.vramOffset);
    const uint64_t freeAfterAlloc = dev.pool.freeBytes();

    vcn::CoherentPageTable::Span spans[2];
    spans[0].va = a.mcBase;
    spans[0].bytes = a.bytes;
    spans[0].mem = nullptr;
    spans[0].phys = a.physBase;
    spans[1].va = SimDev::kMcBase + 0x0C4A2000ull;   // the VRAM fence page
    spans[1].bytes = 4096;
    spans[1].mem = nullptr;
    spans[1].phys = SimDev::kFbPhys + 0x0C4A2000ull;
    vcn::CoherentPageTable pt;
    CHECK(pt.build(dev.os, spans, 2) == Status::Ok);
    for (uint64_t off = 0; off < a.bytes; off += (2ull << 20)) {
        const uint64_t va = a.mcBase + off;
        const uint64_t leaf = pt.readEntry(va, 3);
        const vm::PteInfo li = vm::decode(leaf);
        CHECK_EQ(leaf, vm::encode(a.physBase + off, vm::kLocalRw));
        CHECK_EQ(li.phys, a.physBase + off);
        CHECK(!li.flags.sys && !li.flags.snooped);   // kLocalRw: the UMA pool's own leaf policy
        CHECK(li.flags.mtype == vm::Mtype::M4);
    }
    pt.destroy();

    CHECK(dev.pool.free(kOwner, a.slot, a.serial, 0) == Status::Ok);
    CHECK(dev.pool.free(kOwner, a.slot, a.serial, 0) == Status::NotFound);   // a second release is clean
    CHECK_EQ(dev.pool.freeBytes(), freeAfterAlloc + (128ull << 20));
    dev.expectNoLeaks();
}

int main() {
    testProbeClassification();
    testAllocZeroFree();
    testDirtyCacheNegative();
    testObserverAndSuspended();
    testAliasReverifyAdmits();
    testVcnArenaUmaSlice();
    printf("test_uma_pool: OK\n");
    return 0;
}
