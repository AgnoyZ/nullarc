// SPDX-License-Identifier: MIT
// test_item74_uma_bo_stress.cpp — Item #74 Stage 1 offline stress/adversarial suite for the 4 GiB UMA pool and
// BO management. ASan + UBSan.
//
// Covers:
//   * high-UMA fragmentation/coalescing, 2 MiB alignment, full-window exhaustion, the 2048-slot allocator cap;
//   * BoTable per-client quotas, all-client WiredBudget cap exhaustion with zero-leak OOM unwind, exact telemetry
//     across deferred zombie retirement and closeAll, saturating counters and idempotent teardown;
//   * the deterministic re-entrant releaseCommon() regression (reapLocked drops lock_ around backing release);
//   * concurrent multi-client create/map/free churn and the importHost() quota re-check race.
#include "harness.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "PhxTelemetry.h"

using namespace phx;
using namespace phx::test;

namespace {

constexpr int32_t kPidA = 4101;
constexpr int32_t kPidB = 4102;
constexpr uint64_t kKiB = 1024ull;
constexpr uint64_t kMiB = 1024ull * 1024ull;

void checkNoLeaks(phx_os_ctx *os) {
    uint32_t objs = 1;
    uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u);
    CHECK_EQ(bytes, 0ull);
}

bool overlaps(uint64_t a, uint64_t abytes, uint64_t b, uint64_t bbytes) {
    return a < b + bbytes && b < a + abytes;
}

struct TrackerObserver final : public mm::MemoryObserver {
    telemetry::PhxTelemetryTracker *tracker = nullptr;
    int32_t pid = 0;
    int64_t vram = 0, gtt = 0, host = 0;
    uint32_t calls = 0;
    TrackerObserver(telemetry::PhxTelemetryTracker *t, int32_t p) : tracker(t), pid(p) {}
    void onMemory(int64_t vramDelta, int64_t gttDelta, int64_t hostDelta) override {
        calls++;
        vram += vramDelta;
        gtt += gttDelta;
        host += hostDelta;
        tracker->addMemory(pid, vramDelta, gttDelta, hostDelta);
    }
};

const PhxPidTelemetry *pidEntry(const PhxGpuTelemetrySnapshot &s, int32_t pid) {
    for (uint32_t i = 0; i < s.pidCount; i++)
        if (s.pids[i].pid == pid) return &s.pids[i];
    return nullptr;
}

PhxGpuTelemetrySnapshot snap(telemetry::PhxTelemetryTracker &t) {
    PhxGpuTelemetrySnapshot s{};
    t.snapshot(s, 1000000000ull, 4096ull << 20, 2048ull << 20);
    return s;
}

