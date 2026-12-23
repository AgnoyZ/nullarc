// SPDX-License-Identifier: MIT
// test_item74_gpuvm_isolation.cpp — Item #74 Stage 1 offline isolation/lifecycle suite for GPUVM, page tables,
// GART/system mappings, VMID lending, TLB invalidation sequencing and shared-surface teardown. ASan + UBSan.
#include "harness.h"

#include <atomic>
#include <thread>
#include <vector>

#include "phx_vm.h"
#include "phx_mm.h"
#include "mm/surface_share.h"

using namespace phx;
using namespace phx::test;
using namespace phx::vm;

namespace {

constexpr uint64_t kPage = kPageBytes;

uint64_t pageOf(const phx_os_mem *m, phx_os_ctx *os, uint64_t off) {
    struct phx_os_mem_info info{};
    CHECK_EQ(phx_os_mem_info(os, m, off, &info), 0);
    return info.phys;
}

phx_os_mem *allocPages(phx_os_ctx *os, uint32_t pages) {
    phx_os_mem *m = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, static_cast<uint64_t>(pages) * kPage, kPage, &m), 0);
    CHECK(m != nullptr);
    return m;
}

struct IsoVmDev {
    phx_os_ctx *os = nullptr;
    bool ack = true;
    uint32_t tlbWrites = 0;
    std::vector<uint32_t> reqs;
    // Ordering probe: when a TLB invalidation request is written, read `watchVa` in `watchSpace` (if set).
    Space *watchSpace = nullptr;
    uint64_t watchVa = 0;
    uint64_t pteAtReq = 0;
    uint32_t watchedReqs = 0;

    IsoVmDev() {
        struct phx_os_pci_info info{};
        info.bar5_len = 256ull << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1;
        cfg.log_to_stderr = 0;
        cfg.mmio_dwords = 1u << 16;
        phx_os_sim_configure(os, &cfg);
        phx_os_sim_mmio_hook(os, kRegInvEng17Ack,
                             [](void *u) -> uint32_t { return static_cast<IsoVmDev *>(u)->ack ? 0xFFFFu : 0u; },
                             nullptr, this);
        phx_os_sim_mmio_hook(os, kRegInvEng17Req, nullptr,
                             [](void *u, uint32_t v) {
                                 IsoVmDev *d = static_cast<IsoVmDev *>(u);
                                 d->tlbWrites++;
                                 d->reqs.push_back(v);
                                 if (d->watchSpace) {
                                     d->pteAtReq = d->watchSpace->readPte(d->watchVa);
                                     d->watchedReqs++;
                                 }
                             },
                             this);
    }
    ~IsoVmDev() { phx_os_ctx_destroy(os); }
};

struct FixedRetire final : VmidLender::Retire {
    uint64_t r = ~0ull;
    uint64_t gpuRetired() const override { return r; }
};

uint32_t wantReq(uint32_t vmid) { return 0x00F80000u | (1u << vmid) | 1u; }

