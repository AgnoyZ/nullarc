// SPDX-License-Identifier: MIT
// test_v2_vram_telemetry.cpp — the v2 BO memory accounting that feeds debug.phx_vram_used_bytes and
// phxGpuTelemetry (Item #67, Commit 1).
//
// On live v0.4.0 (D5FDA1EF) the global VRAM counter was permanently 0: PhxBringupService read
// telemetry_.vramUsedBytes() on every PM tick, but nothing ever called PhxTelemetryTracker::addMemory(). The
// tables below prove the new core-side observer (mm::MemoryObserver) reports every BO backing exactly once:
//   * visible VRAM, high-UMA VRAM, GTT and host imports land in the right bucket, globally and per PID;
//   * a deferred free (GPU still behind lastSeq) does NOT report until the zombie is reaped;
//   * clientClose / closeAll releases every bucket and returns the tracker to exactly 0;
//   * two client tables stay isolated per PID;
//   * repeated teardown never double-decrements or underflows.
#include "harness.h"

#include <cstdio>
#include <cstring>

#include "PhxTelemetry.h"

using namespace phx;
using namespace phx::test;

namespace {

// The production adapter shape: BoTable -> observer -> PhxTelemetryTracker::addMemory(pid, ...).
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
        CHECK(tracker != nullptr);
        tracker->addMemory(pid, vramDelta, gttDelta, hostDelta);
    }
};

static const PhxPidTelemetry *pidEntry(const PhxGpuTelemetrySnapshot &s, int32_t pid) {
    for (uint32_t i = 0; i < s.pidCount; i++)
        if (s.pids[i].pid == pid) return &s.pids[i];
    return nullptr;
}

static PhxGpuTelemetrySnapshot snap(telemetry::PhxTelemetryTracker &t) {
    PhxGpuTelemetrySnapshot s{};
    t.snapshot(s, 1000000000ull, 4096ull << 20, 2048ull << 20);
    return s;
}

static constexpr int32_t kPidA = 100;
static constexpr int32_t kPidB = 200;
static constexpr uint64_t kVis = 64ull << 10;
static constexpr uint64_t kHi = 128ull << 10;
static constexpr uint64_t kGtt = 32ull << 10;
static constexpr uint64_t kHost = 16ull << 10;
static constexpr uint64_t kVisB = 8ull << 10;

} // namespace