// ---- 1. high-UMA fragmentation / coalescing / 2 MiB alignment / slot cap ----------------------------------------
void testUmaFragmentationCoalescingAlignment() {
    SimDev dev(true /* dirty cache: zeroing must publish */);
    dev.pool.setMode(1);
    const uint64_t kPilot = SimDev::kPilotBytes;

    // 32 x 2 MiB exactly fills the 64 MiB pilot window, every block 2 MiB aligned and GPU-visible zeroed.
    std::vector<phx::uma::HighUmaAllocator::Allocation> big;
    for (int i = 0; i < 32; i++) {
        phx::uma::HighUmaAllocator::Allocation a{};
        CHECK(dev.pool.alloc(1, 2 * kMiB, 2 * kMiB, &a) == Status::Ok);
        CHECK_EQ(a.bytes, 2 * kMiB);
        CHECK_EQ(a.vramOffset & ((2 * kMiB) - 1), 0ull);
        CHECK_EQ(a.physBase, SimDev::kFbPhys + a.vramOffset);
        CHECK_EQ(a.mcBase, SimDev::kMcBase + a.vramOffset);
        for (const auto &p : big)
            CHECK(!overlaps(a.vramOffset, a.bytes, p.vramOffset, p.bytes));
        const uint8_t *g = gpuView(dev.os);
        const uint64_t idx = a.vramOffset - SimDev::kPilotOff;
        CHECK_EQ(g[idx], 0u);
        CHECK_EQ(g[idx + a.bytes - 1], 0u);
        big.push_back(a);
    }
    {
        const auto st = dev.pool.stats();
        CHECK_EQ(st.liveCount, 32u);
        CHECK_EQ(st.usedBytes, kPilot);
        CHECK_EQ(dev.pool.freeBytes(), 0ull);
        CHECK(!st.faulted);
        CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(dev.os), 0u);
        phx::uma::HighUmaAllocator::Allocation over{};
        CHECK(dev.pool.alloc(1, 4096, 4096, &over) == Status::NoMemory);
    }

    // Fragment: free every odd 2 MiB block (16 x 2 MiB holes), then fill all 32 MiB with 256 KiB blocks.
    for (int i = 1; i < 32; i += 2) {
        CHECK(dev.pool.free(1, big[i].slot, big[i].serial, 0) == Status::Ok);
        big[i].serial = 0;
    }
    std::vector<phx::uma::HighUmaAllocator::Allocation> small;
    small.reserve(128);
    for (int i = 0; i < 128; i++) {
        phx::uma::HighUmaAllocator::Allocation a{};
        CHECK(dev.pool.alloc(2, 256 * kKiB, 4096, &a) == Status::Ok);
        CHECK_EQ(a.bytes, 256 * kKiB);
        for (int j = 0; j < 32; j++)
            if (big[j].serial != 0) CHECK(!overlaps(a.vramOffset, a.bytes, big[j].vramOffset, big[j].bytes));
        for (const auto &p : small) CHECK(!overlaps(a.vramOffset, a.bytes, p.vramOffset, p.bytes));
        small.push_back(a);
    }
    CHECK_EQ(dev.pool.stats().usedBytes, kPilot);
    {
        phx::uma::HighUmaAllocator::Allocation extra{};
        CHECK(dev.pool.alloc(1, 4096, 4096, &extra) == Status::NoMemory);
    }
    // Punch one 256 KiB hole in each 2 MiB region: 16 disjoint holes, 4 MiB free in total, yet no 2 MiB contiguous
    // span exists. Coalescing must not invent one, and sub-MiB allocations must still succeed.
    uint32_t regionSeen[32] = {};
    int punched = 0;
    for (size_t i = 0; i < small.size();) {
        const uint32_t region = static_cast<uint32_t>((small[i].vramOffset - SimDev::kPilotOff) >> 21);
        if (region < 32 && regionSeen[region] == 0) {
            regionSeen[region] = 1;
            CHECK(dev.pool.free(2, small[i].slot, small[i].serial, 0) == Status::Ok);
            small.erase(small.begin() + static_cast<long>(i));
            punched++;
        } else {
            i++;
        }
    }
    CHECK_EQ(punched, 16);
    {
        const auto st = dev.pool.stats();
        CHECK_EQ(st.liveCount, 16u + 112u);
        CHECK_EQ(st.usedBytes, kPilot - 4 * kMiB);
        CHECK_EQ(dev.pool.freeBytes(), 4 * kMiB);
        phx::uma::HighUmaAllocator::Allocation aligned{};
        CHECK(dev.pool.alloc(1, 2 * kMiB, 2 * kMiB, &aligned) == Status::NoMemory);
        CHECK(dev.pool.alloc(1, 2 * kMiB, 4096, &aligned) == Status::NoMemory);
        phx::uma::HighUmaAllocator::Allocation refill{};
        CHECK(dev.pool.alloc(3, 256 * kKiB, 4096, &refill) == Status::Ok);
        CHECK_EQ(dev.pool.free(3, refill.slot, refill.serial, 0), Status::Ok);
    }
    // Coalescing: release everything and the full window must be allocatable as ONE contiguous 64 MiB block.
    for (const auto &a : small) CHECK(dev.pool.free(2, a.slot, a.serial, 0) == Status::Ok);
    for (int i = 0; i < 32; i += 2) CHECK(dev.pool.free(1, big[i].slot, big[i].serial, 0) == Status::Ok);
    {
        const auto st = dev.pool.stats();
        CHECK_EQ(st.liveCount, 0u);
        CHECK_EQ(st.usedBytes, 0ull);
        CHECK_EQ(dev.pool.freeBytes(), kPilot);
        phx::uma::HighUmaAllocator::Allocation whole{};
        CHECK(dev.pool.alloc(3, kPilot, 2 * kMiB, &whole) == Status::Ok);
        CHECK_EQ(whole.bytes, kPilot);
        CHECK_EQ(whole.vramOffset & ((2 * kMiB) - 1), 0ull);
        const uint8_t *g = gpuView(dev.os);
        const uint64_t idx = whole.vramOffset - SimDev::kPilotOff;
        CHECK_EQ(g[idx], 0u);
        CHECK_EQ(g[idx + kPilot / 2], 0u);
        CHECK_EQ(g[idx + kPilot - 1], 0u);
        CHECK(dev.pool.free(3, whole.slot, whole.serial, 0) == Status::Ok);
    }

    // Slot-table cap: kMaxAllocs live allocations (2048 x 4 KiB = 8 MiB), the next refused, free/reuse works.
    std::vector<phx::uma::HighUmaAllocator::Allocation> tiny;
    tiny.reserve(mm::kUmaMaxAllocs);
    for (uint32_t i = 0; i < mm::kUmaMaxAllocs; i++) {
        phx::uma::HighUmaAllocator::Allocation a{};
        CHECK(dev.pool.alloc(4, 4096, 4096, &a) == Status::Ok);
        tiny.push_back(a);
    }
    CHECK_EQ(dev.pool.stats().liveCount, mm::kUmaMaxAllocs);
    {
        phx::uma::HighUmaAllocator::Allocation extra{};
        CHECK(dev.pool.alloc(4, 4096, 4096, &extra) == Status::NoMemory);
    }
    // Free every second slot and refill it; the allocator must reuse the freed records without growing.
    for (size_t i = 0; i < tiny.size(); i += 2) {
        CHECK(dev.pool.free(4, tiny[i].slot, tiny[i].serial, 0) == Status::Ok);
        tiny[i].serial = 0;
    }
    for (size_t i = 0; i < tiny.size(); i += 2) {
        phx::uma::HighUmaAllocator::Allocation a{};
        CHECK(dev.pool.alloc(4, 4096, 4096, &a) == Status::Ok);
        tiny[i] = a;
    }
    for (const auto &a : tiny) CHECK(dev.pool.free(4, a.slot, a.serial, 0) == Status::Ok);
    CHECK_EQ(dev.pool.stats().liveCount, 0u);
    CHECK_EQ(dev.pool.stats().usedBytes, 0ull);
    CHECK_EQ(dev.pool.freeBytes(), kPilot);
    CHECK_EQ(phx_os_sim_wc_closed_dirty_lines(dev.os), 0u);

    // BoTable high-UMA path: alignment is honoured (2 MiB), invalid alignments are refused before allocation, and
    // two large BOs are disjoint and return to the pool cleanly.
    mm::BoTable *t = dev.newTable();
    mm::BoHandle h1{}, h2{};
    uint64_t sz = 0;
    uint32_t dom = 0, bits = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{4 * kMiB, 2 * kMiB, mm::kDomainVram, mm::kCreateNoCpuAccess}, &h1, &sz, &dom, &bits),
             Status::Ok);
    CHECK_EQ(sz, 4 * kMiB);
    CHECK_EQ(bits & mm::kPlacedHiPool, mm::kPlacedHiPool);
    t->lock();
    const mm::Bo *b1 = t->lookup(h1);
    CHECK(b1 != nullptr);
    const uint64_t off1 = b1 ? b1->uma.offset : 0;
    t->unlock();
    CHECK_EQ(off1 & ((2 * kMiB) - 1), 0ull);

    CHECK_EQ(t->create(mm::BoCreateIn{2 * kMiB, 2 * kMiB, mm::kDomainVram, mm::kCreateNoCpuAccess}, &h2, &sz, &dom, &bits),
             Status::Ok);
    CHECK_EQ(sz, 2 * kMiB);
    CHECK_EQ(bits & mm::kPlacedHiPool, mm::kPlacedHiPool);
    t->lock();
    const mm::Bo *b2 = t->lookup(h2);
    CHECK(b2 != nullptr);
    const uint64_t off2 = b2 ? b2->uma.offset : 0;
    t->unlock();
    CHECK_EQ(off2 & ((2 * kMiB) - 1), 0ull);
    CHECK(!overlaps(off1, 4 * kMiB, off2, 2 * kMiB));

    mm::BoHandle bad{};
    CHECK_EQ(t->create(mm::BoCreateIn{kMiB, 3 * kMiB, mm::kDomainVram, mm::kCreateNoCpuAccess}, &bad, &sz, &dom, &bits),
             Status::BadArgument);
    CHECK_EQ(t->create(mm::BoCreateIn{kMiB, 4 * kMiB, mm::kDomainVram, mm::kCreateNoCpuAccess}, &bad, &sz, &dom, &bits),
             Status::BadArgument);
    CHECK_EQ(t->free(mm::toUserspace(h1), 0), Status::Ok);
    CHECK_EQ(t->free(mm::toUserspace(h2), 0), Status::Ok);
    const auto st = t->stats();
    CHECK_EQ(st.liveBos, 0u);
    CHECK_EQ(st.umaUsed, 0ull);
    CHECK_EQ(st.freeSlots, mm::kMaxBos - 1);
    CHECK_EQ(dev.pool.stats().liveCount, 0u);
    dev.deleteTable(t);
    dev.pool.setMode(0);
    checkNoLeaks(dev.os);
    printf("  uma fragmentation/alignment/cap: OK\n");
}

