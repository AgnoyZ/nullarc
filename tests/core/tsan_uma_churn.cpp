// SPDX-License-Identifier: MIT
// tsan_uma_churn.cpp — gate G3 on the high-UMA pool itself: 8 threads alloc / free / encode-PTE / query over ONE
// phx::mm::UmaPool while a GPU thread advances the retire sequence, with the pool's S4 mirror attached and the
// observer counting. Every free either releases (the GPU is past it) or quarantines (the bounded wait ran out),
// and in both cases the slot's bytes leave the owner's count exactly once: no double release, no lost slot.
// TSan: 0 races. End: free everything, the pool is empty, nothing leaked.
#include <atomic>
#include <mutex>
#include <chrono>
#include <thread>
#include <vector>

#include "harness.h"

using namespace phx;
using namespace phx::test;

struct TsanGpu : mm::GpuMapper, public mm::RetireSource {
    std::atomic<uint64_t> retired{0};
    std::atomic<bool> ready{true};
    bool gpuReady() const override { return ready.load(std::memory_order_acquire); }
    uint64_t gpuRetired() const override { return retired.load(std::memory_order_acquire); }
    bool gpuBusy(uint64_t seq) const override { return seq != 0 && retired.load(std::memory_order_acquire) < seq; }
    bool mapSys(uint32_t, uint64_t, phx_os_mem *, uint64_t, uint64_t) override { return true; }
    bool mapUma(uint32_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t, bool) override { return true; }
    bool unmap(uint32_t, uint64_t, uint64_t) override { return true; }
};

struct Obs : mm::UmaObserver {
    std::atomic<int> allocs{0}, frees{0}, deferred{0};
    void onAllocated(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t) override { allocs++; }
    void onFreed(uint32_t, uint64_t, uint64_t) override { frees++; }
    void onFreeDeferred(uint32_t, uint64_t, uint64_t) override { deferred++; }
};

static constexpr int kThreads = 8, kOps = 20000;

// One phase: kThreads over the pool while the GPU retires at a fixed rate. `far` selects the frees' lastSeq policy:
// false = 0 or +1..+8 ahead of the GPU (caught up inside the bounded wait: the pool stays healthy, this is the long
// churn), true = one free in 40 names a sequence the GPU cannot reach in the wait (+2^20): the wait runs out, the
// slot is quarantined and the pool fails closed, after which nothing more is given out.
struct PhaseResult { uint64_t released = 0, quarantined = 0, refused = 0; };
struct PhaseCounters { std::atomic<uint64_t> released{0}, quarantined{0}, refused{0}; };
static PhaseResult runPhase(SimDev &dev, TsanGpu &gpu, int ops, bool far) {
    PhaseCounters r;
    std::atomic<bool> done{false};
    // The GPU retires work only as it completes it: one step (1..8 sequences) per 10 ms of fake clock. The pool's
    // bounded wait is 2 ms of that clock, so a near seq (+1..+8) is caught up inside the wait and a far one (+2^20)
    // never is: the wait runs out, the slot is quarantined and the pool fails closed. (A thread spinning freely
    // would retire millions of sequences per real second and make the timeout unreachable.)
    std::thread gpuThread([&] {
        uint64_t seq = 0, lastStepNs = 0;
        while (!done.load(std::memory_order_acquire)) {
            const uint64_t now = phx_os_time_ns(dev.os);
            if (now - lastStepNs >= 10000000ull) { seq += 1 + (seq & 7); gpu.retired.store(seq, std::memory_order_release); lastStepNs = now; }
            phx_os_sim_step(dev.os, 1000);
            std::this_thread::yield();
        }
    });
    std::vector<std::thread> th;
    for (int k = 0; k < kThreads; k++) th.emplace_back([&, k] {
        uint64_t rng = 0xABCDEFull + static_cast<uint64_t>(k) * 7919u;
        auto next = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
        std::vector<phx::uma::HighUmaAllocator::Allocation> ring;
        const uint64_t ownerId = static_cast<uint64_t>(k + 1);
        for (int i = 0; i < ops; i++) {
            const uint64_t roll = next() % 100;
            if (ring.size() < 3 || roll < 50) {
                const uint64_t sizes[] = {4096, 65536, 4096 + 1, 1ull << 20, 3ull << 20};
                phx::uma::HighUmaAllocator::Allocation a{};
                const Status st = dev.pool.alloc(ownerId, sizes[next() % 5], 4096, &a);
                if (st == Status::Ok) ring.push_back(a);
                else { CHECK(st == Status::NoMemory); r.refused++; }
            } else {
                const size_t j = next() % ring.size();
                const auto a = ring[j];
                // a lastSeq ahead of the GPU: near (+1..+8: the GPU catches up inside the bounded wait) or far
                // (+2^20: it cannot, the wait runs out and the slot is r.quarantined, the pool failing closed)
                uint64_t seq = 0;
                if (next() % 3 == 0) seq = gpu.retired.load(std::memory_order_acquire) + 1 + (next() % 8);
                else if (far && next() % 40 == 0) seq = gpu.retired.load(std::memory_order_acquire) + (1ull << 20);
                const Status st = dev.pool.free(ownerId, a.slot, a.serial, seq);
                ring.erase(ring.begin() + static_cast<long>(j));
                if (st == Status::Ok) r.released++;
                else if (st == Status::Busy) { r.quarantined++; }
                else CHECK(st == Status::NoMemory || st == Status::NotFound);   // after a quarantine the pool is faulted
                // once faulted the pool refuses everything: this phase is over for this thread
                if (dev.pool.stats().faulted) break;
            }
            if (dev.pool.stats().faulted) break;
            // the read-only queries from a racing thread
            uint64_t pte = 0;
            if (!ring.empty()) {
                const auto &a = ring[next() % ring.size()];
                dev.pool.encodePagePte(ownerId, a.slot, a.serial, 0, true, &pte);
                dev.pool.pagePhysAddress(ownerId, a.slot, a.serial, 0, &pte);
            }
            uint64_t tot = 0, fr = 0; int mode = 0;
            dev.pool.queryHiPool(&tot, &fr, &mode);
        }
        // drain what this thread still holds (the GPU is driven past everything at the end)
        for (const auto &a : ring) {
            const Status st = dev.pool.free(ownerId, a.slot, a.serial, 0);   // the GPU is past 0: released now
            CHECK_EQ(st, Status::Ok);
            r.released++;
        }
    });
    for (auto &x : th) x.join();
    done.store(true, std::memory_order_release);
    gpuThread.join();
    return PhaseResult{r.released.load(), r.quarantined.load(), r.refused.load()};
}