int main() {
    SimDev dev;
    dev.pool.setMode(1);   // admit the pilot high-UMA window: the hi-UMA BO goes through the carve-out

    telemetry::PhxTelemetryTracker tracker;
    TrackerObserver obsA{&tracker, kPidA};
    TrackerObserver obsB{&tracker, kPidB};

    mm::BoTable *a = dev.newTable();
    mm::BoTable *b = dev.newTable();
    a->setMemoryObserver(&obsA);
    b->setMemoryObserver(&obsB);

    uint64_t sz = 0;
    uint32_t dom = 0, bits = 0;
    mm::BoHandle vis{}, hi{}, gtt{}, host{}, visB{};

    // ---- 1. every domain is bucketed the way the pools classify it ------------------------------------------
    CHECK_EQ(a->create(mm::BoCreateIn{kVis, 0, mm::kDomainVram, 0}, &vis, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(sz, kVis);
    CHECK_EQ(a->create(mm::BoCreateIn{kHi, 0, mm::kDomainVram, mm::kCreateNoCpuAccess}, &hi, &sz, &dom, &bits),
             Status::Ok);
    CHECK_EQ(bits & mm::kPlacedHiPool, mm::kPlacedHiPool);   // really the high pool, not visible VRAM
    CHECK_EQ(a->create(mm::BoCreateIn{kGtt, 0, mm::kDomainGtt, 0}, &gtt, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(a->importHost(0x100000ull, kHost, reinterpret_cast<void *>(0x1000), &host), Status::Ok);
    CHECK_EQ(b->create(mm::BoCreateIn{kVisB, 0, mm::kDomainVram, 0}, &visB, &sz, &dom, &bits), Status::Ok);

    CHECK_EQ(tracker.vramUsedBytes(), kVis + kHi + kVisB);
    CHECK_EQ(tracker.gttUsedBytes(), kGtt);
    CHECK_EQ(tracker.hostUsedBytes(), kHost);
    CHECK_EQ(obsA.vram, static_cast<int64_t>(kVis + kHi));
    CHECK_EQ(obsB.vram, static_cast<int64_t>(kVisB));

    PhxGpuTelemetrySnapshot s = snap(tracker);
    CHECK_EQ(s.pidCount, 2u);
    const PhxPidTelemetry *pa = pidEntry(s, kPidA), *pb = pidEntry(s, kPidB);
    CHECK(pa && pb);
    CHECK_EQ(pa->vramBytes, kVis + kHi);
    CHECK_EQ(pa->gttBytes, kGtt);
    CHECK_EQ(pa->hostBytes, kHost);
    CHECK_EQ(pb->vramBytes, kVisB);
    CHECK_EQ(pb->gttBytes, 0ull);
    CHECK_EQ(s.vramUsedBytes, kVis + kHi + kVisB);

    // ---- 2. normal boClose releases exactly the right bucket, once -----------------------------------------
    CHECK_EQ(a->free(mm::toUserspace(vis), 0), Status::Ok);
    CHECK_EQ(tracker.vramUsedBytes(), kHi + kVisB);
    CHECK_EQ(a->free(mm::toUserspace(gtt), 0), Status::Ok);
    CHECK_EQ(tracker.gttUsedBytes(), 0ull);
    CHECK_EQ(a->free(mm::toUserspace(host), 0), Status::Ok);
    CHECK_EQ(tracker.hostUsedBytes(), 0ull);
    s = snap(tracker);
    pa = pidEntry(s, kPidA);
    CHECK(pa);
    CHECK_EQ(pa->vramBytes, kHi);

    // ---- 3. deferred fence retirement: no delta until the GPU is past lastSeq, then exactly one ------------
    mm::BoHandle deferred{};
    CHECK_EQ(a->create(mm::BoCreateIn{kGtt, 0, mm::kDomainGtt, 0}, &deferred, &sz, &dom, &bits), Status::Ok);
    a->setLastSeq(10);
    dev.gpu.retired = 5;
    CHECK_EQ(a->free(mm::toUserspace(deferred), 10), Status::Ok);
    CHECK_EQ(a->zombieCount(), 1u);
    CHECK_EQ(tracker.gttUsedBytes(), kGtt);   // still accounted: the backing is still held
    CHECK_EQ(tracker.vramUsedBytes(), kHi + kVisB);

    const uint32_t callsBeforeReap = obsA.calls;
    dev.gpu.retired = 10;
    a->reap(false);
    CHECK_EQ(a->zombieCount(), 0u);
    CHECK_EQ(tracker.gttUsedBytes(), 0ull);
    CHECK_EQ(obsA.calls, callsBeforeReap + 1);   // exactly one release delta, never two

    // ---- 4. high-UMA deferred retirement is the same one-release rule --------------------------------------
    mm::BoHandle hi2{};
    CHECK_EQ(a->create(mm::BoCreateIn{kHi, 0, mm::kDomainVram, mm::kCreateNoCpuAccess}, &hi2, &sz, &dom, &bits),
             Status::Ok);
    const uint64_t vramBefore = tracker.vramUsedBytes();
    a->setLastSeq(20);
    dev.gpu.retired = 15;
    CHECK_EQ(a->free(mm::toUserspace(hi2), 20), Status::Ok);
    CHECK_EQ(tracker.vramUsedBytes(), vramBefore);
    const uint32_t callsBeforeUmaReap = obsA.calls;
    dev.gpu.retired = 20;
    a->reap(false);
    CHECK_EQ(tracker.vramUsedBytes(), vramBefore - kHi);
    CHECK_EQ(obsA.calls, callsBeforeUmaReap + 1);

    // ---- 5. clientClose teardown: every bucket returns to 0, and a second teardown does not underflow ------
    CHECK_EQ(a->free(mm::toUserspace(hi), 0), Status::Ok);
    a->closeAll();
    CHECK_EQ(a->stats().liveBos, 0u);
    b->closeAll();
    CHECK_EQ(tracker.vramUsedBytes(), 0ull);
    CHECK_EQ(tracker.gttUsedBytes(), 0ull);
    CHECK_EQ(tracker.hostUsedBytes(), 0ull);
    CHECK_EQ(obsA.vram, 0);
    CHECK_EQ(obsA.gtt, 0);
    CHECK_EQ(obsA.host, 0);
    s = snap(tracker);
    CHECK_EQ(s.pidCount, 0u);   // the entries reclaimed once empty

    a->closeAll();   // idempotent: nothing to release, nothing to decrement
    b->closeAll();
    CHECK_EQ(tracker.vramUsedBytes(), 0ull);
    CHECK(obsB.vram == 0 && obsB.gtt == 0 && obsB.host == 0);

    // ---- 6. multi-PID isolation survives one client's teardown ---------------------------------------------
    mm::BoHandle x{}, y{};
    CHECK_EQ(a->create(mm::BoCreateIn{kVis, 0, mm::kDomainVram, 0}, &x, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(b->create(mm::BoCreateIn{kVisB, 0, mm::kDomainVram, 0}, &y, &sz, &dom, &bits), Status::Ok);
    a->closeAll();
    s = snap(tracker);
    pa = pidEntry(s, kPidA);
    pb = pidEntry(s, kPidB);
    CHECK(!pa);                       // pid A fully reclaimed
    CHECK(pb && pb->vramBytes == kVisB);
    CHECK_EQ(s.vramUsedBytes, kVisB);
    b->closeAll();
    CHECK_EQ(tracker.vramUsedBytes(), 0ull);

    dev.deleteTable(a);
    dev.deleteTable(b);
    dev.expectNoLeaks();
    printf("test_v2_vram_telemetry: OK (alloc/free vis+high-UMA+GTT+host, deferred reap, closeAll, "
           "multi-PID, no underflow)\n");
    return 0;
}