// ---- 2. deterministic re-entrant release regression -------------------------------------------------------------
// The old releaseCommon() looked up Bo* b, then called reapLocked(false), which drops lock_ while releasing a
// zombie. A callback from that release could free the target BO and reuse its slot; releaseCommon then used the
// stale b and double-released / underflowed the counters. With reap-before-lookup the outer call loses the race
// cleanly (NotFound) and the table stays exact.
struct ReentrantObserver final : public mm::MemoryObserver {
    mm::BoTable *table = nullptr;
    uint32_t target = 0;
    int negativeCalls = 0;
    int fired = 0;
    Status inner = Status::NotReady;
    void onMemory(int64_t, int64_t gttDelta, int64_t) override {
        if (gttDelta < 0) negativeCalls++;
        if (!fired && gttDelta < 0) {
            fired = 1;
            inner = table->free(target, 0);   // runs with no table lock held (releaseBacking is outside lock_)
        }
    }
};

void testReentrantReleaseRegression() {
    SimDev dev;
    mm::BoTable *t = dev.newTable();
    ReentrantObserver obs;
    obs.table = t;
    t->setMemoryObserver(&obs);

    mm::BoHandle target{}, zombie{};
    uint64_t sz = 0;
    uint32_t dom = 0, bits = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{4096, 0, mm::kDomainGtt, 0}, &target, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(t->create(mm::BoCreateIn{4096, 0, mm::kDomainGtt, 0}, &zombie, &sz, &dom, &bits), Status::Ok);
    obs.target = mm::toUserspace(target);

    dev.gpu.retired = 0;
    CHECK_EQ(t->free(mm::toUserspace(zombie), 5), Status::Ok);   // becomes a zombie: seq 5 > retired 0
    CHECK_EQ(t->zombieCount(), 1u);
    dev.gpu.retired = 5;                                        // the zombie is now reapable

    const Status outer = t->free(mm::toUserspace(target), 0);
    CHECK_EQ(obs.fired, 1);
    CHECK_EQ(obs.inner, Status::Ok);                            // inner freed the target while lock_ was dropped
    CHECK_EQ(outer, Status::NotFound);                          // outer re-looks-up after reaping: no stale Bo*
    CHECK_EQ(obs.negativeCalls, 2);                             // exactly one release delta for each BO
    const auto st = t->stats();
    CHECK_EQ(st.liveBos, 0u);
    CHECK_EQ(st.zombies, 0u);
    CHECK_EQ(st.liveMaps, 0u);
    CHECK_EQ(st.gttUsed, 0ull);
    CHECK_EQ(st.freeSlots, mm::kMaxBos - 1);
    CHECK_EQ(dev.budget.bytes(), 0);
    t->closeAll();   // idempotent; no counter may underflow
    CHECK_EQ(t->stats().liveBos, 0u);
    CHECK_EQ(dev.budget.bytes(), 0);
    t->setMemoryObserver(nullptr);
    dev.deleteTable(t);
    checkNoLeaks(dev.os);
    printf("  reentrant release regression: OK\n");
}