// ---- 1. multi-VMID isolation, TLB invalidation ordering and release/rebind ---------------------------------------
void testMultiVmidIsolationAndTlbOrdering() {
    IsoVmDev d;
    phx_os_mutex *gpu = phx_os_mutex_alloc(d.os, "gpu", PHX_OS_RANK_GPU);
    FixedRetire retire;
    Space spaces[kMaxCtx];
    VmidLender lender;
    lender.init(d.os, spaces, &retire);

    constexpr uint32_t kCtx = 8;
    phx_os_mem *mems[kCtx];
    for (uint32_t i = 0; i < kCtx; i++) {
        CHECK_EQ(spaces[i].init(d.os), Status::Ok);
        CHECK_EQ(spaces[i].acquire(d.os, 2), Status::Ok);
        mems[i] = allocPages(d.os, 2);
    }
    // Bind the eight hardware VMIDs. Each vmidProgram writes the context's own root and flushes it.
    phx_os_mutex_lock(gpu);
    for (uint32_t i = 0; i < kCtx; i++) {
        Status st = Status::NotReady;
        const uint32_t vmid = lender.bind(i + 1, 0, &st);
        CHECK_EQ(st, Status::Ok);
        CHECK_EQ(vmid, kFirstHwVmid + i);
        CHECK_EQ(lender.ctxOf(vmid), i + 1);
        CHECK_EQ(lender.vmidOf(i + 1), vmid);
        CHECK_EQ(spaces[i].hw, vmid);
    }
    phx_os_mutex_unlock(gpu);
    CHECK_EQ(d.tlbWrites, kCtx);   // one vmidProgram flush per bind
    for (uint32_t i = 0; i < kCtx; i++) {
        CHECK_EQ(d.reqs[i], wantReq(kFirstHwVmid + i));
        // every context has a distinct root page
        for (uint32_t j = 0; j < i; j++) CHECK(spaces[i].rootPhys != spaces[j].rootPhys);
    }

    // All eight contexts map the SAME VA (and a second, context-specific VA) to their own physical pages.
    const uint64_t kCommonVa = 0x2000000000ull;
    uint64_t ownPhys[kCtx];
    for (uint32_t i = 0; i < kCtx; i++) {
        ownPhys[i] = pageOf(mems[i], d.os, 0);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(spaces[i].mapPages(kCommonVa, mems[i], 0, kPage, kSysPage), Status::Ok);
        CHECK_EQ(spaces[i].mapPages(kCommonVa + (static_cast<uint64_t>(i + 1) << 21), mems[i], kPage, kPage,
                                    kSysPage), Status::Ok);
        if (spaces[i].hw) CHECK_EQ(tlbFlush(d.os, spaces[i].hw), Status::Ok);
        phx_os_mutex_unlock(gpu);
    }
    // Every PTE resolves to that context's own page; no cross-VMID aliasing.
    for (uint32_t i = 0; i < kCtx; i++) {
        CHECK_EQ(spaces[i].readPte(kCommonVa), encode(ownPhys[i], kSysPage));
        CHECK_EQ(spaces[i].readPte(kCommonVa + (static_cast<uint64_t>(i + 1) << 21)),
                 encode(pageOf(mems[i], d.os, kPage), kSysPage));
        for (uint32_t j = 0; j < kCtx; j++) {
            if (j == i) continue;
            CHECK(spaces[i].readPte(kCommonVa + (static_cast<uint64_t>(j + 1) << 21)) == 0ull ||
                  j == i);
            CHECK(spaces[j].readPte(kCommonVa) != encode(ownPhys[i], kSysPage));
        }
        CHECK_EQ(spaces[i].readPte(kCommonVa + (static_cast<uint64_t>(i + 1) << 21)) != 0ull, true);
    }
    CHECK_EQ(d.tlbWrites, 2 * kCtx);   // 8 binds + 8 map flushes

    // TLB ordering: on map, the leaf PTE is present when the flush request is written; on unmap it is already zero.
    d.watchSpace = &spaces[2];
    d.watchVa = kCommonVa;
    d.pteAtReq = 0xDEADBEEFull;
    {
        phx_os_mutex_lock(gpu);
        CHECK_EQ(tlbFlush(d.os, spaces[2].hw), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(d.watchedReqs, 1u);
        CHECK_EQ(d.pteAtReq, encode(ownPhys[2], kSysPage));
        CHECK_EQ(d.reqs.back(), wantReq(spaces[2].hw));

        phx_os_mutex_lock(gpu);
        CHECK_EQ(spaces[2].unmap(kCommonVa, kPage), Status::Ok);
        CHECK_EQ(tlbFlush(d.os, spaces[2].hw), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(d.watchedReqs, 2u);
        CHECK_EQ(d.pteAtReq, 0ull);                       // PTE cleared BEFORE invalidation
        CHECK_EQ(spaces[2].readPte(kCommonVa), 0ull);
        // Other VMIDs' mappings at the same VA were untouched by context 2's unmap.
        for (uint32_t i = 0; i < kCtx; i++) {
            if (i == 2) continue;
            CHECK_EQ(spaces[i].readPte(kCommonVa), encode(ownPhys[i], kSysPage));
        }
        CHECK_EQ(spaces[2].readPte(kCommonVa + (3ull << 21)) != 0ull, true);
    }
    // remap and verify the flush observes the new PTE, then check context release + reuse.
    d.watchSpace = &spaces[2];
    d.watchVa = kCommonVa;
    {
        phx_os_mutex_lock(gpu);
        CHECK_EQ(spaces[2].mapPages(kCommonVa, mems[2], 0, kPage, kSysPage), Status::Ok);
        CHECK_EQ(tlbFlush(d.os, spaces[2].hw), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(d.pteAtReq, encode(ownPhys[2], kSysPage));
    }

    // Release ctx 3 (VMID 10), reset its tables, and bind a ninth context: it must get the freed VMID 10 with
    // its own root; ctx 3's old mappings must not leak through the reused hardware VMID.
    CHECK_EQ(spaces[8].init(d.os), Status::Ok);
    CHECK_EQ(spaces[8].acquire(d.os, 2), Status::Ok);
    phx_os_mem *m9 = allocPages(d.os, 1);
    const uint64_t kNewVa = 0x3000000000ull;
    phx_os_mutex_lock(gpu);
    lender.release(3);
    CHECK_EQ(lender.ctxOf(kFirstHwVmid + 2), 0u);
    CHECK_EQ(lender.vmidOf(3), 0u);
    CHECK_EQ(spaces[2].hw, 0u);
    spaces[2].resetTables();
    CHECK(!spaces[2].busy);
    for (uint32_t i = 0; i < 4; i++) {
        CHECK_EQ(spaces[2].readPte(kCommonVa + (static_cast<uint64_t>(i + 1) << 21)), 0ull);
    }
    Status st = Status::NotReady;
    const uint32_t v9 = lender.bind(9, 0, &st);
    CHECK_EQ(st, Status::Ok);
    CHECK_EQ(v9, kFirstHwVmid + 2);
    CHECK_EQ(lender.ctxOf(v9), 9u);
    CHECK_EQ(spaces[8].hw, v9);
    CHECK(spaces[8].rootPhys != spaces[2].rootPhys);
    CHECK_EQ(spaces[8].mapPages(kNewVa, m9, 0, kPage, kSysPage), Status::Ok);
    CHECK_EQ(spaces[8].readPte(kNewVa), encode(pageOf(m9, d.os, 0), kSysPage));
    CHECK_EQ(spaces[8].readPte(kCommonVa), 0ull);
    CHECK_EQ(spaces[2].readPte(kNewVa), 0ull);
    CHECK_EQ(tlbFlush(d.os, v9), Status::Ok);
    phx_os_mutex_unlock(gpu);
    CHECK_EQ(d.reqs.back(), wantReq(v9));
    // no other context sees m9's PTE at that VA
    for (uint32_t i = 0; i < kCtx; i++) {
        if (i == 0 || i == 2) continue;
        CHECK(spaces[i].readPte(kNewVa) != encode(pageOf(m9, d.os, 0), kSysPage));
    }
    // Context 3 re-acquires from its retained chunks and can map fresh after reuse.
    CHECK_EQ(spaces[2].acquire(d.os, 2), Status::Ok);
    phx_os_mutex_lock(gpu);
    CHECK_EQ(spaces[2].mapPages(kCommonVa, mems[2], kPage, kPage, kLocalRw), Status::Ok);
    phx_os_mutex_unlock(gpu);
    CHECK_EQ(spaces[2].readPte(kCommonVa), encode(pageOf(mems[2], d.os, kPage), kLocalRw));
    CHECK_EQ(spaces[2].readPte(kCommonVa + (3ull << 21)), 0ull);   // old identity still gone

    // clean teardown: release VMIDs, reset tables, release chunks, zero leaks
    for (uint32_t i = 1; i <= 9; i++) lender.release(i);
    for (uint32_t i = 0; i < kCtx; i++) spaces[i].resetTables();
    spaces[2].resetTables();
    spaces[8].resetTables();
    for (uint32_t i = 0; i < kCtx; i++) phx_os_mem_free(d.os, mems[i]);
    phx_os_mem_free(d.os, m9);
    for (uint32_t i = 0; i < kCtx; i++) spaces[i].releaseChunks();
    spaces[8].releaseChunks();
    phx_os_mutex_free(gpu);
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(d.os, &objs, &bytes);
    CHECK_EQ(objs, 0u);
    CHECK_EQ(bytes, 0ull);
    CHECK(phx_os_sim_last_violation(d.os) == nullptr);
    printf("  multi-VMID isolation + TLB ordering + rebind: OK\n");
}

// ---- 2. prepareRange adversarial arithmetic/boundary + reservation accounting ------------------------------------
void testPrepareRangeAdversarial() {
    IsoVmDev d;
    {
        Space s;
        CHECK_EQ(s.init(d.os), Status::Ok);
        // Wrap / overflow / unaligned / empty must all be BadArgument without scanning.
        CHECK_EQ(s.prepareRange(~0ull - 4095, 4096, 0), Status::BadArgument);
        CHECK_EQ(s.prepareRange(~0ull - 4095, 8192, 0), Status::BadArgument);
        CHECK_EQ(s.prepareRange(0x1000, 4095, 0), Status::BadArgument);
        CHECK_EQ(s.prepareRange(0x1000, 0, 0), Status::BadArgument);
        CHECK_EQ(s.prepareRange(0x1001, 4096, 0), Status::BadArgument);
        CHECK_EQ(s.prepareRange(1ull << 48, 4096, 0), Status::BadArgument);
        CHECK_EQ(s.prepareRange((1ull << 48) - 4096, 8192, 0), Status::BadArgument);
        CHECK_EQ(s.prepareRange(0x1000, (1ull << 48), 0), Status::BadArgument);
        CHECK_EQ(s.prepareRange(0x1000, ~0ull, 0), Status::BadArgument);
        CHECK_EQ(s.reserved, 0u);
        CHECK_EQ(s.used, 0u);
    }
    {
        // A huge aligned range inside 48 bits must be refused promptly by the table budget, not by iterating
        // every 2 MiB window (up to 67M iterations for a 128 TiB request).
        Space s;
        CHECK_EQ(s.init(d.os), Status::Ok);
        const uint64_t t0 = phx_os_time_ns(d.os);
        CHECK_EQ(s.prepareRange(0x1000, 1ull << 47, 0), Status::NoResources);
        const uint64_t dt = phx_os_time_ns(d.os) - t0;
        CHECK(dt < 100ull * 1000000ull);
        CHECK_EQ(s.used, 0u);
    }
    {
        // Exact reservation counts for single-window, L1-boundary and L2-boundary ranges.
        Space s;
        CHECK_EQ(s.init(d.os), Status::Ok);
        CHECK_EQ(s.prepareRange(0x100000ull, 2ull << 20, 0), Status::Ok);   // 2 MiB windows [0,2M),[2M,4M)
        CHECK_EQ(s.reserved, 5u);                                          // root + L2 dir + L1 dir + 2 leaves
        // crossing a 1 GiB (L1 table) boundary adds a second intermediate table
        Space s1;
        CHECK_EQ(s1.init(d.os), Status::Ok);
        CHECK_EQ(s1.prepareRange((1ull << 30) - 4096, 8192, 0), Status::Ok);
        CHECK_EQ(s1.reserved, 6u);
        // crossing a 512 GiB (L2 table) boundary adds a second top directory and resets the L1 count
        Space s2;
        CHECK_EQ(s2.init(d.os), Status::Ok);
        CHECK_EQ(s2.prepareRange((1ull << 39) - 4096, 8192, 0), Status::Ok);
        CHECK_EQ(s2.reserved, 7u);
        // Item 268: usedNow + need beyond kMaxTables is refused cleanly with NoResources instead of silently
        // clamping the reservation to kMaxTables (the old clamp returned Ok and failed late inside walk()).
        CHECK_EQ(s2.prepareRange(0x1000, 4096, kMaxTables - 2), Status::NoResources);
        CHECK_EQ(s2.reserved, 7u);                 // unchanged: the refusal reserved nothing
        s.releaseChunks(); s1.releaseChunks(); s2.releaseChunks();
    }
    {
        // Top-of-VA boundary: exactly the last 4 KiB page of the 48-bit space is valid and mappable.
        Space s;
        CHECK_EQ(s.init(d.os), Status::Ok);
        CHECK_EQ(s.acquire(d.os, 4), Status::Ok);
        phx_os_mem *m = allocPages(d.os, 1);
        const uint64_t topVa = kVaMask + 1 - kPage;
        CHECK_EQ(s.prepareRange(topVa, kPage, s.used), Status::Ok);
        phx_os_mutex *gpu = phx_os_mutex_alloc(d.os, "gpu", PHX_OS_RANK_GPU);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapPages(topVa, m, 0, kPage, kSysPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(s.readPte(topVa), encode(pageOf(m, d.os, 0), kSysPage));
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.unmap(topVa, kPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(s.readPte(topVa), 0ull);
        phx_os_mutex_free(gpu);
        phx_os_mem_free(d.os, m);
        s.releaseChunks();
    }
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(d.os, &objs, &bytes);
    CHECK_EQ(objs, 0u);
    CHECK_EQ(bytes, 0ull);
    printf("  prepareRange overflow/boundary/reservation: OK\n");
}

// ---- 3. invalid/overlapping/boundary map/unmap rejection, rollback, split/merge, revoke, reset ---------------
void testMapUnmapAdversarialAndTeardown() {
    IsoVmDev d;
    phx_os_mutex *gpu = phx_os_mutex_alloc(d.os, "gpu", PHX_OS_RANK_GPU);
    Space s;
    CHECK_EQ(s.init(d.os), Status::Ok);
    CHECK_EQ(s.acquire(d.os, 8), Status::Ok);
    phx_os_mem *m = allocPages(d.os, 8);
    const uint64_t base = 0x4000000000ull;

    auto contains = [&](uint64_t va) { return s.readPte(va) != 0ull; };
    phx_os_mutex_lock(gpu);
    // Invalid maps are rejected before touching a single PTE; none of them may clear an existing mapping.
    CHECK_EQ(s.mapPages(base, nullptr, 0, kPage, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages(base + 1, m, 0, kPage, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages(base, m, 1, kPage, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages(base, m, 0, 0, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages(base, m, 0, 100, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages(base, m, 0, kPage + 1, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages(1ull << 48, m, 0, kPage, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages((1ull << 48) - kPage, m, 0, 2 * kPage, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages(~0ull - kPage + 1, m, 0, kPage, kSysPage), Status::BadArgument);
    CHECK_EQ(s.mapPages(base, m, 0, 8 * kPage + kPage, kSysPage), Status::Faulted);   // beyond mem -> rollback
    CHECK_EQ(s.mapPages(base, m, ~0ull - 4095, 8192, kSysPage), Status::BadArgument); // off+bytes wrap
    CHECK_EQ(s.mapPages(base, m, 0, kPage, kSysPage), Status::Ok);
    // The low-level walk is a PTE writer: remapping an already-mapped VA updates that leaf in place. The
    // no-overlap policy belongs to BoTable's map table, tested in the UMA/BO suite.
    CHECK_EQ(s.mapPages(base, m, kPage, kPage, kSysPage), Status::Ok);
    CHECK_EQ(s.readPte(base), encode(pageOf(m, d.os, kPage), kSysPage));
    CHECK_EQ(s.mapPages(base, m, 0, kPage, kSysPage), Status::Ok);
    CHECK(contains(base));                                                   // untouched by rejections
    // Invalid unmaps must leave the valid mapping in place.
    CHECK_EQ(s.unmap(base + 1, kPage), Status::BadArgument);
    CHECK_EQ(s.unmap(base, 0), Status::BadArgument);
    CHECK_EQ(s.unmap(base, kPage + 1), Status::BadArgument);
    CHECK_EQ(s.unmap((1ull << 48) - kPage, 2 * kPage), Status::BadArgument);
    CHECK_EQ(s.unmap(~0ull - kPage + 1, kPage), Status::BadArgument);
    CHECK_EQ(s.unmap(base, kPage), Status::Ok);
    CHECK(!contains(base));
    // unmapping an already-empty range is Ok (idempotent)
    CHECK_EQ(s.unmap(base, kPage), Status::Ok);
    phx_os_mutex_unlock(gpu);

    // Partial/full range map then unmap of interior pages keeps the boundary leaves.
    phx_os_mutex_lock(gpu);
    CHECK_EQ(s.mapPages(base, m, 0, 4 * kPage, kSysPage), Status::Ok);
    CHECK_EQ(s.unmap(base + kPage, 2 * kPage), Status::Ok);
    CHECK(contains(base));
    CHECK(!contains(base + kPage));
    CHECK(!contains(base + 2 * kPage));
    CHECK(contains(base + 3 * kPage));
    CHECK_EQ(s.unmap(base, kPage), Status::Ok);
    CHECK(contains(base + 3 * kPage));
    CHECK_EQ(s.unmap(base + 3 * kPage, kPage), Status::Ok);
    CHECK(!contains(base + 3 * kPage));
    phx_os_mutex_unlock(gpu);

    // Encoder refusal mid-range rolls the whole range back (including pages already written).
    {
        struct Refuse { uint64_t at; } st{3 * kPage};
        auto enc = [](void *c, uint64_t off) -> uint64_t {
            const Refuse *r = static_cast<const Refuse *>(c);
            return off == r->at ? 0ull : encode(0x910000000ull + off, kSysPage);
        };
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapEncoded(base + 0x200000, 0, 8 * kPage, enc, &st), Status::Faulted);
        phx_os_mutex_unlock(gpu);
        for (uint32_t i = 0; i < 8; i++) CHECK_EQ(s.readPte(base + 0x200000 + i * kPage), 0ull);
    }

    // Reservation exhaustion mid-map: rollback of the failed call, earlier leaves preserve, then grow + retry.
    {
        Space s3;
        CHECK_EQ(s3.init(d.os), Status::Ok);
        CHECK_EQ(s3.acquire(d.os, 1), Status::Ok);   // reserves root + dirs + 1 leaf
        const uint64_t b3 = 0x5000000000ull;
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s3.mapPages(b3, m, 0, kPage, kSysPage), Status::Ok);                // uses dirs + leaf
        CHECK_EQ(s3.mapPages(b3 + (2ull << 20), m, kPage, kPage, kSysPage), Status::Ok);  // reuses dirs, new leaf
        CHECK_EQ(s3.used, s3.reserved);
        CHECK_EQ(s3.mapPages(b3 + (4ull << 20), m, 2 * kPage, kPage, kSysPage), Status::NoResources);
        CHECK_EQ(s3.readPte(b3 + (4ull << 20)), 0ull);
        CHECK(s3.readPte(b3) != 0ull);
        CHECK(s3.readPte(b3 + (2ull << 20)) != 0ull);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(s3.prepareRange(b3 + (4ull << 20), kPage, s3.used), Status::Ok);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s3.mapPages(b3 + (4ull << 20), m, 2 * kPage, kPage, kSysPage), Status::Ok);
        CHECK_EQ(s3.readPte(b3 + (4ull << 20)), encode(pageOf(m, d.os, 2 * kPage), kSysPage));
        // revokePhys clears only leaves in the physical range; directory pages (chunk phys) are never revoked.
        const uint64_t p1 = pageOf(m, d.os, kPage);
        uint32_t chunkLeaves = 0;
        for (uint32_t k = 0; k < kPtChunks && s3.chunk[k]; k++)
            chunkLeaves += s3.revokePhys(s3.chunkPhys[k], s3.chunkPhys[k] + kPtChunkBytes);
        CHECK_EQ(chunkLeaves, 0u);
        CHECK_EQ(s3.revokePhys(p1, p1 + kPage), 1u);
        CHECK_EQ(s3.readPte(b3 + (2ull << 20)), 0ull);
        CHECK(s3.readPte(b3) != 0ull);
        CHECK(s3.readPte(b3 + (4ull << 20)) != 0ull);
        // resetTables zeroes every leaf and directory, clears busy/hw, keeps chunks; re-acquire reuses them.
        const uint64_t root3 = s3.rootPhys;
        s3.resetTables();
        CHECK(!s3.busy);
        CHECK_EQ(s3.used, 1u);
        CHECK_EQ(s3.readPte(b3), 0ull);
        phx_os_mutex_unlock(gpu);
        uint32_t chunksBefore = 0, chunksAfter = 0;
        for (uint32_t k = 0; k < kPtChunks; k++) chunksBefore += s3.chunk[k] != nullptr;
        CHECK_EQ(s3.acquire(d.os, 1), Status::Ok);
        for (uint32_t k = 0; k < kPtChunks; k++) chunksAfter += s3.chunk[k] != nullptr;
        CHECK_EQ(chunksAfter, chunksBefore);
        CHECK_EQ(s3.rootPhys, root3);
        CHECK_EQ(s3.readPte(b3), 0ull);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s3.mapPages(b3, m, 3 * kPage, kPage, kSysPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(s3.readPte(b3), encode(pageOf(m, d.os, 3 * kPage), kSysPage));
        phx_os_mutex_lock(gpu);
        s3.resetTables();
        phx_os_mutex_unlock(gpu);
        s3.releaseChunks();
    }

    phx_os_mutex_lock(gpu);
    s.resetTables();
    phx_os_mutex_unlock(gpu);
    s.releaseChunks();
    phx_os_mem_free(d.os, m);
    phx_os_mutex_free(gpu);
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(d.os, &objs, &bytes);
    CHECK_EQ(objs, 0u);
    CHECK_EQ(bytes, 0ull);
    CHECK(phx_os_sim_last_violation(d.os) == nullptr);
    printf("  map/unmap rejection + rollback + split/merge/revoke/reset: OK\n");
}

// ---- 4. abrupt client teardown with active BOs/maps/shared backing in isolated VMIDs ---------------------------
struct IsoGpu final : mm::GpuMapper, mm::RetireSource {
    phx_os_ctx *os = nullptr;
    bool ready = true;
    uint64_t retired = 0;
    struct Rec { uint32_t vmid; uint64_t va, size, phys; phx_os_mem *mem; bool shared, writable, active; };
    std::vector<Rec> recs;
    std::vector<uint32_t> unmapVmids;
    bool gpuReady() const override { return ready; }
    uint64_t gpuRetired() const override { return retired; }
    bool gpuBusy(uint64_t seq) const override { return ready && seq != 0 && retired < seq; }
    bool add(uint32_t vmid, uint64_t va, phx_os_mem *m, uint64_t off, uint64_t size, bool shared, bool writable) {
        struct phx_os_mem_info info{};
        if (!m || phx_os_mem_info(os, m, off, &info) != 0) return false;
        recs.push_back(Rec{vmid, va, size, info.phys, m, shared, writable, true});
        return true;
    }
    bool mapSys(uint32_t vmid, uint64_t va, phx_os_mem *m, uint64_t off, uint64_t size) override {
        return add(vmid, va, m, off, size, false, false);
    }
    bool mapShared(uint32_t vmid, uint64_t va, phx_os_mem *m, uint64_t off, uint64_t size,
                   bool writable) override {
        return add(vmid, va, m, off, size, true, writable);
    }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override {
        return false;
    }
    bool unmap(uint32_t vmid, uint64_t va, uint64_t size) override {
        unmapVmids.push_back(vmid);
        bool hit = false;
        for (auto &r : recs) {
            if (r.active && r.vmid == vmid && r.va == va && r.size == size) {
                r.active = false;
                hit = true;
            }
        }
        return hit;
    }
    uint32_t activeFor(uint32_t vmid) const {
        uint32_t n = 0;
        for (const auto &r : recs) n += (r.active && r.vmid == vmid) ? 1u : 0u;
        return n;
    }
    uint32_t activeAt(uint64_t va) const {
        uint32_t n = 0;
        for (const auto &r : recs) n += (r.active && r.va == va) ? 1u : 0u;
        return n;
    }
    const Rec *find(uint32_t vmid, uint64_t va) const {
        for (const auto &r : recs)
            if (r.vmid == vmid && r.va == va) return &r;
        return nullptr;
    }
};

struct IdentityCounter { uint32_t released = 0; };
void countIdentity(void *user, void *identity) {
    (void)identity;
    static_cast<IdentityCounter *>(user)->released++;
}

bool entropyFn(void *u, void *buf, size_t len) {
    if (!buf || len == 0 || !u) return false;
    uint64_t x = *static_cast<uint64_t *>(u);
    if (x == 0) x = 0x9E3779B97F4A7C15ull;
    uint8_t *p = static_cast<uint8_t *>(buf);
    for (size_t i = 0; i < len; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        p[i] = static_cast<uint8_t>(x >> 24);
    }
    *static_cast<uint64_t *>(u) = x;
    return true;
}

struct FakeSurface { uint32_t id; };

mm::SurfaceLayout bgra64(uint32_t plane = 0) {
    mm::SurfaceLayout l{};
    l.format = static_cast<uint32_t>(mm::PixelFormat::Bgra8);
    l.width = 64; l.height = 64; l.pitch = 256;
    l.offset = 0; l.length = 16384; l.plane = plane;
    return l;
}

phx_os_ctx *makeIsoOs() {
    struct phx_os_pci_info info{};
    info.vendor = 0x1002;
    info.device = 0x1900;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg);
    return os;
}

void testAbruptClientSharedTeardown() {
    phx_os_ctx *os = makeIsoOs();
    IsoGpu gpu;
    gpu.os = os;
    mm::WiredBudget budget;
    budget.init(os);
    uint64_t entropyState = 0x123456789ABCDEFull;
    IdentityCounter ids;
    mm::SurfaceShare sh;
    CHECK(sh.init(os, nullptr, 0x19001002ull, countIdentity, &ids, entropyFn, &entropyState) == Status::Ok);

    mm::BoTable a, b;
    CHECK(a.init(os, 0xA1, &budget, nullptr, &gpu, 8, mm::Budgets{}, nullptr, &sh) == Status::Ok);
    CHECK(b.init(os, 0xB2, &budget, nullptr, &gpu, 9, mm::Budgets{}, nullptr, &sh) == Status::Ok);

    // Client A owns ordinary GTT + visible BOs (one mapped, one deferred zombie) and exports a shared plane.
    mm::BoHandle aGtt{}, aVis{}, aZombie{};
    uint64_t sz = 0; uint32_t dom = 0, bits = 0;
    CHECK_EQ(a.create(mm::BoCreateIn{32 * 1024, 0, mm::kDomainGtt, 0}, &aGtt, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(a.create(mm::BoCreateIn{16 * 1024, 0, mm::kDomainVram, 0}, &aVis, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(a.create(mm::BoCreateIn{8 * 1024, 0, mm::kDomainGtt, 0}, &aZombie, &sz, &dom, &bits), Status::Ok);
    const uint64_t vaAGtt = 0x6000000000ull, vaAVis = 0x6000100000ull, vaAZombie = 0x6000200000ull;
    CHECK_EQ(a.map(mm::toUserspace(aGtt), vaAGtt, 0, 4096, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(a.map(mm::toUserspace(aVis), vaAVis, 0, 4096, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(a.map(mm::toUserspace(aZombie), vaAZombie, 0, 4096, 0, mm::kVaOpMap), Status::Ok);
    gpu.retired = 0;
    CHECK_EQ(a.free(mm::toUserspace(aZombie), 5), Status::Ok);   // zombie with active map until closeAll
    CHECK_EQ(a.zombieCount(), 1u);

    const mm::SurfaceLayout L = bgra64();
    FakeSurface surf{0x4242};
    phx_os_mem *smem = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, L.length, 4096, &smem), 0);
    mm::SharedRef ra{}, rb{};
    uint64_t cookie = 0;
    phx_os_mem *canon = nullptr;
    CHECK_EQ(sh.exportBacking(0x4242, L, smem, mm::ShareRead | mm::ShareWrite, 100, &surf, &ra, &cookie, &canon),
             Status::Ok);
    CHECK(canon == smem);
    mm::BoHandle aShared{};
    CHECK_EQ(a.createShared(ra, canon, L.length, mm::ShareRead | mm::ShareWrite, 0x4242, 0, &aShared), Status::Ok);
    const uint64_t vaAShared = 0x6000300000ull;
    CHECK_EQ(a.map(mm::toUserspace(aShared), vaAShared, 0, L.length, 0, mm::kVaOpMap), Status::Ok);

    // Client B imports into its own VMID at a different VA; it sees the same canonical backing.
    phx_os_mem *memB = nullptr;
    mm::SurfaceLayout lb{};
    CHECK_EQ(sh.importBacking(cookie, 0x4242, 0, mm::ShareRead, 200, &surf, &rb, &memB, &lb), Status::Ok);
    CHECK(memB == canon);
    mm::BoHandle bShared{};
    CHECK_EQ(b.createShared(rb, memB, L.length, mm::ShareRead, 0x4242, 0, &bShared), Status::Ok);
    const uint64_t vaBShared = 0x7000300000ull;
    CHECK_EQ(b.map(mm::toUserspace(bShared), vaBShared, 0, L.length, 0, mm::kVaOpMap), Status::Ok);

    const IsoGpu::Rec *rA = gpu.find(8, vaAShared);
    const IsoGpu::Rec *rB = gpu.find(9, vaBShared);
    CHECK(rA && rB);
    CHECK(rA->mem == canon && rB->mem == canon);
    CHECK_EQ(rA->phys, rB->phys);
    CHECK(rA->writable && !rB->writable);
    CHECK_EQ(gpu.activeFor(8), 3u);   // zombie free unmapped its BO immediately; backing stays deferred
    CHECK_EQ(gpu.activeFor(9), 1u);
    CHECK_EQ(sh.stats().live, 1u);
    CHECK_EQ(sh.stats().refs, 2u);   // A exporter + B importer

    // Abrupt client teardown (no per-BO frees): closeAll drains live BOs, zombie and maps in VMID 8 only.
    const size_t unmapsBeforeA = gpu.unmapVmids.size();
    a.closeAll();
    for (size_t i = unmapsBeforeA; i < gpu.unmapVmids.size(); i++) CHECK_EQ(gpu.unmapVmids[i], 8u);
    CHECK_EQ(gpu.activeFor(8), 0u);
    CHECK_EQ(gpu.activeFor(9), 1u);              // B's mapping into the same backing is untouched
    CHECK(gpu.activeAt(vaAShared) == 0u);        // no dangling A map remains
    CHECK(gpu.activeAt(vaBShared) == 1u);
    const mm::Stats sa = a.stats();
    CHECK_EQ(sa.liveBos, 0u); CHECK_EQ(sa.zombies, 0u); CHECK_EQ(sa.liveMaps, 0u);
    CHECK_EQ(sa.freeSlots, mm::kMaxBos - 1);
    CHECK_EQ(sa.visUsed + sa.gttUsed + sa.hostUsed + sa.sharedUsed + sa.umaUsed, 0ull);
    CHECK_EQ(budget.bytes(), 0);
    CHECK_EQ(sh.stats().live, 1u);
    CHECK_EQ(sh.stats().refs, 1u);
    CHECK_EQ(sh.stats().freed, 0u);
    {
        struct phx_os_mem_info mi{};
        CHECK_EQ(phx_os_mem_info(os, canon, 0, &mi), 0);   // backing still alive for B
    }
    a.closeAll();   // idempotent, no underflow, no extra unmap on VMID 9
    CHECK_EQ(gpu.activeFor(9), 1u);
    CHECK_EQ(sh.stats().live, 1u);

    // B's ordinary close drops the last reference; backing is freed once and the identity returned once.
    b.closeAll();
    CHECK_EQ(gpu.activeFor(9), 0u);
    CHECK_EQ(sh.stats().live, 0u);
    CHECK_EQ(sh.stats().refs, 0u);
    CHECK_EQ(sh.stats().freed, 1u);
    CHECK_EQ(ids.released, 1u);
    // canon was freed by the last release; the context leak check below proves no backing remains allocated.
    a.destroy();
    b.destroy();
    sh.destroy();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u);
    CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
    printf("  abrupt client close with shared surface / VMID isolation: OK\n");
}

// ---- 5. SurfaceShare liveSnapshot(query beyond max) and concurrent invalidate monotonicity -----------------------
void testSurfaceShareSnapshotAndInvalidateRace() {
    phx_os_ctx *os = makeIsoOs();
    uint64_t entropyState = 0xCAFEBABE12345678ull;
    IdentityCounter ids;
    mm::SurfaceShare sh;
    CHECK(sh.init(os, nullptr, 0x19001002ull, countIdentity, &ids, entropyFn, &entropyState) == Status::Ok);

    // liveSnapshot: queryRaw naming the THIRD live entry must resolve queryLifeOut even when max == 1, and
    // completeness must report false because the array was truncated.
    const mm::SurfaceLayout L = bgra64();
    FakeSurface s[3] = {{0xB001}, {0xB002}, {0xB003}};
    phx_os_mem *m[3];
    mm::SharedRef r[3];
    uint64_t c[3];
    for (int i = 0; i < 3; i++) {
        m[i] = nullptr;
        CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, L.length, 4096, &m[i]), 0);
        phx_os_mem *cn = nullptr;
        CHECK(sh.exportBacking(0xB001u + static_cast<uint32_t>(i), L, m[i], mm::ShareRead, 10 + i, &s[i], &r[i],
                               &c[i], &cn) == Status::Ok);
        CHECK(cn == m[i]);
    }
    uint64_t allLives[8] = {};
    bool completeAll = false;
    uint32_t nAll = sh.liveSnapshot(r[2].raw, allLives, 8, &completeAll, nullptr);
    CHECK_EQ(nAll, 3u);
    CHECK(completeAll);
    const uint64_t lifeR3 = allLives[2];

    uint64_t one[1] = {};
    bool completeOne = true;
    uint64_t queryLife = 0;
    const uint32_t nOne = sh.liveSnapshot(r[2].raw, one, 1, &completeOne, &queryLife);
    CHECK_EQ(nOne, 1u);
    CHECK(!completeOne);
    CHECK_EQ(one[0], allLives[0]);
    CHECK_EQ(queryLife, lifeR3);
    // querying a live entry that IS inside the returned slice also resolves; a stale ref yields 0.
    queryLife = 0; completeOne = true;
    CHECK_EQ(sh.liveSnapshot(r[1].raw, one, 1, &completeOne, &queryLife), 1u);
    CHECK(!completeOne);
    CHECK_EQ(queryLife, allLives[1]);
    queryLife = 0xFFFFull;
    CHECK_EQ(sh.liveSnapshot(0x7FFFFFFFu, one, 1, &completeOne, &queryLife), 1u);
    CHECK_EQ(queryLife, 0ull);

    // Concurrent invalidate(): with the monotonic check under lock, exactly one caller advances the epoch and all
    // others see BadArgument. Previously the check ran outside the lock and multiple threads could return Ok.
    constexpr int kN = 8, kRounds = 60;
    uint64_t nextEpoch = sh.epoch() + 1;
    for (int round = 0; round < kRounds; round++) {
        std::atomic<int> ready{0}, go{0}, okCount{0}, badCount{0};
        std::vector<std::thread> th;
        const uint64_t target = nextEpoch;
        for (int i = 0; i < kN; i++) {
            th.emplace_back([&] {
                ready.fetch_add(1, std::memory_order_release);
                while (go.load(std::memory_order_acquire) == 0) std::this_thread::yield();
                const Status r = sh.invalidate(target);
                if (r == Status::Ok) okCount.fetch_add(1, std::memory_order_relaxed);
                else if (r == Status::BadArgument) badCount.fetch_add(1, std::memory_order_relaxed);
            });
        }
        while (ready.load(std::memory_order_acquire) < kN) std::this_thread::yield();
        go.store(1, std::memory_order_release);
        for (auto &x : th) x.join();
        CHECK_EQ(okCount.load(), 1);
        CHECK_EQ(badCount.load(), kN - 1);
        CHECK_EQ(sh.epoch(), target);
        nextEpoch++;
    }
    // after invalidation every entry is revoked; releasing every ref drains cleanly
    for (int i = 0; i < 3; i++) CHECK_EQ(sh.release(r[i], 10 + i), Status::Ok);
    CHECK_EQ(sh.stats().live, 0u);
    CHECK_EQ(sh.stats().revoked, 0u);
    CHECK_EQ(sh.stats().freed, 3u);
    sh.destroy();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u);
    CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
    printf("  SurfaceShare liveSnapshot query-beyond-max + concurrent invalidate: OK\n");
}

} // namespace

int main() {
    testMultiVmidIsolationAndTlbOrdering();
    testPrepareRangeAdversarial();
    testMapUnmapAdversarialAndTeardown();
    testAbruptClientSharedTeardown();
    testSurfaceShareSnapshotAndInvalidateRace();
    printf("test_item74_gpuvm_isolation: OK\n");
    return 0;
}
