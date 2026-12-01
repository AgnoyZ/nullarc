// SPDX-License-Identifier: MIT
// tsan_bo_churn.cpp — gate G3 under load. 4 clients x 3 threads over phx::mm::BoTable (one table per client, as
// live: one IOAccelPhxNativeClient per process), all sharing ONE UmaPool and ONE WiredBudget (both provider-wide
// in the kext) and one GPU thread that advances the retire sequence and reaps. 10^5 operations per client:
// create / free / map / unmap / stale-handle retries, with every path that releases a backing reached. TSan must
// report 0 races; at the end every table is closed with 0 live, 0 zombies, freeSlots == kMaxBos - 1, the pool
// empty, and nothing leaked. Stale kernel-side handles (the generation moved on) must resolve to nothing.
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "harness.h"

using namespace phx;
using namespace phx::test;

// The GPU as the table sees it from many threads at once: the retire sequence is a lock-free atomic, the PTE
// bookkeeping (the fake's stand-in for the page tables under gpuLock) is behind a mutex.
struct TsanGpu : mm::GpuMapper, public mm::RetireSource {
    std::atomic<uint64_t> retired{0};
    std::atomic<bool> ready{true};
    std::mutex ptLock;
    uint64_t ptes = 0, unmaps = 0;
    std::atomic<uint64_t> mapCalls{0};

    bool gpuReady() const override { return ready.load(std::memory_order_acquire); }
    uint64_t gpuRetired() const override { return retired.load(std::memory_order_acquire); }
    bool gpuBusy(uint64_t seq) const override { return seq != 0 && retired.load(std::memory_order_acquire) < seq; }
    bool mapSys(uint32_t, uint64_t, phx_os_mem *, uint64_t, uint64_t) override {
        std::lock_guard<std::mutex> g(ptLock); ptes++; mapCalls++; return true;
    }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override {
        std::lock_guard<std::mutex> g(ptLock); ptes++; mapCalls++; return true;
    }
    bool unmap(uint32_t, uint64_t, uint64_t) override { std::lock_guard<std::mutex> g(ptLock); unmaps++; return true; }
};

struct Shared {
    TsanGpu gpu;
    mm::UmaPool pool;
    mm::WiredBudget budget;
};

static constexpr int kClients = 4, kThreads = 3, kOpsPerClient = 100000;

// What one thread of one client does. Its own xorshift, its own small ring of live handles, its own stale list.
static void churn(Shared &sh, mm::BoTable *t, uint64_t seed, std::atomic<uint64_t> *staleSeen) {
    uint64_t rng = seed;
    auto next = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
    std::vector<mm::BoHandle> ring;          // live kernel-side handles this thread made
    mm::BoHandle stale{}; bool haveStale = false;
    const uint64_t kVaBase = 0x100000000ull + (seed & 0xFFFFull) * 0x1000000ull;
    for (int i = 0; i < kOpsPerClient / kThreads; i++) {
        const uint64_t roll = next() % 100;
        if (ring.size() < 4 || roll < 40) {
            const uint64_t sizes[] = {4096, 8192, 4096 + 1, 1ull << 20, 65ull << 10};
            const uint64_t size = next() % 19 == 0 ? 0 : sizes[next() % 5];
            const uint64_t dom = (next() % 3 == 0) ? mm::kDomainVram : mm::kDomainGtt;
            uint64_t flags = 0;
            if (dom == mm::kDomainVram && next() % 2 == 0) flags = mm::kCreateNoCpuAccess;
            mm::BoHandle h{}; uint64_t sz = 0; uint32_t d = 0, b = 0;
            const Status st = t->create(mm::BoCreateIn{size, 0, dom, flags}, &h, &sz, &d, &b);
            if (st == Status::Ok) ring.push_back(h);
            else CHECK(st == Status::BadArgument || st == Status::NoMemory || st == Status::NoResources);
        } else if (roll < 80) {
            const size_t k = next() % ring.size();
            const mm::BoHandle h = ring[k];
            // free by userspace handle with a lastSeq that is sometimes ahead of the GPU (a zombie)
            const uint64_t seq = (next() % 4 == 0) ? sh.gpu.gpuRetired() + 1 + (next() % 3) : 0;
            CHECK(t->free(mm::toUserspace(h), seq) == Status::Ok);
            // the kernel-side handle is now stale: the slot is cleared or reused with a new generation
            t->lock();
            CHECK(t->lookup(h) == nullptr);
            t->unlock();
            (*staleSeen)++;
            haveStale = true; stale = h;
            ring.erase(ring.begin() + static_cast<long>(k));
        } else if (roll < 96) {
            const mm::BoHandle h = ring[next() % ring.size()];
            const uint64_t va = kVaBase + (next() % 1024) * 0x10000ull;
            const Status st = t->map(mm::toUserspace(h), va, 0, 4096, mm::kVmPageExecutable, mm::kVaOpMap);
            CHECK(st == Status::Ok || st == Status::BadArgument || st == Status::NotFound);
            if (st == Status::Ok) CHECK(t->map(mm::toUserspace(h), va, 0, 4096, 0, mm::kVaOpUnmap) == Status::Ok);
        } else {
            // a stale handle retried: by userspace index it is NotFound (or, if the slot was reused, it is someone
            // else's BO now and the free is simply valid for THAT BO: so only the kernel-side handle is a proof)
            if (haveStale) {
                t->lock(); CHECK(t->lookup(stale) == nullptr); t->unlock();
                // by userspace index the slot may be empty (NotFound), or hold a NEW BO of this client: the map is
                // then that BO's business and another thread may free it meanwhile, so the unmap may be NotFound too
                const Status st = t->map(mm::toUserspace(stale), kVaBase, 0, 4096, 0, mm::kVaOpMap);
                CHECK(st == Status::NotFound || st == Status::Ok || st == Status::BadArgument);   // overlap with a live map
                if (st == Status::Ok) {
                    const Status u = t->map(mm::toUserspace(stale), kVaBase, 0, 4096, 0, mm::kVaOpUnmap);
                    CHECK(u == Status::Ok || u == Status::NotFound);
                }
            }
        }
    }
    for (mm::BoHandle h : ring) CHECK(t->free(mm::toUserspace(h), 0) == Status::Ok);
}