// ---- 3. per-client quotas and all-client global cap / OOM unwind -------------------------------------------------
void testQuotasAndGlobalCap() {
    SimDev dev;   // pool mode 0: high-UMA requests fall back to the wired high pool quota
    mm::Budgets small{};
    small.visTotal = 64 * kKiB;
    small.hiTotal = 32 * kKiB;
    small.gttCap = 128 * kKiB;
    small.umaFullGttCap = 128 * kKiB;
    small.gttMaxBo = 64 * kKiB;
    small.hostCap = 64 * kKiB;
    small.hostMaxBo = 32 * kKiB;
    mm::BoTable *a = new mm::BoTable();
    mm::BoTable *b = new mm::BoTable();
    CHECK(a->init(dev.os, 1, &dev.budget, &dev.pool, &dev.gpu, 1, small) == Status::Ok);
    CHECK(b->init(dev.os, 2, &dev.budget, &dev.pool, &dev.gpu, 2, small) == Status::Ok);
    auto mk = [](mm::BoTable *t, uint64_t bytes, uint64_t dom, uint64_t flags, Status expect) {
        mm::BoHandle h{}; uint64_t sz = 0; uint32_t d = 0, bt = 0;
        CHECK(t->create(mm::BoCreateIn{bytes, 0, dom, flags}, &h, &sz, &d, &bt) == expect);
        return h;
    };

    // Visible pool: per client, independent.
    (void)mk(a, 64 * kKiB, mm::kDomainVram, 0, Status::Ok);
    mk(a, 4096, mm::kDomainVram, 0, Status::NoMemory);            // a's visible full
    (void)mk(b, 64 * kKiB, mm::kDomainVram, 0, Status::Ok);   // b unaffected
    CHECK_EQ(a->stats().visUsed, 64 * kKiB);
    CHECK_EQ(b->stats().visUsed, 64 * kKiB);

    // Wired high pool (high-UMA request, pool off): vis full -> hi quota, then refused.
    const uint32_t hiRefBefore = dev.budget.refusals(mm::Refusal::Hi);
    (void)mk(a, 32 * kKiB, mm::kDomainVram, mm::kCreateNoCpuAccess, Status::Ok);
    mk(a, 4096, mm::kDomainVram, mm::kCreateNoCpuAccess, Status::NoMemory);
    CHECK(dev.budget.refusals(mm::Refusal::Hi) > static_cast<int32_t>(hiRefBefore));
    CHECK_EQ(a->stats().hiUsed, 32 * kKiB);

    // GTT per-BO and per-client cap.
    (void)mk(a, 32 * kKiB, mm::kDomainGtt, 0, Status::Ok);
    (void)mk(a, 64 * kKiB, mm::kDomainGtt, 0, Status::Ok);
    mk(a, 64 * kKiB, mm::kDomainGtt, 0, Status::NoMemory);                       // 96 + 64 > 128
    const uint32_t gttRefBefore = dev.budget.refusals(mm::Refusal::Gtt);
    mk(a, 128 * kKiB, mm::kDomainGtt, 0, Status::NoMemory);                      // > gttMaxBo
    CHECK(dev.budget.refusals(mm::Refusal::Gtt) > static_cast<int32_t>(gttRefBefore));
    CHECK_EQ(a->stats().gttUsed, 96 * kKiB);
    (void)mk(b, 32 * kKiB, mm::kDomainGtt, 0, Status::Ok);    // independent client budget
    CHECK_EQ(b->stats().gttUsed, 32 * kKiB);

    // Host imports: per-client hostCap and hostMaxBo.
    mm::BoHandle ah1{}, ah2{};
    CHECK_EQ(a->importHost(0x100000ull, 32 * kKiB, reinterpret_cast<void *>(0x10), &ah1), Status::Ok);
    CHECK_EQ(a->importHost(0x100000ull, 32 * kKiB, reinterpret_cast<void *>(0x10), &ah2), Status::Ok);
    mm::BoHandle ahx{};
    CHECK_EQ(a->importHost(0x100000ull, 4096, reinterpret_cast<void *>(0x10), &ahx), Status::NoMemory);
    CHECK_EQ(a->importHost(0x100000ull, 64 * kKiB, reinterpret_cast<void *>(0x10), &ahx), Status::NoMemory);
    CHECK_EQ(a->stats().hostUsed, 64 * kKiB);
    CHECK_EQ(dev.budget.bytes(), static_cast<int64_t>(64 * kKiB + 64 * kKiB + 32 * kKiB + 96 * kKiB + 64 * kKiB + 32 * kKiB));
    CHECK_EQ(a->stats().freeSlots, mm::kMaxBos - 1 - 6);   // vis, hi, 2 gtt, 2 host
    CHECK_EQ(b->stats().freeSlots, mm::kMaxBos - 1 - 2);   // vis, gtt

    // All refusals unwound slots/charges: closeAll brings every pool and the wired budget to exact zero.
    a->closeAll();
    b->closeAll();
    {
        const auto sa = a->stats(), sb = b->stats();
        CHECK_EQ(sa.liveBos, 0u); CHECK_EQ(sb.liveBos, 0u);
        CHECK_EQ(sa.visUsed + sa.hiUsed + sa.gttUsed + sa.hostUsed + sa.umaUsed + sa.sharedUsed, 0ull);
        CHECK_EQ(sb.visUsed + sb.hiUsed + sb.gttUsed + sb.hostUsed + sb.umaUsed + sb.sharedUsed, 0ull);
        CHECK_EQ(sa.freeSlots, mm::kMaxBos - 1);
        CHECK_EQ(sb.freeSlots, mm::kMaxBos - 1);
        CHECK_EQ(dev.budget.bytes(), 0);
    }
    dev.deleteTable(a);
    dev.deleteTable(b);

    // All-client global cap exhaustion: alternate two clients with 128 KiB GTT BOs against a 1 MiB WiredBudget.
    mm::Budgets large{};
    large.visTotal = 4 * kMiB; large.hiTotal = 4 * kMiB;
    large.gttCap = 4 * kMiB; large.umaFullGttCap = 4 * kMiB; large.gttMaxBo = 512 * kKiB;
    large.hostCap = 4 * kMiB; large.hostMaxBo = 512 * kKiB;
    dev.budget.setCapMb(1);
    mm::BoTable *c = new mm::BoTable();
    mm::BoTable *d = new mm::BoTable();
    CHECK(c->init(dev.os, 3, &dev.budget, &dev.pool, &dev.gpu, 3, large) == Status::Ok);
    CHECK(d->init(dev.os, 4, &dev.budget, &dev.pool, &dev.gpu, 4, large) == Status::Ok);
    std::vector<mm::BoHandle> ch, dh;
    for (int i = 0; i < 20; i++) {
        for (int w = 0; w < 2; w++) {
            mm::BoTable *t = w ? d : c;
            mm::BoHandle h{}; uint64_t sz = 0; uint32_t dom = 0, bt = 0;
            const Status st = t->create(mm::BoCreateIn{128 * kKiB, 0, mm::kDomainGtt, 0}, &h, &sz, &dom, &bt);
            CHECK(st == Status::Ok || st == Status::NoMemory);
            if (st == Status::Ok) (w ? dh : ch).push_back(h);
        }
    }
    CHECK_EQ(ch.size() + dh.size(), 8u);                       // exactly 1 MiB / 128 KiB
    CHECK_EQ(dev.budget.bytes(), 1ll << 20);
    CHECK_EQ(c->stats().gttUsed + d->stats().gttUsed, 1 * kMiB);
    {
        mm::BoHandle h{}; uint64_t sz = 0; uint32_t dom = 0, bt = 0;
        CHECK(c->create(mm::BoCreateIn{128 * kKiB, 0, mm::kDomainGtt, 0}, &h, &sz, &dom, &bt) == Status::NoMemory);
        CHECK(c->create(mm::BoCreateIn{128 * kKiB, 0, mm::kDomainGtt, 0}, &h, &sz, &dom, &bt) == Status::NoMemory);
        CHECK_EQ(dev.budget.bytes(), 1ll << 20);
    }
    // Free two of c's BOs, then two new ones from d must fit the freed cap; the next is refused.
    for (int i = 0; i < 2 && !ch.empty(); i++) {
        CHECK_EQ(c->free(mm::toUserspace(ch.back()), 0), Status::Ok);
        ch.pop_back();
    }
    for (int i = 0; i < 2; i++) mk(d, 128 * kKiB, mm::kDomainGtt, 0, Status::Ok);
    CHECK_EQ(dev.budget.bytes(), 1ll << 20);
    mk(d, 128 * kKiB, mm::kDomainGtt, 0, Status::NoMemory);
    c->closeAll();
    d->closeAll();
    CHECK_EQ(dev.budget.bytes(), 0);
    CHECK_EQ(c->stats().freeSlots, mm::kMaxBos - 1);
    CHECK_EQ(d->stats().freeSlots, mm::kMaxBos - 1);
    dev.deleteTable(c);
    dev.deleteTable(d);
    checkNoLeaks(dev.os);
    printf("  per-client quotas / global cap / OOM unwind: OK\n");
}

