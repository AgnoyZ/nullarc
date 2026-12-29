#include <atomic>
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
struct TlbHooks {
    std::atomic<uint32_t> writes{0};
};

struct SpaceGpuMapper : GpuMapper {
    phx_os_ctx *os = nullptr;
    phx_os_mutex *gpuLock = nullptr;
    vm::Space *spaces[3]{};
    std::atomic<uint64_t> retired{0};

    bool gpuReady() const override { return true; }
    uint64_t gpuRetired() const override { return retired.load(); }
    bool gpuBusy(uint64_t seq) const override { return seq != 0 && retired.load() < seq; }
    bool mapSys(uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size) override {
        if (vmid < 1 || vmid > 3) return false;
        phx_os_mutex_lock(gpuLock);
        const Status mapped = spaces[vmid - 1]->mapPagesBatched(va, mem, off, size, vm::kSysPage);
        const Status flushed = mapped == Status::Ok ? vm::tlbFlush(os, vmid + 7) : mapped;
        phx_os_mutex_unlock(gpuLock);
        return flushed == Status::Ok;
    }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override {
        return false;
    }
    bool unmap(uint32_t vmid, uint64_t va, uint64_t size) override {
        if (vmid < 1 || vmid > 3) return false;
        phx_os_mutex_lock(gpuLock);
        const Status unmapped = spaces[vmid - 1]->unmapBatched(va, size);
        const Status flushed = unmapped == Status::Ok ? vm::tlbFlush(os, vmid + 7) : unmapped;
        phx_os_mutex_unlock(gpuLock);
        return flushed == Status::Ok;
    }
};

struct AtomicGpu : GpuMapper {
    std::atomic<uint64_t> retired{0};
    bool gpuReady() const override { return true; }
    uint64_t gpuRetired() const override { return retired.load(); }
    bool gpuBusy(uint64_t seq) const override { return seq != 0 && retired.load() < seq; }
    bool mapSys(uint32_t, uint64_t, phx_os_mem *, uint64_t, uint64_t) override { return true; }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override { return true; }
    bool unmap(uint32_t, uint64_t, uint64_t) override { return true; }
};

BoHandle tryCreate(BoTable *table, uint64_t bytes, uint64_t domain, uint64_t flags) {
    BoHandle handle{};
    uint64_t size = 0;
    uint32_t actualDomain = 0, bits = 0;
    const Status status = table->create(BoCreateIn{bytes, 4096, domain, flags}, &handle, &size,
                                        &actualDomain, &bits);
    return status == Status::Ok ? handle : BoHandle{};
}

void assertNoLeaks(SimDev &device) {
    uint32_t objects = 0;
    uint64_t bytes = 0;
    phx_os_sim_leaks(device.os, &objects, &bytes);
    CHECK_EQ(objects, 0u);
    CHECK_EQ(bytes, 0ull);
}
} // namespace