int main() {
    SimDev dev;                                 // the pool, probed and admitted, with the EFI map in place
    dev.pool.setMode(1);
    Shared sh; sh.gpu.retired = 0;
    dev.pool.setRetireSource(&sh.gpu);          // ONE GPU: the pool waits on the same retire counter the tables do
    mm::BoTable *tables[kClients];
    for (int c = 0; c < kClients; c++) {
        tables[c] = new mm::BoTable();
        CHECK(tables[c]->init(dev.os, static_cast<uint64_t>(c + 1), &dev.budget, &dev.pool, &sh.gpu, static_cast<uint32_t>(c + 1)) == Status::Ok);
    }
    // the GPU: advances the retire sequence and reaps every table, until the clients are done
    std::atomic<bool> done{false};
    std::thread gpuThread([&] {
        uint64_t seq = 0;
        while (!done.load(std::memory_order_acquire)) {
            seq += 1 + (seq & 3);
            sh.gpu.retired.store(seq, std::memory_order_release);
            for (int c = 0; c < kClients; c++) tables[c]->reapRetired(seq);
            phx_os_sim_step(dev.os, 1000);     // 1 us of fake clock
        }
    });
    std::atomic<uint64_t> staleSeen{0};
    std::vector<std::thread> th;
    for (int c = 0; c < kClients; c++)
        for (int k = 0; k < kThreads; k++)
            th.emplace_back([&sh, t = tables[c], seed = 0x1234567ull * (static_cast<uint64_t>(c) + 1) + k, &staleSeen] {
                churn(sh, t, seed, &staleSeen); });   // by value: the loop variables change before the thread runs
    for (auto &x : th) x.join();
    done.store(true, std::memory_order_release);
    gpuThread.join();
    // the final state: every table drains to nothing, and the shared pool and budget are back to zero
    for (int c = 0; c < kClients; c++) {
        mm::BoTable *t = tables[c];
        sh.gpu.retired.store(~0ull, std::memory_order_release);
        t->reap(~0ull);
        const auto st = t->stats();
        CHECK_EQ(st.liveBos, 0u); CHECK_EQ(st.zombies, 0u);         // ...and every one was released in the end
        CHECK_EQ(st.freeSlots, mm::kMaxBos - 1);              // "freeCount == kMaxBos - 1"
        CHECK_EQ(st.liveMaps, 0u);
        CHECK_EQ(st.visUsed + st.hiUsed + st.gttUsed + st.hostUsed + st.umaUsed, 0ull);
        CHECK(t->deferredCount > 0);                           // zombies were deferred... (cumulative counter)
        t->closeAll();
        dev.deleteTable(t);
    }
    CHECK_EQ(dev.pool.stats().liveCount, 0u);
    CHECK_EQ(dev.budget.bytes(), 0);
    CHECK(!dev.pool.stats().faulted);
    CHECK(staleSeen.load() > 1000);
    CHECK(sh.gpu.mapCalls.load() > 0);
    dev.expectNoLeaks();
    printf("tsan_bo_churn: OK (%d clients x %d threads x %d ops, %llu stale handles resolved to nothing)\n",
           kClients, kThreads, kOpsPerClient, (unsigned long long)staleSeen.load());
    return 0;
}
