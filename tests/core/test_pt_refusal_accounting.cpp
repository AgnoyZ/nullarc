// SPDX-License-Identifier: MIT
// test_pt_refusal_accounting.cpp — Item 268 Part B: activate Refusal::Pt (debug.phx_mem_ref_pt), count the
// BoTable::create "kernel map" / "pool race" paths, and prove Space::prepareRange refuses cleanly at the table
// budget instead of silently clamping the reservation. Offline (sim backend, ASan/UBSan).
#include <atomic>
#include <thread>

#include "harness.h"
#include "phx_vm.h"
#include "mm/wired_budget.h"

using namespace phx;
using namespace phx::test;
using namespace phx::vm;

// ---- 1. Space::prepareRange refuses at the budget and counts Refusal::Pt (no silent clamp) -------------------------
static void testPrepareRangeRefusalCountsPt() {
    SimDev dev;
    {
        Space s;
        CHECK_EQ(s.init(dev.os), Status::Ok);
        s.budget = &dev.budget;
        CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 0);
        // A 4 KiB range needs root + L2 dir + L1 dir + leaf = 4 tables. usedNow = kMaxTables - 2 leaves room for 2.
        CHECK_EQ(s.prepareRange(0x1000, kPageBytes, kMaxTables - 2), Status::NoResources);
        CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 1);
        CHECK_EQ(s.reserved, 0u);
        CHECK_EQ(s.used, 0u);
        // A huge aligned range is refused promptly by the table budget and counted.
        CHECK_EQ(s.prepareRange(0x1000, 1ull << 47, 0), Status::NoResources);
        CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 2);
    }
    {
        // Exact boundary: usedNow + need == kMaxTables is accepted when already reserved; one table more is refused.
        Space s2;
        CHECK_EQ(s2.init(dev.os), Status::Ok);
        s2.budget = &dev.budget;
        s2.reserved = kMaxTables;
        CHECK_EQ(s2.prepareRange(0x1000, kPageBytes, kMaxTables - 4), Status::Ok);
        CHECK_EQ(s2.reserved, kMaxTables);
        CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 2);
        CHECK_EQ(s2.prepareRange(0x1000, kPageBytes, kMaxTables - 3), Status::NoResources);
        CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 3);
        CHECK_EQ(s2.reserved, kMaxTables);   // the refusal reserved nothing and did not clamp/grow the budget
    }
    {
        // prepare()'s worst-case budget refusal is counted in the same slot.
        Space s3;
        CHECK_EQ(s3.init(dev.os), Status::Ok);
        s3.budget = &dev.budget;
        CHECK_EQ(s3.prepare(1024), Status::NoResources);   // 1 + 4*1024 > kMaxTables
        CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 4);
    }
    dev.expectNoLeaks();
    printf("  prepareRange/prepare budget refusal -> Refusal::Pt: OK\n");
}

// ---- 2. Space::ensureTables chunk-allocation failures count Refusal::Alloc --------------------------------------
static void testEnsureTablesChunkAllocCountsAlloc() {
    SimDev dev;
    Space s;
    CHECK_EQ(s.init(dev.os), Status::Ok);
    s.budget = &dev.budget;
    phx_os_sim_fail_next_alloc(dev.os, 1);
    CHECK_EQ(s.acquire(dev.os, 0), Status::NoMemory);       // root chunk allocation fails
    CHECK(!s.busy);
    CHECK(s.chunk[0] == nullptr);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Alloc), 1);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 0);

    CHECK_EQ(s.acquire(dev.os, 0), Status::Ok);             // root chunk succeeds; reserved = 1
    CHECK_EQ(s.reserved, 1u);
    // prepare(64) wants 1 + 4*64 = 257 tables = 17 chunks; chunk 1's allocation fails.
    phx_os_sim_fail_next_alloc(dev.os, 1);
    CHECK_EQ(s.prepare(64), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Alloc), 2);
    CHECK_EQ(s.reserved, 1u);
    // prepareRange needing a second chunk (32 MiB -> 19 tables; usedNow 1 -> want 20 > 16): failure counts Alloc.
    phx_os_sim_fail_next_alloc(dev.os, 1);
    CHECK_EQ(s.prepareRange(0x400000000ull, 32ull << 20, s.used), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Alloc), 3);
    CHECK_EQ(s.reserved, 1u);
    s.releaseChunks();
    dev.expectNoLeaks();
    printf("  ensureTables chunk-alloc failure -> Refusal::Alloc: OK\n");
}

// ---- 3. Space::mapEncoded exhaustion counts Refusal::Pt -----------------------------------------------------------
static void testMapEncodedExhaustionCountsPt() {
    SimDev dev;
    Space s;
    CHECK_EQ(s.init(dev.os), Status::Ok);
    s.budget = &dev.budget;
    CHECK_EQ(s.acquire(dev.os, 1), Status::Ok);             // reserved = 1 + 4 = 5, used = 1
    CHECK_EQ(s.reserved, 5u);
    auto enc = [](void *, uint64_t off) -> uint64_t { return 0x1000ull + off; };
    phx_os_mutex *gpu = phx_os_mutex_alloc(dev.os, "gpu", PHX_OS_RANK_GPU);
    const uint64_t base = 0x5000000000ull;
    phx_os_mutex_lock(gpu);
    CHECK_EQ(s.mapEncoded(base, 0, kPageBytes, enc, nullptr), Status::Ok);                 // dirs + leaf: used 4
    CHECK_EQ(s.mapEncoded(base + (2ull << 20), 0, kPageBytes, enc, nullptr), Status::Ok);  // leaf: used 5
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 0);
    CHECK_EQ(s.mapEncoded(base + (4ull << 20), 0, kPageBytes, enc, nullptr), Status::NoResources);
    phx_os_mutex_unlock(gpu);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 1);
    CHECK_EQ(s.readPte(base + (4ull << 20)), 0ull);
    CHECK(s.readPte(base) != 0ull);
    s.releaseChunks();
    phx_os_mutex_free(gpu);
    dev.expectNoLeaks();
    printf("  mapEncoded walk exhaustion -> Refusal::Pt: OK\n");
}