int main() {
    SimDev device;
    device.budget.setCapMb(64);
    device.budget.setCompositorReserveMb(16);
    device.pool.setMode(1);
    TlbHooks hooks;
    phx_os_sim_mmio_hook(device.os, vm::kRegInvEng17Ack,
        [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    phx_os_sim_mmio_hook(device.os, vm::kRegInvEng17Req, nullptr,
        [](void *user, uint32_t) { static_cast<TlbHooks *>(user)->writes.fetch_add(1); }, &hooks);
    phx_os_mutex *gpuLock = phx_os_mutex_alloc(device.os, "gpu", PHX_OS_RANK_GPU);
    CHECK(gpuLock);
    vm::Space spaces[4];
    for (uint32_t i = 0; i < 4; i++) {
        CHECK_EQ(spaces[i].init(device.os), Status::Ok);
        CHECK_EQ(spaces[i].acquire(device.os, 16), Status::Ok);
        CHECK_EQ(spaces[i].prepare(128), Status::Ok);
        spaces[i].hw = 8 + i;
    }
    phx_os_mem *batchMem = nullptr;
    CHECK_EQ(phx_os_mem_alloc(device.os, PHX_OS_MEM_SYS_PAGES, 16 * 4096, 4096, &batchMem), 0);
    SpaceGpuMapper gpu;
    gpu.os = device.os;
    gpu.gpuLock = gpuLock;
    gpu.spaces[0] = &spaces[0]; gpu.spaces[1] = &spaces[1]; gpu.spaces[2] = &spaces[2];
    BoTable *compositor = new BoTable();
    BoTable *normalA = new BoTable();
    BoTable *normalB = new BoTable();
    CHECK_EQ(compositor->init(device.os, 7, &device.budget, &device.pool, &gpu, 1), Status::Ok);
    CHECK_EQ(normalA->init(device.os, 8, &device.budget, &device.pool, &gpu, 2), Status::Ok);
    CHECK_EQ(normalB->init(device.os, 9, &device.budget, &device.pool, &gpu, 3), Status::Ok);
    compositor->setCompositor(true);

    std::atomic<bool> stopRetire{false};
    std::atomic<uint64_t> retired{0};
    std::vector<std::thread> workers;
    workers.emplace_back([&] {
        for (uint32_t i = 0; i < 600; i++) {
            BoHandle handle = tryCreate(compositor, 4096, kDomainGtt, 0);
            if (!handle.raw) continue;
            compositor->setReclaimable(handle.slot(), true, retired.load());
            if ((i & 1) == 0) {
                BoPin pin{};
                if (compositor->pinSys(handle.slot(), 0, 4096, &pin) == Status::Ok)
                    compositor->unpin(pin);
            }
            const uint64_t va = 0x10000000ull + static_cast<uint64_t>(i) * 4096;
            if (compositor->map(handle.slot(), va, 0, 4096, 0, kVaOpMap) == Status::Ok)
                compositor->map(handle.slot(), va, 0, 4096, 0, kVaOpUnmap);
            compositor->free(handle.slot(), retired.load() + 1);
            compositor->reclaimIdle(4096);
        }
    });
    workers.emplace_back([&] {
        for (uint32_t i = 0; i < 600; i++) {
            BoHandle handle = tryCreate(compositor, 4096, kDomainGtt, 0);
            if (!handle.raw) continue;
            compositor->setReclaimable(handle.slot(), (i & 1) != 0, retired.load());
            compositor->reapRetired(retired.load());
            compositor->free(handle.slot(), retired.load());
        }
    });
    workers.emplace_back([&] {
        for (uint32_t i = 0; i < 600; i++) {
            const uint64_t domain = (i % 3 == 0) ? kDomainVram : kDomainGtt;
            const uint64_t flags = domain == kDomainVram && (i & 1) ? kCreateNoCpuAccess : 0;
            BoHandle handle = tryCreate(normalA, 4096, domain, flags);
            if (!handle.raw) continue;
            normalA->setReclaimable(handle.slot(), true, retired.load());
            normalA->reclaimIdle(4096);
            const uint64_t va = 0x20000000ull + static_cast<uint64_t>(i) * 4096;
            if (normalA->map(handle.slot(), va, 0, 4096, 0, kVaOpMap) == Status::Ok)
                normalA->map(handle.slot(), va, 0, 4096, 0, kVaOpUnmap);
            normalA->free(handle.slot(), retired.load() + 1);
        }
    });
    workers.emplace_back([&] {
        for (uint32_t i = 0; i < 600; i++) {
            BoHandle handle = tryCreate(normalB, 4096, kDomainGtt, 0);
            if (!handle.raw) continue;
            normalB->setReclaimable(handle.slot(), true, retired.load());
            normalB->reapRetired(retired.load());
            const uint64_t va = 0x30000000ull + static_cast<uint64_t>(i) * 4096;
            if (normalB->map(handle.slot(), va, 0, 4096, 0, kVaOpMap) == Status::Ok)
                normalB->map(handle.slot(), va, 0, 4096, 0, kVaOpUnmap);
            normalB->free(handle.slot(), retired.load() + 1);
        }
    });
    workers.emplace_back([&] {
        while (!stopRetire.load()) {
            retired.fetch_add(1);
            gpu.retired.store(retired.load());
            compositor->reapRetired(retired.load());
            normalA->reapRetired(retired.load());
            normalB->reapRetired(retired.load());
        }
    });
    workers.emplace_back([&] {
        for (uint32_t i = 0; i < 300; i++) {
            vm::Space::BatchOp op{};
            op.kind = vm::Space::BatchOp::Kind::MapSys;
            op.va = 0x40000000ull + static_cast<uint64_t>(i) * 0x2000;
            op.bytes = 4096; op.mem = batchMem;
            phx_os_mutex_lock(gpuLock);
            CHECK_EQ(spaces[3].applyBatchAndFlush(&op, 1), Status::Ok);
            CHECK_EQ(spaces[3].unmapBatched(op.va, op.bytes), Status::Ok);
            CHECK_EQ(vm::tlbFlush(device.os, 11), Status::Ok);
            uint32_t ids[] = {8, 9, 10, 8};
            CHECK_EQ(vm::tlbFlushBatch(device.os, ids, 4), Status::Ok);
            phx_os_mutex_unlock(gpuLock);
        }
    });

    for (size_t i = 0; i < 4; i++) workers[i].join();
    stopRetire.store(true);
    workers[4].join();
    workers[5].join();
    gpu.retired.store(~0ull);
    compositor->reap(true);
    normalA->reap(true);
    normalB->reap(true);
    compositor->closeAll();
    normalA->closeAll();
    normalB->closeAll();
    CHECK_EQ(compositor->stats().liveBos, 0u);
    CHECK_EQ(compositor->stats().zombies, 0u);
    CHECK_EQ(normalA->stats().liveBos, 0u);
    CHECK_EQ(normalB->stats().liveBos, 0u);
    CHECK_EQ(device.budget.bytes(), 0ll);
    CHECK_EQ(device.pool.stats().liveCount, 0u);
    CHECK(phx_os_sim_last_violation(device.os) == nullptr);
    SimDev::deleteTable(compositor);
    SimDev::deleteTable(normalA);
    SimDev::deleteTable(normalB);
    for (vm::Space &space : spaces) space.releaseChunks();
    phx_os_mem_free(device.os, batchMem);
    phx_os_mutex_free(gpuLock);
    assertNoLeaks(device);
    printf("tsan_k1_mm_gpuvm: OK\n");
    return 0;
}