// ---- 4. telemetry exactness across alloc/free/deferred reap/closeAll and no underflow ----------------------------
void testTelemetryAndResetTeardown() {
    SimDev dev(true);
    dev.pool.setMode(1);
    telemetry::PhxTelemetryTracker tracker;
    TrackerObserver obsA{&tracker, kPidA};
    TrackerObserver obsB{&tracker, kPidB};
    mm::BoTable *a = new mm::BoTable();
    mm::BoTable *b = new mm::BoTable();
    CHECK(a->init(dev.os, 11, &dev.budget, &dev.pool, &dev.gpu, 1, mm::Budgets{}) == Status::Ok);
    CHECK(b->init(dev.os, 12, &dev.budget, &dev.pool, &dev.gpu, 2, mm::Budgets{}) == Status::Ok);
    a->setMemoryObserver(&obsA);
    b->setMemoryObserver(&obsB);

    const uint64_t kVis = 64 * kKiB, kHi = 128 * kKiB, kGtt = 32 * kKiB, kHost = 16 * kKiB, kVisB = 8 * kKiB;
    mm::BoHandle vis{}, hi{}, gtt{}, host{}, visB{}, defer{};
    uint64_t sz = 0;
    uint32_t dom = 0, bits = 0;
    CHECK_EQ(a->create(mm::BoCreateIn{kVis, 0, mm::kDomainVram, 0}, &vis, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(a->create(mm::BoCreateIn{kHi, 0, mm::kDomainVram, mm::kCreateNoCpuAccess}, &hi, &sz, &dom, &bits),
             Status::Ok);
    CHECK_EQ(bits & mm::kPlacedHiPool, mm::kPlacedHiPool);
    CHECK_EQ(a->create(mm::BoCreateIn{kGtt, 0, mm::kDomainGtt, 0}, &gtt, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(a->importHost(0x100000ull, kHost, reinterpret_cast<void *>(0x20), &host), Status::Ok);
    CHECK_EQ(b->create(mm::BoCreateIn{kVisB, 0, mm::kDomainVram, 0}, &visB, &sz, &dom, &bits), Status::Ok);

    CHECK_EQ(tracker.vramUsedBytes(), kVis + kHi + kVisB);
    CHECK_EQ(tracker.gttUsedBytes(), kGtt);
    CHECK_EQ(tracker.hostUsedBytes(), kHost);
    CHECK_EQ(obsA.vram, static_cast<int64_t>(kVis + kHi));
    CHECK_EQ(obsB.vram, static_cast<int64_t>(kVisB));
    {
        const PhxGpuTelemetrySnapshot s = snap(tracker);
        CHECK_EQ(s.pidCount, 2u);
        const PhxPidTelemetry *pa = pidEntry(s, kPidA);
        const PhxPidTelemetry *pb = pidEntry(s, kPidB);
        CHECK(pa && pb);
        CHECK_EQ(pa->vramBytes, kVis + kHi);
        CHECK_EQ(pa->gttBytes, kGtt);
        CHECK_EQ(pa->hostBytes, kHost);
        CHECK_EQ(pb->vramBytes, kVisB);
        CHECK_EQ(pb->vramBytes + pa->vramBytes, s.vramUsedBytes);
    }

    // Map a few BOs; freeing while the GPU is behind must hold the backing as a zombie (telemetry unchanged).
    CHECK_EQ(a->map(mm::toUserspace(vis), 0x10000000ull, 0, kVis, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(a->map(mm::toUserspace(gtt), 0x20000000ull, 0, kGtt, 0, mm::kVaOpUnmap), Status::BadArgument);
    CHECK_EQ(a->map(mm::toUserspace(gtt), 0x20000000ull, 0, kGtt, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(a->map(mm::toUserspace(hi), 0x30000000ull, 0, kHi, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(a->create(mm::BoCreateIn{kGtt, 0, mm::kDomainGtt, 0}, &defer, &sz, &dom, &bits), Status::Ok);
    dev.gpu.retired = 5;
    a->setLastSeq(10);
    CHECK_EQ(a->free(mm::toUserspace(defer), 10), Status::Ok);
    CHECK_EQ(a->zombieCount(), 1u);
    CHECK_EQ(tracker.gttUsedBytes(), 2 * kGtt);               // still held
    CHECK_EQ(a->reapRetired(9), 1u);                           // not yet retired
    CHECK_EQ(tracker.gttUsedBytes(), 2 * kGtt);
    dev.gpu.retired = 10;
    CHECK_EQ(a->reapRetired(10), 0u);
    CHECK_EQ(tracker.gttUsedBytes(), kGtt);
    CHECK_EQ(a->map(mm::toUserspace(gtt), 0x20000000ull, 0, kGtt, 0, mm::kVaOpUnmap), Status::Ok);

    // Abrupt GPU reset/client teardown with active BOs, maps and zombies: closeAll drains everything, telemetry
    // reaches exact 0 and the PID records are reclaimed. A second closeAll / free of a dead handle must not wrap.
    dev.gpu.retired = 0;
    a->setLastSeq(99);
    mm::BoHandle z2{};
    CHECK_EQ(a->create(mm::BoCreateIn{kGtt, 0, mm::kDomainGtt, 0}, &z2, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(a->free(mm::toUserspace(z2), 50), Status::Ok);

    a->closeAll();
    CHECK_EQ(tracker.vramUsedBytes(), kVisB);
    CHECK_EQ(tracker.gttUsedBytes(), 0ull);
    CHECK_EQ(tracker.hostUsedBytes(), 0ull);
    {
        const auto sa = a->stats();
        CHECK_EQ(sa.liveBos, 0u); CHECK_EQ(sa.zombies, 0u); CHECK_EQ(sa.liveMaps, 0u);
        CHECK_EQ(sa.visUsed + sa.hiUsed + sa.gttUsed + sa.hostUsed + sa.umaUsed, 0ull);
        CHECK_EQ(sa.freeSlots, mm::kMaxBos - 1);
        const PhxGpuTelemetrySnapshot s = snap(tracker);
        CHECK(!pidEntry(s, kPidA));                            // empty pid reclaimed
        const PhxPidTelemetry *pb = pidEntry(s, kPidB);
        CHECK(pb && pb->vramBytes == kVisB);
    }
    b->closeAll();
    CHECK_EQ(tracker.vramUsedBytes(), 0ull);
    CHECK_EQ(tracker.gttUsedBytes(), 0ull);
    CHECK_EQ(tracker.hostUsedBytes(), 0ull);
    {
        const PhxGpuTelemetrySnapshot s = snap(tracker);
        CHECK_EQ(s.pidCount, 0u);
    }
    CHECK_EQ(obsA.vram, 0); CHECK_EQ(obsA.gtt, 0); CHECK_EQ(obsA.host, 0);
    CHECK_EQ(obsB.vram, 0);
    // idempotent teardown / stale-handle ops: no negative counters, no budget leak
    a->closeAll();
    b->closeAll();
    CHECK_EQ(a->free(mm::toUserspace(vis), 0), Status::NotFound);
    CHECK_EQ(b->free(mm::toUserspace(visB), 0), Status::NotFound);
    CHECK_EQ(tracker.vramUsedBytes(), 0ull);
    CHECK_EQ(tracker.gttUsedBytes(), 0ull);
    CHECK_EQ(tracker.hostUsedBytes(), 0ull);
    CHECK_EQ(dev.budget.bytes(), 0);
    CHECK_EQ(dev.pool.stats().liveCount, 0u);
    dev.deleteTable(a);
    dev.deleteTable(b);
    checkNoLeaks(dev.os);
    printf("  telemetry / deferred reap / reset teardown: OK\n");
}

// ---- 5. concurrent BoTable churn across clients/threads over one pool + budget ----------------------------------
struct StressGpu final : public mm::GpuMapper, public mm::RetireSource {
    std::atomic<uint64_t> retired{0};
    std::atomic<bool> ready{true};
    std::atomic<uint64_t> mapCalls{0}, unmapCalls{0}, ptes{0};
    bool gpuReady() const override { return ready.load(std::memory_order_acquire); }
    uint64_t gpuRetired() const override { return retired.load(std::memory_order_acquire); }
    bool gpuBusy(uint64_t seq) const override {
        return ready.load(std::memory_order_acquire) && seq != 0 &&
               retired.load(std::memory_order_acquire) < seq;
    }
    bool mapSys(uint32_t, uint64_t, phx_os_mem *, uint64_t, uint64_t) override {
        if (!ready.load(std::memory_order_acquire)) return false;
        mapCalls.fetch_add(1, std::memory_order_relaxed);
        ptes.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override {
        if (!ready.load(std::memory_order_acquire)) return false;
        mapCalls.fetch_add(1, std::memory_order_relaxed);
        ptes.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool unmap(uint32_t, uint64_t, uint64_t) override {
        unmapCalls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
};

void testConcurrentBoChurn() {
    SimDev dev;
    dev.pool.setMode(1);
    StressGpu gpu;
    dev.pool.setRetireSource(&gpu);   // the pool waits on the same fake GPU retire source

    mm::Budgets b{};
    b.visTotal = 1 * kMiB; b.hiTotal = 1 * kMiB;
    b.gttCap = 2 * kMiB; b.umaFullGttCap = 2 * kMiB; b.gttMaxBo = 512 * kKiB;
    b.hostCap = 512 * kKiB; b.hostMaxBo = 256 * kKiB;
    dev.budget.setCapMb(2);   // all-client wired cap: forces frequent OOM unwind across clients

    constexpr int kClients = 2, kThreads = 3, kOps = 900;
    mm::BoTable *tables[kClients];
    for (int c = 0; c < kClients; c++) {
        tables[c] = new mm::BoTable();
        CHECK(tables[c]->init(dev.os, static_cast<uint64_t>(c + 1), &dev.budget, &dev.pool, &gpu,
                              static_cast<uint32_t>(c + 1), b) == Status::Ok);
    }
    std::atomic<bool> stop{false};
    std::thread gpuThread([&] {
        uint64_t seq = 0;
        while (!stop.load(std::memory_order_acquire)) {
            seq += 1 + (seq & 3);
            gpu.retired.store(seq, std::memory_order_release);
            for (int c = 0; c < kClients; c++) tables[c]->reapRetired(seq);
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> th;
    for (int c = 0; c < kClients; c++) {
        for (int k = 0; k < kThreads; k++) {
            th.emplace_back([&, c, k] {
                mm::BoTable *t = tables[c];
                uint64_t rng = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(c + 1) * 0x1000003ull) ^ (k + 1);
                auto next = [&] { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
                const uint64_t kVaBase = 0x1000000000ull + static_cast<uint64_t>(c * kThreads + k) * 0x1000000ull;
                std::vector<mm::BoHandle> ring;
                ring.reserve(8);
                for (int i = 0; i < kOps; i++) {
                    const uint64_t roll = next() % 100;
                    if (ring.size() < 3 || roll < 42) {
                        static const uint64_t sizes[] = {4096, 8192, 65536, 131072, 4096, 0, 4097};
                        static const uint64_t doms[] = {mm::kDomainVram, mm::kDomainGtt};
                        const uint64_t size = sizes[next() % 7];
                        const uint64_t dom = doms[next() % 2];
                        uint64_t flags = 0;
                        if (dom == mm::kDomainVram && next() % 2 == 0) flags = mm::kCreateNoCpuAccess;
                        mm::BoHandle h{}; uint64_t sz = 0; uint32_t d = 0, bt = 0;
                        const Status st = t->create(mm::BoCreateIn{size, 0, dom, flags}, &h, &sz, &d, &bt);
                        if (st == Status::Ok) ring.push_back(h);
                        else CHECK(st == Status::BadArgument || st == Status::NoMemory || st == Status::NoResources);
                    } else if (roll < 62) {
                        mm::BoHandle h{}; mm::BoHandle out{};
                        const Status st = t->importHost(0x100000ull, 64 * kKiB,
                                                        reinterpret_cast<void *>(0x100 + k), &h);
                        if (st == Status::Ok) ring.push_back(h);
                        else CHECK(st == Status::NoMemory || st == Status::NoResources);
                        (void)out;
                    } else if (roll < 82) {
                        const size_t j = next() % ring.size();
                        const mm::BoHandle h = ring[j];
                        const uint64_t va = kVaBase + static_cast<uint64_t>(next() % 8) * 0x1000ull;
                        const Status st = t->map(mm::toUserspace(h), va, 0, 4096, 0, mm::kVaOpMap);
                        CHECK(st == Status::Ok || st == Status::BadArgument || st == Status::NoResources ||
                              st == Status::NotFound);
                        if (st == Status::Ok) {
                            const Status u = t->map(mm::toUserspace(h), va, 0, 4096, 0, mm::kVaOpUnmap);
                            CHECK_EQ(u, Status::Ok);
                        }
                    } else {
                        const size_t j = next() % ring.size();
                        const mm::BoHandle h = ring[j];
                        uint64_t seq = 0;
                        if (next() % 4 == 0)
                            seq = gpu.retired.load(std::memory_order_acquire) + 1 + (next() % 4);
                        CHECK_EQ(t->free(mm::toUserspace(h), seq), Status::Ok);
                        ring.erase(ring.begin() + static_cast<long>(j));
                    }
                }
                for (const mm::BoHandle h : ring) CHECK_EQ(t->free(mm::toUserspace(h), 0), Status::Ok);
            });
        }
    }
    for (auto &x : th) x.join();
    stop.store(true, std::memory_order_release);
    gpuThread.join();

    gpu.ready.store(true, std::memory_order_release);
    gpu.retired.store(~0ull, std::memory_order_release);
    for (int c = 0; c < kClients; c++) {
        tables[c]->reap(true);
        const auto st = tables[c]->stats();
        CHECK_EQ(st.liveBos, 0u);
        CHECK_EQ(st.zombies, 0u);
        CHECK_EQ(st.liveMaps, 0u);
        CHECK_EQ(st.freeSlots, mm::kMaxBos - 1);
        CHECK_EQ(st.visUsed + st.hiUsed + st.gttUsed + st.hostUsed + st.umaUsed, 0ull);
        tables[c]->closeAll();
        dev.deleteTable(tables[c]);
    }
    CHECK_EQ(dev.pool.stats().liveCount, 0u);
    CHECK(!dev.pool.stats().faulted);
    CHECK_EQ(dev.budget.bytes(), 0);
    CHECK(gpu.mapCalls.load() > 50u);
    checkNoLeaks(dev.os);
    printf("  concurrent churn: OK (%llu maps, %llu unmaps)\n",
           (unsigned long long)gpu.mapCalls.load(), (unsigned long long)gpu.unmapCalls.load());
}

// ---- 6. importHost() concurrent quota re-check regression ------------------------------------------------------
// Before the re-check under lock_, two threads could both pass the pre-import quota check, drop lock_ for
// budget->charge/phx_os_mem_import, and together exceed hostCap. All threads start together; exactly one must
// win a 64 KiB import against a 64 KiB cap, every round.
void testConcurrentHostQuota() {
    SimDev dev;
    mm::Budgets b{};
    b.hostCap = 64 * kKiB;
    b.hostMaxBo = 64 * kKiB;
    mm::BoTable *t = new mm::BoTable();
    CHECK(t->init(dev.os, 9, &dev.budget, &dev.pool, &dev.gpu, 1, b) == Status::Ok);
    constexpr int kN = 8, kRounds = 16;
    for (int r = 0; r < kRounds; r++) {
        std::atomic<int> ready{0}, go{0}, ok{0};
        std::atomic<int> res[kN];
        for (int i = 0; i < kN; i++) res[i].store(static_cast<int>(Status::NotReady));
        std::vector<std::thread> th;
        for (int i = 0; i < kN; i++) {
            th.emplace_back([&, i] {
                ready.fetch_add(1, std::memory_order_release);
                while (go.load(std::memory_order_acquire) == 0) std::this_thread::yield();
                mm::BoHandle h{};
                const Status st = t->importHost(0x100000ull, 64 * kKiB,
                                                reinterpret_cast<void *>(0x200 + i), &h);
                res[i].store(static_cast<int>(st));
                if (st == Status::Ok) ok.fetch_add(1, std::memory_order_relaxed);
            });
        }
        while (ready.load(std::memory_order_acquire) < kN) std::this_thread::yield();
        go.store(1, std::memory_order_release);
        for (auto &x : th) x.join();
        CHECK_EQ(ok.load(), 1);
        for (int i = 0; i < kN; i++) {
            const Status st = static_cast<Status>(res[i].load());
            CHECK(st == Status::Ok || st == Status::NoMemory);
        }
        const auto st = t->stats();
        CHECK_EQ(st.hostUsed, 64 * kKiB);
        CHECK_EQ(st.liveBos, 1u);
        CHECK_EQ(dev.budget.bytes(), 64ll * 1024);
        t->closeAll();
        CHECK_EQ(t->stats().liveBos, 0u);
        CHECK_EQ(t->stats().hostUsed, 0ull);
        CHECK_EQ(dev.budget.bytes(), 0);
    }
    dev.deleteTable(t);
    checkNoLeaks(dev.os);
    printf("  concurrent host quota: OK (%d rounds x %d threads, one winner each)\n", kRounds, kN);
}

// ---- 7. BoTable map overlap/boundary rejection, failed-map rollback, map-slot exhaustion ----------------------
void testBoTableMapValidation() {
    SimDev dev;
    mm::BoTable *t = dev.newTable();
    mm::BoHandle bo{};
    uint64_t sz = 0; uint32_t dom = 0, bits = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{16 * kKiB, 0, mm::kDomainGtt, 0}, &bo, &sz, &dom, &bits), Status::Ok);
    const uint64_t h = mm::toUserspace(bo);
    const uint64_t va = 0x100000000ull;

    CHECK_EQ(t->map(h, va, 0, 8 * kKiB, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(t->map(h, va + 8 * kKiB, 8 * kKiB, 8 * kKiB, 0, mm::kVaOpMap), Status::Ok);     // adjacent OK
    CHECK_EQ(t->stats().liveMaps, 2u);
    CHECK_EQ(t->map(h, va, 0, 8 * kKiB, 0, mm::kVaOpMap), Status::BadArgument);               // exact overlap
    CHECK_EQ(t->map(h, va + 4 * kKiB, 4 * kKiB, 8 * kKiB, 0, mm::kVaOpMap), Status::BadArgument); // partial
    CHECK_EQ(t->map(h, va - 4 * kKiB, 0, 16 * kKiB, 0, mm::kVaOpMap), Status::BadArgument);   // enclosing
    CHECK_EQ(t->map(h, va + 8 * kKiB, 0, 8 * kKiB, mm::kVmPagePrt, mm::kVaOpMap), Status::Unsupported);
    CHECK_EQ(t->map(h, va + 8 * kKiB, 0, 8 * kKiB, 0, mm::kVaOpClear), Status::Unsupported);
    CHECK_EQ(t->stats().liveMaps, 2u);
    // Exact-range unmap only: a wrong size is refused and the boundary map remains intact.
    CHECK_EQ(t->map(h, va, 0, 4 * kKiB, 0, mm::kVaOpUnmap), Status::BadArgument);
    CHECK_EQ(t->stats().liveMaps, 2u);
    CHECK_EQ(t->map(h, va, 0, 8 * kKiB, 0, mm::kVaOpUnmap), Status::Ok);
    CHECK_EQ(t->stats().liveMaps, 1u);
    CHECK_EQ(t->map(h, va + 8 * kKiB, 0, 8 * kKiB, mm::kVmPagePrt, mm::kVaOpMap), Status::Unsupported);

    // Map failure from the GPU mapper rolls back the record (no leaked slot / liveMaps discontinuity).
    dev.gpu.failNextMap = true;
    CHECK_EQ(t->map(h, va, 0, 4 * kKiB, 0, mm::kVaOpMap), Status::NoResources);
    CHECK_EQ(t->stats().liveMaps, 1u);
    CHECK_EQ(t->map(h, va, 0, 4 * kKiB, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(t->stats().liveMaps, 2u);

    // Map-slot table exhaustion is bounded and unwindable: 4096 live maps, the 4097th is refused, closeAll clears.
    CHECK_EQ(t->map(h, va, 0, 4 * kKiB, 0, mm::kVaOpUnmap), Status::Ok);
    CHECK_EQ(t->map(h, va + 8 * kKiB, 0, 8 * kKiB, 0, mm::kVaOpUnmap), Status::Ok);
    CHECK_EQ(t->stats().liveMaps, 0u);
    const uint32_t refBefore = dev.budget.refusals(mm::Refusal::Maps);
    for (uint32_t i = 0; i < mm::kMaxMaps; i++) {
        const uint64_t mva = 0x200000000ull + static_cast<uint64_t>(i) * 4 * kKiB;
        CHECK_EQ(t->map(h, mva, 0, 4 * kKiB, 0, mm::kVaOpMap), Status::Ok);
    }
    CHECK_EQ(t->stats().liveMaps, mm::kMaxMaps);
    CHECK_EQ(t->map(h, 0x300000000ull, 0, 4 * kKiB, 0, mm::kVaOpMap), Status::NoMemory);
    CHECK(dev.budget.refusals(mm::Refusal::Maps) > static_cast<int32_t>(refBefore));
    CHECK_EQ(t->stats().liveMaps, mm::kMaxMaps);
    t->closeAll();
    const auto st = t->stats();
    CHECK_EQ(st.liveBos, 0u);
    CHECK_EQ(st.liveMaps, 0u);
    CHECK_EQ(st.freeSlots, mm::kMaxBos - 1);
    CHECK_EQ(dev.budget.bytes(), 0);
    dev.deleteTable(t);
    checkNoLeaks(dev.os);
    printf("  BoTable map overlap/failure/slot-cap validation: OK\n");
}

} // namespace

int main() {
    testUmaFragmentationCoalescingAlignment();
    testReentrantReleaseRegression();
    testQuotasAndGlobalCap();
    testTelemetryAndResetTeardown();
    testConcurrentBoChurn();
    testConcurrentHostQuota();
    testBoTableMapValidation();
    printf("test_item74_uma_bo_stress: OK\n");
    return 0;
}
