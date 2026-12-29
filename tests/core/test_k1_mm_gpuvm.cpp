#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdio.h>
#include <thread>
#include <vector>

#include "harness.h"
#include "phx_vm.h"

using namespace phx;
using namespace phx::test;
using namespace phx::mm;
using namespace phx::vm;

namespace {
constexpr uint64_t kPage = 4096;
constexpr uint64_t kMiB = 1ull << 20;

BoHandle createBo(BoTable *table, uint64_t bytes, uint64_t domain = kDomainGtt,
                  uint64_t flags = 0) {
    BoHandle handle{};
    uint64_t size = 0;
    uint32_t actualDomain = 0;
    uint32_t bits = 0;
    CHECK_EQ(table->create(BoCreateIn{bytes, kPage, domain, flags}, &handle, &size,
                           &actualDomain, &bits), Status::Ok);
    return handle;
}

void checkNoLeaks(SimDev &device) {
    uint32_t objects = 0;
    uint64_t bytes = 0;
    phx_os_sim_leaks(device.os, &objects, &bytes);
    CHECK_EQ(objects, 0u);
    CHECK_EQ(bytes, 0ull);
}

struct TlbDev {
    phx_os_ctx *os;
    bool ackAlways = true;
    uint32_t writes = 0;
    explicit TlbDev(phx_os_ctx *context) : os(context) {
        phx_os_sim_mmio_hook(os, kRegInvEng17Ack,
            [](void *user) -> uint32_t { return static_cast<TlbDev *>(user)->ackAlways ? 0xFFFFu : 0u; },
            nullptr, this);
        phx_os_sim_mmio_hook(os, kRegInvEng17Req, nullptr,
            [](void *user, uint32_t) { static_cast<TlbDev *>(user)->writes++; }, this);
    }
};

uint64_t encodePage(void *, uint64_t offset) { return 0x100077ull + offset; }
uint64_t encodeRefusingPage(void *, uint64_t offset) {
    return offset == 5 * kPage ? 0 : 0x200077ull + offset;
}

struct AtomicRetireGpu : GpuMapper {
    std::atomic<uint64_t> retired{0};
    bool gpuReady() const override { return true; }
    uint64_t gpuRetired() const override { return retired.load(); }
    bool gpuBusy(uint64_t seq) const override { return seq && retired.load() < seq; }
    bool mapSys(uint32_t, uint64_t, phx_os_mem *, uint64_t, uint64_t) override { return true; }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override { return true; }
    bool unmap(uint32_t, uint64_t, uint64_t) override { return true; }
};

struct PausingGpu : AtomicRetireGpu {
    std::mutex mutex;
    std::condition_variable changed;
    bool pauseMap = false, mapEntered = false, releaseMap = false;
    bool pauseUnmap = false, unmapEntered = false, releaseUnmap = false;
    bool mapSys(uint32_t, uint64_t, phx_os_mem *, uint64_t, uint64_t) override {
        std::unique_lock<std::mutex> lock(mutex);
        if (pauseMap) {
            mapEntered = true;
            changed.notify_all();
            changed.wait(lock, [&] { return releaseMap; });
        }
        return true;
    }
    bool unmap(uint32_t, uint64_t, uint64_t) override {
        std::unique_lock<std::mutex> lock(mutex);
        if (pauseUnmap) {
            unmapEntered = true;
            changed.notify_all();
            changed.wait(lock, [&] { return releaseUnmap; });
        }
        return true;
    }
};

bool testEntropy(void *, void *buffer, size_t bytes) {
    static uint8_t next = 1;
    auto *out = static_cast<uint8_t *>(buffer);
    for (size_t i = 0; i < bytes; i++) out[i] = next++;
    return true;
}
void releaseIdentity(void *, void *) {}

void testCompositorWiredReserve() {
    SimDev d;
    d.budget.setCapMb(8);
    d.budget.setCompositorReserveMb(3);
    BoTable *normal = d.newTable();
    BoTable *compositor = d.newTable();
    compositor->setCompositor(true);
    createBo(normal, 5 * kMiB);
    BoHandle refused{};
    uint64_t size = 0;
    uint32_t domain = 0, bits = 0;
    CHECK_EQ(normal->create(BoCreateIn{kMiB, kPage, kDomainGtt, 0}, &refused, &size, &domain, &bits),
             Status::NoMemory);
    CHECK_EQ(d.budget.refusals(Refusal::Cap), 1);
    CHECK_EQ(d.budget.bytes(), static_cast<int64_t>(5 * kMiB));
    createBo(compositor, 3 * kMiB);
    CHECK_EQ(d.budget.bytes(), static_cast<int64_t>(8 * kMiB));
    CHECK_EQ(compositor->create(BoCreateIn{kPage, kPage, kDomainGtt, 0}, &refused, &size, &domain, &bits),
             Status::NoMemory);
    normal->closeAll();
    compositor->closeAll();
    CHECK_EQ(d.budget.bytes(), 0ll);
    checkNoLeaks(d);
    SimDev::deleteTable(normal);
    SimDev::deleteTable(compositor);
}

void testIdleLruReclaimAndPressureRetry() {
    SimDev d;
    BoTable *t = d.newTable();
    BoHandle b1 = createBo(t, kMiB), b2 = createBo(t, kMiB);
    BoHandle b3 = createBo(t, kMiB), keep = createBo(t, kMiB);
    CHECK_EQ(t->setReclaimable(b2.slot(), true), Status::Ok);
    CHECK_EQ(t->setReclaimable(b3.slot(), true), Status::Ok);
    CHECK_EQ(t->setReclaimable(b1.slot(), true), Status::Ok);
    uint32_t count = 0;
    CHECK_EQ(t->reclaimIdle(kMiB, &count), kMiB);
    CHECK_EQ(count, 1u);
    CHECK(t->lookup(b2) == nullptr);
    CHECK_EQ(t->free(b2.slot(), 0), Status::NotFound);
    CHECK(t->lookup(b1) && t->lookup(b3) && t->lookup(keep));
    CHECK(t->reclaimedBytesCount >= kMiB);
    CHECK(t->reclaimedBosCount >= 1);
    t->closeAll();
    SimDev::deleteTable(t);
    checkNoLeaks(d);

    SimDev capDevice;
    capDevice.budget.setCapMb(4);
    BoTable *capTable = capDevice.newTable();
    for (int i = 0; i < 4; i++) {
        BoHandle h = createBo(capTable, kMiB);
        CHECK_EQ(capTable->setReclaimable(h.slot(), true), Status::Ok);
    }
    createBo(capTable, 2 * kMiB);
    CHECK_EQ(capDevice.budget.bytes(), static_cast<int64_t>(4 * kMiB));
    capTable->closeAll(); SimDev::deleteTable(capTable); checkNoLeaks(capDevice);

    SimDev visibleDevice;
    Budgets visibleBudgets{};
    visibleBudgets.visTotal = 2 * kMiB;
    BoTable *visible = visibleDevice.newTable(visibleBudgets);
    for (int i = 0; i < 2; i++) {
        BoHandle h = createBo(visible, kMiB, kDomainVram);
        CHECK_EQ(visible->setReclaimable(h.slot(), true), Status::Ok);
    }
    createBo(visible, kMiB, kDomainVram);
    CHECK_EQ(visible->stats().visUsed, 2 * kMiB);
    visible->closeAll(); SimDev::deleteTable(visible); checkNoLeaks(visibleDevice);

    SimDev oversizedDevice;
    Budgets oversizedBudgets{};
    oversizedBudgets.gttMaxBo = kMiB;
    BoTable *oversized = oversizedDevice.newTable(oversizedBudgets);
    BoHandle keep2 = createBo(oversized, kMiB);
    CHECK_EQ(oversized->setReclaimable(keep2.slot(), true), Status::Ok);
    BoHandle refused{}; uint64_t refusedSize = 0; uint32_t refusedDomain = 0, refusedBits = 0;
    CHECK_EQ(oversized->create(BoCreateIn{2 * kMiB, kPage, kDomainGtt, 0}, &refused,
                               &refusedSize, &refusedDomain, &refusedBits), Status::NoMemory);
    CHECK(oversized->lookup(keep2) != nullptr);
    oversized->closeAll(); SimDev::deleteTable(oversized); checkNoLeaks(oversizedDevice);
}

void testNonEvictionGuards() {
    SimDev d;
    BoTable *t = d.newTable();
    BoHandle h = createBo(t, kPage);
    d.gpu.retired = 5;
    CHECK_EQ(t->setReclaimable(h.slot(), true, 10), Status::Ok);
    CHECK_EQ(t->reclaimIdle(0), 0ull);
    d.gpu.retired = 10;
    CHECK(t->reclaimIdle(0) >= kPage);
    BoHandle hPin = createBo(t, kPage);
    BoHandle other = createBo(t, kPage);
    CHECK_EQ(t->setReclaimable(other.slot(), true), Status::Ok);
    CHECK_EQ(t->setReclaimable(hPin.slot(), true), Status::Ok);
    BoPin pin{};
    CHECK_EQ(t->pinSys(hPin.slot(), 0, kPage, &pin), Status::Ok);
    CHECK_EQ(t->setReclaimable(hPin.slot(), true), Status::Busy);
    CHECK(t->reclaimIdle(0) >= kPage);
    CHECK(t->lookup(hPin) != nullptr);
    t->unpin(pin);
    CHECK(t->reclaimIdle(0) >= kPage);

    BoHandle hExec = createBo(t, kPage);
    CHECK_EQ(t->map(hExec.slot(), 0x30000, 0, kPage, kVmPageExecutable, kVaOpMap), Status::Ok);
    CHECK_EQ(t->setReclaimable(hExec.slot(), true), Status::Ok);
    CHECK_EQ(t->reclaimIdle(0), 0ull);
    CHECK_EQ(t->map(hExec.slot(), 0x30000, 0, kPage, 0, kVaOpUnmap), Status::Ok);
    CHECK(t->reclaimIdle(0) >= kPage);

    SurfaceShare share;
    CHECK_EQ(share.init(d.os, nullptr, 0x19001002ull, releaseIdentity, nullptr, testEntropy, nullptr), Status::Ok);
    struct TestSurface { uint32_t id; } surface{0x4242};
    SurfaceLayout layout{};
    layout.format = static_cast<uint32_t>(PixelFormat::Bgra8);
    layout.width = 64; layout.height = 64; layout.pitch = 256; layout.length = 16384;
    phx_os_mem *mem = nullptr;
    CHECK_EQ(phx_os_mem_alloc(d.os, PHX_OS_MEM_SYS_PAGES, layout.length, kPage, &mem), 0);
    SharedRef ref{}; uint64_t cookie = 0; phx_os_mem *canonical = nullptr;
    CHECK_EQ(share.exportBacking(0x4242, layout, mem, ShareRead | ShareWrite, 1, &surface,
                                 &ref, &cookie, &canonical), Status::Ok);
    BoTable *sharedTable = new BoTable();
    CHECK_EQ(sharedTable->init(d.os, 8, &d.budget, &d.pool, &d.gpu, 2, Budgets{}, nullptr, &share), Status::Ok);
    BoHandle shared{};
    CHECK_EQ(sharedTable->createShared(ref, canonical, layout.length, ShareRead | ShareWrite,
                                       0x4242, 0, &shared), Status::Ok);
    CHECK_EQ(sharedTable->setReclaimable(shared.slot(), true), Status::Unsupported);
    CHECK_EQ(sharedTable->reclaimIdle(0), 0ull);
    sharedTable->closeAll();
    SimDev::deleteTable(sharedTable);
    t->closeAll();
    SimDev::deleteTable(t);
    share.destroy();
    checkNoLeaks(d);
}

void testZombieEarlyRetireAndBatchReap() {
    SimDev d;
    AtomicRetireGpu gpu;
    BoTable *t = new BoTable();
    CHECK_EQ(t->init(d.os, 7, &d.budget, &d.pool, &gpu, 1), Status::Ok);
    for (uint32_t i = 0; i < BoTable::kMaxZombies; i++) {
        BoHandle h = createBo(t, kPage);
        CHECK_EQ(t->free(h.slot(), i == 0 ? 1 : 100), Status::Ok);
    }
    BoHandle extra = createBo(t, kPage);
    std::thread retire([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        gpu.retired.store(1);
    });
    const auto start = std::chrono::steady_clock::now();
    CHECK_EQ(t->free(extra.slot(), 100), Status::Ok);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    retire.join();
    CHECK(elapsed < std::chrono::seconds(1));
    gpu.retired.store(100);
    t->reap(false);
    CHECK_EQ(t->stats().zombies, 0u);
    CHECK_EQ(t->stats().liveBos, 0u);
    t->closeAll();
    SimDev::deleteTable(t);
    checkNoLeaks(d);
}

void testLockSplitMapUnmapAndRc3() {
    SimDev d;
    PausingGpu gpu;
    BoTable *t = new BoTable();
    CHECK_EQ(t->init(d.os, 7, &d.budget, &d.pool, &gpu, 1), Status::Ok);
    BoHandle h1 = createBo(t, kPage), h2 = createBo(t, kPage);
    {
        std::lock_guard<std::mutex> lock(gpu.mutex);
        gpu.pauseMap = true;
    }
    Status mapStatus = Status::Faulted, freeStatus = Status::Faulted;
    std::thread mapper([&] { mapStatus = t->map(h1.slot(), 0x20000, 0, kPage,
                                                kVmPageExecutable, kVaOpMap); });
    {
        std::unique_lock<std::mutex> lock(gpu.mutex);
        gpu.changed.wait(lock, [&] { return gpu.mapEntered; });
    }
    (void)t->stats();
    t->lock();
    CHECK(!t->ibCovered(0x20000, kPage));
    t->unlock();
    CHECK_EQ(t->map(h2.slot(), 0x20000, 0, kPage, 0, kVaOpMap), Status::BadArgument);
    std::thread freer([&] { freeStatus = t->free(h1.slot(), 0); });
    {
        std::lock_guard<std::mutex> lock(gpu.mutex);
        gpu.releaseMap = true;
        gpu.changed.notify_all();
    }
    mapper.join();
    freer.join();
    CHECK_EQ(mapStatus, Status::Ok);
    CHECK_EQ(freeStatus, Status::Ok);

    BoPin pin{};
    CHECK_EQ(t->pinSys(h2.slot(), 0, kPage, &pin), Status::Ok);
    CHECK_EQ(t->free(h2.slot(), 0), Status::Busy);
    t->unpin(pin);
    CHECK_EQ(t->map(h2.slot(), 0x30000, 0, kPage, 0, kVaOpMap), Status::Ok);
    {
        std::lock_guard<std::mutex> lock(gpu.mutex);
        gpu.pauseUnmap = true;
    }
    std::thread unmapper([&] { CHECK_EQ(t->map(h2.slot(), 0x30000, 0, kPage, 0, kVaOpUnmap), Status::Ok); });
    {
        std::unique_lock<std::mutex> lock(gpu.mutex);
        gpu.changed.wait(lock, [&] { return gpu.unmapEntered; });
    }
    (void)t->stats();
    {
        std::lock_guard<std::mutex> lock(gpu.mutex);
        gpu.releaseUnmap = true;
        gpu.changed.notify_all();
    }
    unmapper.join();
    t->setVmid(0);
    CHECK_EQ(t->map(h2.slot(), 0x40000, 0, kPage, 0, kVaOpMap), Status::NoResources);
    CHECK_EQ(t->stats().liveMaps, 0u);
    t->closeAll();
    SimDev::deleteTable(t);
    checkNoLeaks(d);
}

void testBatchedPteFlushAndCoalescedTlb() {
    SimDev d(true);
    TlbDev tlb(d.os);
    Space ref, batch;
    CHECK_EQ(ref.init(d.os), Status::Ok);
    CHECK_EQ(batch.init(d.os), Status::Ok);
    CHECK_EQ(ref.acquire(d.os, 16), Status::Ok);
    CHECK_EQ(batch.acquire(d.os, 16), Status::Ok);
    phx_os_mem *mem = nullptr;
    constexpr uint64_t bytes = 8 * kMiB;
    CHECK_EQ(phx_os_mem_alloc(d.os, PHX_OS_MEM_SYS_PAGES, bytes, kPage, &mem), 0);
    constexpr uint64_t va = 0x40000000ull;
    CHECK_EQ(ref.mapPages(va, mem, 0, bytes, kSysPage), Status::Ok);
    phx_os_sim_cache_reset(d.os);
    CHECK_EQ(batch.mapPagesBatched(va, mem, 0, bytes, kSysPage), Status::Ok);
    for (uint64_t off = 0; off < bytes; off += kPage)
        CHECK_EQ(batch.readPte(va + off), ref.readPte(va + off));
    struct phx_os_sim_cache_counters stats{};
    phx_os_sim_cache_stats(d.os, &stats);
    CHECK_EQ(stats.flush_line_zero_refused, 0ull);
    CHECK(stats.flush_line_bytes >= (bytes / kPage) * sizeof(uint64_t));
    CHECK(stats.flush_line_calls < 64);
    phx_os_sim_cache_reset(d.os);
    CHECK_EQ(batch.unmapBatched(va, bytes), Status::Ok);
    phx_os_sim_cache_stats(d.os, &stats);
    CHECK_EQ(stats.flush_line_zero_refused, 0ull);
    CHECK(stats.flush_line_bytes >= (bytes / kPage) * sizeof(uint64_t));
    CHECK(stats.flush_line_calls < 64);
    for (uint64_t off = 0; off < bytes; off += kPage) CHECK_EQ(batch.readPte(va + off), 0ull);
    batch.hw = 8;
    Space::BatchOp ops[3]{};
    ops[0].kind = Space::BatchOp::Kind::MapSys; ops[0].va = va; ops[0].bytes = kPage; ops[0].mem = mem;
    ops[1].kind = Space::BatchOp::Kind::MapEncoded; ops[1].va = va + 2 * kPage;
    ops[1].bytes = kPage; ops[1].encodePage = encodePage;
    ops[2].kind = Space::BatchOp::Kind::Unmap; ops[2].va = va + 4 * kPage; ops[2].bytes = kPage;
    uint32_t applied = 0;
    CHECK_EQ(batch.applyBatchAndFlush(ops, 3, &applied), Status::Ok);
    CHECK_EQ(applied, 3u);
    CHECK_EQ(tlb.writes, 1u);
    uint32_t vmids[] = {8, 9, 8, 10, 9}, flushed = 0;
    tlb.writes = 0;
    CHECK_EQ(tlbFlushBatch(d.os, vmids, 5, &flushed), Status::Ok);
    CHECK_EQ(flushed, 3u);
    CHECK_EQ(tlb.writes, 3u);
    phx_os_mem_free(d.os, mem);
    ref.releaseChunks(); batch.releaseChunks();
    checkNoLeaks(d);
}

void testAllocAndUmaZeroFailure() {
    SimDev d;
    BoTable *t = d.newTable();
    uint32_t slots = t->stats().freeSlots;
    phx_os_sim_fail_next_alloc(d.os, 1);
    BoHandle h{}; uint64_t size = 0; uint32_t domain = 0, bits = 0;
    CHECK_EQ(t->create(BoCreateIn{kPage, kPage, kDomainGtt, 0}, &h, &size, &domain, &bits), Status::NoMemory);
    CHECK_EQ(d.budget.bytes(), 0ll);
    CHECK_EQ(d.budget.refusals(Refusal::Alloc), 1);
    CHECK_EQ(t->stats().freeSlots, slots);
    d.pool.setMode(1);
    uint64_t total = 0, free = 0;
    int mode = 0;
    CHECK(d.pool.queryHiPool(&total, &free, &mode));
    CHECK_EQ(mode, 1);
    phx_os_sim_fail_next_info(d.os, 1);
    uma::HighUmaAllocator::Allocation allocation{};
    CHECK_EQ(d.pool.alloc(7, kPage, kPage, &allocation), Status::Faulted);
    CHECK(d.pool.stats().quarantinedCount >= 1);
    t->closeAll(); SimDev::deleteTable(t);
    checkNoLeaks(d);
}

void testMidRangeRollbackAndStaleGen() {
    SimDev d;
    BoTable *t = d.newTable();
    BoHandle h = createBo(t, kPage);
    Space space;
    CHECK_EQ(space.init(d.os), Status::Ok);
    CHECK_EQ(space.acquire(d.os, 16), Status::Ok);
    phx_os_mem *mem = nullptr;
    CHECK_EQ(phx_os_mem_alloc(d.os, PHX_OS_MEM_SYS_PAGES, 8 * kPage, kPage, &mem), 0);
    CHECK_EQ(space.mapEncodedBatched(0x50000000, 0, 8 * kPage, encodeRefusingPage, nullptr), Status::Faulted);
    for (uint64_t offset = 0; offset < 8 * kPage; offset += kPage)
        CHECK_EQ(space.readPte(0x50000000 + offset), 0ull);
    space.hw = 8;
    Space::BatchOp ops[3]{};
    ops[0].kind = Space::BatchOp::Kind::MapSys;
    ops[0].va = 0x51000000; ops[0].bytes = kPage; ops[0].mem = mem;
    ops[1].kind = Space::BatchOp::Kind::MapSys;
    ops[1].va = 0x51002000; ops[1].bytes = kPage; ops[1].mem = mem;
    ops[2].kind = Space::BatchOp::Kind::MapEncoded;
    ops[2].va = 0x51004000; ops[2].bytes = 8 * kPage; ops[2].encodePage = encodeRefusingPage;
    TlbDev tlb(d.os);
    uint32_t applied = 0;
    CHECK_EQ(space.applyBatchAndFlush(ops, 3, &applied), Status::Faulted);
    CHECK_EQ(applied, 0u);
    CHECK_EQ(space.readPte(ops[0].va), 0ull);
    CHECK_EQ(space.readPte(ops[1].va), 0ull);
    CHECK_EQ(space.readPte(ops[2].va + 5 * kPage), 0ull);
    CHECK_EQ(tlb.writes, 1u);
    phx_os_mem_free(d.os, mem);
    space.releaseChunks();
    d.gpu.failNextMap = true;
    CHECK_EQ(t->map(h.slot(), 0x800000, 0, kPage, 0, kVaOpMap), Status::NoResources);
    CHECK_EQ(t->stats().liveMaps, 0u);
    CHECK_EQ(d.budget.refusals(Refusal::Pt), 1);
    CHECK_EQ(t->setReclaimable(h.slot(), true), Status::Ok);
    CHECK(t->reclaimIdle(0) >= kPage);
    CHECK(t->lookup(h) == nullptr);
    CHECK_EQ(t->free(h.slot(), 0), Status::NotFound);
    t->closeAll(); SimDev::deleteTable(t);
    checkNoLeaks(d);
}

void testTlbTimeoutAndPrevalidationRefusal() {
    SimDev d;
    TlbDev tlb(d.os);
    tlb.ackAlways = false;
    uint32_t ids[] = {8, 9}, flushed = 99;
    CHECK_EQ(tlbFlushBatch(d.os, ids, 2, &flushed), Status::Timeout);
    CHECK_EQ(flushed, 0u);
    uint32_t invalid[] = {8, 7};
    tlb.writes = 0;
    CHECK_EQ(tlbFlushBatch(d.os, invalid, 2, &flushed), Status::BadArgument);
    CHECK_EQ(flushed, 0u);
    CHECK_EQ(tlb.writes, 0u);
    Space space;
    CHECK_EQ(space.init(d.os), Status::Ok);
    CHECK_EQ(space.acquire(d.os, 16), Status::Ok);
    space.hw = 8;
    phx_os_mem *mem = nullptr;
    CHECK_EQ(phx_os_mem_alloc(d.os, PHX_OS_MEM_SYS_PAGES, kPage, kPage, &mem), 0);
    Space::BatchOp ops[2]{};
    ops[0].kind = Space::BatchOp::Kind::MapSys;
    ops[0].va = 0x60000000; ops[0].bytes = kPage; ops[0].mem = mem;
    ops[1] = ops[0];
    tlb.ackAlways = false;
    uint64_t start = phx_os_time_ns(d.os);
    CHECK_EQ(space.applyBatchAndFlush(ops, 1), Status::Timeout);
    uint64_t elapsed = phx_os_time_ns(d.os) - start;
    CHECK(elapsed <= static_cast<uint64_t>(kTlbPollUs) * 1000ull);
    CHECK(elapsed > 0);
    tlb.ackAlways = true;
    tlb.writes = 0;
    ops[0].va += 2 * kPage;
    ops[1] = ops[0];
    CHECK_EQ(space.applyBatchAndFlush(ops, 2), Status::BadArgument);
    CHECK_EQ(space.readPte(ops[0].va), 0ull);
    CHECK_EQ(tlb.writes, 0u);
    CHECK_EQ(space.unmapBatched(0x60000000, kPage), Status::Ok);
    phx_os_mem_free(d.os, mem);
    space.releaseChunks();
    checkNoLeaks(d);
}

void testCloseAllDuringRetire() {
    SimDev d;
    BoTable *t = d.newTable();
    t->setLastSeq(50);
    createBo(t, kPage);
    t->closeAll();
    CHECK_EQ(t->closeBusyCount, 1);
    CHECK_EQ(t->stats().liveBos, 0u);
    CHECK_EQ(t->stats().zombies, 0u);
    CHECK_EQ(t->stats().freeSlots, kMaxBos - 1);
    CHECK_EQ(d.budget.bytes(), 0ll);
    checkNoLeaks(d);
    SimDev::deleteTable(t);
}
} // namespace

int main() {
    testCompositorWiredReserve();
    testIdleLruReclaimAndPressureRetry();
    testNonEvictionGuards();
    testZombieEarlyRetireAndBatchReap();
    testLockSplitMapUnmapAndRc3();
    testBatchedPteFlushAndCoalescedTlb();
    testAllocAndUmaZeroFailure();
    testMidRangeRollbackAndStaleGen();
    testTlbTimeoutAndPrevalidationRefusal();
    testCloseAllDuringRetire();
    printf("test_k1_mm_gpuvm: OK\n");
    return 0;
}