// ---- 4. BoTable::create "kernel map" (phx_os_mem_info failure) counts Refusal::Alloc -----------------------------
static void testBoCreateKernelMapCountsAlloc() {
    SimDev dev;
    mm::BoTable *t = dev.newTable();
    mm::BoHandle h{}; uint64_t sz = 0; uint32_t dom = 0, bits = 0;
    phx_os_sim_fail_next_info(dev.os, 1);
    CHECK_EQ(t->create(mm::BoCreateIn{4096, 0, mm::kDomainGtt, 0}, &h, &sz, &dom, &bits), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Alloc), 1);
    CHECK_EQ(dev.budget.bytes(), 0);
    CHECK_EQ(t->stats().liveBos, 0u);
    CHECK_EQ(t->stats().freeSlots, mm::kMaxBos - 1);
    dev.deleteTable(t);
    dev.expectNoLeaks();
    printf("  BoTable::create kernel-map refusal -> Refusal::Alloc: OK\n");
}

// ---- 5. BoTable::create "pool race" (quota recheck after allocation) counts the pool's Refusal slot ---------------
static std::atomic<int> g_hookArrived{0};
static void barrierAllocHook(void *) {
    if (g_hookArrived.fetch_add(1) == 0)
        while (g_hookArrived.load() < 2) std::this_thread::yield();
}

static void testBoCreatePoolRaceCounts() {
    SimDev dev;
    mm::Budgets b{};
    b.visTotal = 4096; b.hiTotal = 4096; b.gttCap = 4096; b.gttMaxBo = 4096;
    b.hostCap = 4096; b.hostMaxBo = 4096;
    mm::BoTable *t = dev.newTable(b);
    g_hookArrived.store(0);
    phx_os_sim_mem_alloc_hook(dev.os, barrierAllocHook, nullptr);
    std::atomic<int> ok{0}, no{0};
    mm::BoHandle hs[2]{}; uint64_t szs[2]{}; uint32_t ds[2]{}, bs[2]{};
    std::thread a([&] {
        const Status st = t->create(mm::BoCreateIn{4096, 0, mm::kDomainVram, 0}, &hs[0], &szs[0], &ds[0], &bs[0]);
        if (st == Status::Ok) ok++; else no++;
    });
    std::thread c([&] {
        const Status st = t->create(mm::BoCreateIn{4096, 0, mm::kDomainVram, 0}, &hs[1], &szs[1], &ds[1], &bs[1]);
        if (st == Status::Ok) ok++; else no++;
    });
    a.join(); c.join();
    phx_os_sim_mem_alloc_hook(dev.os, nullptr, nullptr);
    CHECK_EQ(ok.load(), 1);
    CHECK_EQ(no.load(), 1);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Vis), 1);
    CHECK_EQ(dev.budget.bytes(), 4096ll);
    CHECK_EQ(t->stats().liveBos, 1u);
    CHECK_EQ(t->stats().visUsed, 4096ull);
    t->closeAll();
    CHECK_EQ(dev.budget.bytes(), 0ll);
    dev.deleteTable(t);
    dev.expectNoLeaks();
    printf("  BoTable::create pool-race refusal -> Refusal::Vis: OK\n");
}

// ---- 6. BoTable::map GPUVM mapper refusal counts Refusal::Pt ------------------------------------------------------
static void testBoMapRefusalCountsPt() {
    SimDev dev;
    mm::BoTable *t = dev.newTable();
    mm::BoHandle h{}; uint64_t sz = 0; uint32_t dom = 0, bits = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{16 * 1024, 0, mm::kDomainGtt, 0}, &h, &sz, &dom, &bits), Status::Ok);
    dev.gpu.failNextMap = true;
    CHECK_EQ(t->map(mm::toUserspace(h), 0x100000000ull, 0, 4096, 0, mm::kVaOpMap), Status::NoResources);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 1);
    CHECK_EQ(t->stats().liveMaps, 0u);
    CHECK_EQ(t->map(mm::toUserspace(h), 0x100000000ull, 0, 4096, 0, mm::kVaOpMap), Status::Ok);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Pt), 1);   // a successful map does not move the counter
    t->closeAll();
    dev.deleteTable(t);
    dev.expectNoLeaks();
    printf("  BoTable::map GPUVM refusal -> Refusal::Pt: OK\n");
}

int main() {
    testPrepareRangeRefusalCountsPt();
    testEnsureTablesChunkAllocCountsAlloc();
    testMapEncodedExhaustionCountsPt();
    testBoCreateKernelMapCountsAlloc();
    testBoCreatePoolRaceCounts();
    testBoMapRefusalCountsPt();
    printf("test_pt_refusal_accounting: OK\n");
    return 0;
}