int main() {
    SimDev dev;
    dev.pool.setMode(1);
    TsanGpu gpu; gpu.retired = 0;
    dev.pool.setRetireSource(&gpu);
    Obs obs; dev.pool.setObserver(&obs);

    // The GPU retires work only as it completes it: one step (1..8 sequences) per 10 ms of fake clock, so the pool's
    // bounded wait (2 ms of that clock) catches a near sequence up and never a far one. (A thread spinning freely
    // would retire millions of sequences per real second and make the timeout unreachable.)

    // Phase A: the long churn on a healthy pool (near sequences only)
    PhaseResult a = runPhase(dev, gpu, kOps, false);
    {
        const auto st = dev.pool.stats();
        CHECK(!st.faulted);
        CHECK_EQ(a.quarantined, 0ull);
        CHECK(obs.allocs.load() > 50000);                      // it really churned
        CHECK(obs.frees.load() > 50000);
        CHECK_EQ(st.liveCount, 0u);
    }
    // Phase B: the same threads, the same code, with far sequences: quarantine and fail-closed under load
    const PhaseResult b = runPhase(dev, gpu, kOps, true);
    const uint64_t released = a.released + b.released;
    const uint64_t quarantined = b.quarantined;


    // The accounting: every successful allocation was observed, and every release too. A quarantined slot is
    // held by the pool for good (fail closed: its pages are never handed out again) until the pool is re-probed.
    const auto st = dev.pool.stats();
    const auto &c = dev.pool.counters();
    // the observer saw every successful alloc and every release: observed allocs == releases + what is still held
    CHECK_EQ(obs.allocs.load(), obs.frees.load() + static_cast<int>(st.liveCount));
    // the pool's own counters agree with the observer and with what the threads were told
    CHECK_EQ(c.allocs, static_cast<int64_t>(obs.allocs.load()));
    CHECK_EQ(c.frees, static_cast<int64_t>(obs.frees.load()));
    CHECK_EQ(c.frees, static_cast<int64_t>(released));
    CHECK(obs.deferred.load() == 0);                     // no S4 hold in this test
    // only quarantined slots remain, if any; each quarantine trips the fault counter
    CHECK_EQ(st.liveCount, st.quarantinedCount);
    CHECK_EQ(c.faults, static_cast<int64_t>(st.quarantinedCount));
    CHECK_EQ(st.faulted, st.quarantinedCount != 0);
    CHECK(quarantined > 0);                          // the timeout path WAS reached under load
    CHECK_EQ(quarantined, st.quarantinedCount);      // ...and every timeout is one quarantined slot
    // A quarantined slot stays accounted (the pinned allocator: its pages are still pinned, never handed out again)
    CHECK_EQ(st.usedBytes, st.quarantinedBytes);
    CHECK_EQ(dev.pool.freeBytes(), 0ull);                   // faulted: the pool gives out nothing more
    phx::uma::HighUmaAllocator::Allocation again{};
    CHECK(dev.pool.alloc(1, 4096, 4096, &again) == Status::NoMemory);
    CHECK_EQ(dev.pool.stats().liveCount, st.liveCount);     // and nothing changed since the drain
    dev.pool.setObserver(nullptr);
    dev.expectNoLeaks();
    printf("tsan_uma_churn: OK (%d threads, %d ops each per phase: healthy phase %llu released / %llu refused; "
           "fail-closed phase %llu released / %llu quarantined / %llu refused; %d observed allocs, %d frees)\n",
           kThreads, kOps, (unsigned long long)a.released, (unsigned long long)a.refused,
           (unsigned long long)b.released, (unsigned long long)b.quarantined,
           (unsigned long long)b.refused, obs.allocs.load(), obs.frees.load());
    return 0;
}
