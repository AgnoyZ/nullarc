// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "PhxTelemetry.h"
#include "phx_telemetry_compat.h"

using phx::telemetry::PhxTelemetryTracker;
using phx::telemetry::clampFallbackNs;
using phx::telemetry::ticksToNs;

static void testTicksToNs() {
    assert(ticksToNs(0, 1000) == 0);
    assert(ticksToNs(1000, 1000) == 0);
    assert(ticksToNs(2000, 1000) == 0);
    assert(ticksToNs(1000, 1100) == 1000ull);
    assert(ticksToNs(50000, 150000) == 1000000ull);
    assert(ticksToNs(10, 10 + 1000000001ull) == 0);
    assert(ticksToNs(10, 10 + 1000000000ull) == 10000000000ull);

    assert(clampFallbackNs(100, 100) == 0);
    assert(clampFallbackNs(200, 100) == 0);
    assert(clampFallbackNs(1000, 5000) == 4000);
    assert(clampFallbackNs(1000, 1000 + 200000000ull) == 50000000ull);
}

static void testPidLifecycleAndMemory() {
    PhxTelemetryTracker tracker;
    tracker.reset();

    assert(tracker.clientOpen(100, "WindowServer"));
    assert(tracker.clientOpen(100, "WindowServer"));
    assert(tracker.clientOpen(200, "Safari"));
    assert(!tracker.clientOpen(0, "invalid"));
    assert(!tracker.clientOpen(-5, "invalid"));

    tracker.addMemory(100, 64 * 1024 * 1024, 16 * 1024 * 1024, 4 * 1024 * 1024);
    tracker.addMemory(200, 128 * 1024 * 1024, 32 * 1024 * 1024, 0);
    tracker.noteSubmit(100, 123456789ull);
    tracker.addGpuTime(100, 25000000ull, true);
    tracker.noteSubmit(200, 223456789ull);
    tracker.addGpuTime(200, 50000000ull, false);

    PhxGpuTelemetrySnapshot snap{};
    tracker.snapshot(snap, 1000000000ull, 4ull << 30, 2ull << 30);
    assert(snap.version == PHX_TELEMETRY_ABI_VERSION);
    assert(snap.pidCount == 2);
    assert(snap.vramTotalBytes == (4ull << 30));
    assert(snap.vramUsedBytes == (192ull << 20));
    assert(snap.gttTotalBytes == (2ull << 30));
    assert(snap.gttUsedBytes == (48ull << 20));
    assert(snap.hostUsedBytes == (4ull << 20));
    assert(snap.totalGpuBusyNs == 75000000ull);
    assert(tracker.hwTsCount() == 1);
    assert(tracker.fallbackTsCount() == 1);

    assert(snap.pids[0].pid == 100);
    assert(snap.pids[0].activeClients == 2);
    assert(snap.pids[0].accumulatedGpuNs == 25000000ull);
    assert(snap.pids[0].lastSubmittedAbs == 123456789ull);
    assert(snap.pids[0].vramBytes == (64ull << 20));
    assert(snap.pids[0].gttBytes == (16ull << 20));
    assert(snap.pids[0].hostBytes == (4ull << 20));
    assert(snap.pids[0].submitCount == 1);
    assert(strcmp(snap.pids[0].procName, "WindowServer") == 0);

    tracker.clientClose(100);
    tracker.snapshot(snap, 1050000000ull, 4ull << 30, 2ull << 30);
    assert(snap.pidCount == 2);
    assert(snap.pids[0].activeClients == 1);

    tracker.clientClose(200);
    tracker.snapshot(snap, 1050000000ull, 4ull << 30, 2ull << 30);
    assert(snap.pidCount == 2);

    tracker.addMemory(200, -(256 * 1024 * 1024), -(64 * 1024 * 1024), 0);
    tracker.snapshot(snap, 1050000000ull, 4ull << 30, 2ull << 30);
    assert(snap.pidCount == 1);
    assert(snap.pids[0].pid == 100);
    assert(snap.vramUsedBytes == 0);
}

static void testUtilSlidingWindow() {
    PhxTelemetryTracker tracker;
    tracker.reset();
    assert(tracker.clientOpen(42, "Bench"));

    assert(tracker.computeUtilPct(1000000000ull) == 0);

    tracker.addGpuTime(42, 50000000ull, true);
    assert(tracker.computeUtilPct(1050000000ull) == 0);
    assert(tracker.computeUtilPct(1200000000ull) == 25);

    assert(tracker.computeUtilPct(1250000000ull) == 25);

    tracker.addGpuTime(42, 300000000ull, true);
    assert(tracker.computeUtilPct(1400000000ull) == 100);

    assert(tracker.computeUtilPct(1600000000ull) == 0);
}

static void testMaxPidsBound() {
    PhxTelemetryTracker tracker;
    tracker.reset();
    for (int32_t pid = 1; pid <= static_cast<int32_t>(PHX_TELEMETRY_MAX_PIDS); ++pid) {
        assert(tracker.clientOpen(pid, "proc"));
    }
    assert(!tracker.clientOpen(9999, "overflow"));
    tracker.clientClose(1);
    assert(tracker.clientOpen(9999, "reused"));
}

static void testSmuTelemetryHelpers() {
    using phx::telemetry::centiCToMilliCU32;
    using phx::telemetry::clampNonNegU32;
    using phx::telemetry::clampPct;
    using phx::telemetry::deriveGpuPowerMw;
    using phx::telemetry::effectiveGpuUtilPct;

    static_assert(sizeof(PhxGpuSmuTelemetry) == 64, "PhxGpuSmuTelemetry ABI v1 must be 64 bytes");
    assert(PHX_TELEMETRY_SMU_ABI_VERSION == 1u);
    assert(strcmp(PHX_TELEMETRY_SMU_FN, "phxGpuSmuTelemetry") == 0);

    // Prefer VDDCR_VDD when positive; fall back to clamped (apuMw - coreMwAvg).
    assert(deriveGpuPowerMw(12500, 35000, 18000) == 12500u);
    assert(deriveGpuPowerMw(0, 35000, 18000) == 17000u);
    assert(deriveGpuPowerMw(-1, 35000, 18000) == 17000u);
    assert(deriveGpuPowerMw(0, 15000, 20000) == 0u);
    assert(deriveGpuPowerMw(0, -100, 100) == 0u);

    // centi-°C -> milli-°C conversion & clamping.
    assert(centiCToMilliCU32(4087) == 40870u);
    assert(centiCToMilliCU32(0) == 0u);
    assert(centiCToMilliCU32(-500) == 0u);
    assert(centiCToMilliCU32(25000) == 200000u);

    // Utilization blending & clamps.
    assert(clampPct(-5) == 0u);
    assert(clampPct(42) == 42u);
    assert(clampPct(150) == 100u);
    assert(clampNonNegU32(-1) == 0u);
    assert(clampNonNegU32(2700) == 2700u);
    assert(effectiveGpuUtilPct(35u, 80u) == 35u);
    assert(effectiveGpuUtilPct(0u, 64u) == 64u);
    assert(effectiveGpuUtilPct(120u, 0u) == 100u);
    assert(effectiveGpuUtilPct(0u, 150u) == 100u);
}

static void testNativeTelemetryCompat() {
    using namespace phx::telemetry;

    // Property / sysctl names verified against exelban/stats v3.1.5 reader.swift.
    assert(strcmp(kInUseSystemMemoryKey, "In use system memory") == 0);
    assert(strcmp(kIogpuWiredLimitMbSysctl, "iogpu.wired_limit_mb") == 0);
    assert(strcmp(kAppUsageKey, "AppUsage") == 0);
    assert(strcmp(kAccumulatedGpuTimeKey, "accumulatedGPUTime") == 0);
    assert(strcmp(kIOUserClientCreatorKey, "IOUserClientCreator") == 0);

    // iogpu.wired_limit_mb derives from the PhxBringup VRAM total (MiB), with a 4096 fallback and clamp.
    assert(wiredLimitMbFromVramTotal(0) == 4096u);
    assert(wiredLimitMbFromVramTotal(1) == 1u);
    assert(wiredLimitMbFromVramTotal(1ull << 20) == 1u);
    assert(wiredLimitMbFromVramTotal((1ull << 20) + 1ull) == 2u);
    assert(wiredLimitMbFromVramTotal(512ull << 20) == 512u);
    assert(wiredLimitMbFromVramTotal(4ull << 30) == 4096u);
    assert(wiredLimitMbFromVramTotal((4ull << 30) + 1ull) == 4097u);
    assert(wiredLimitMbFromVramTotal(1ull << 62) == kMaxWiredLimitMb);
    assert(wiredLimitMbFromVramTotal(0xFFFFFFFFFFFFFFFFull) == kMaxWiredLimitMb);

    // "In use system memory" is the active VRAM byte count (matches the 4096 MiB ceiling).
    assert(inUseSystemMemoryBytes(573087744ull) == 573087744ull);
    assert(inUseSystemMemoryBytes(0ull) == 0ull);

    // accumulatedGPUTime is monotonically non-decreasing across tracker resets / PID reuse.
    assert(monotonicAccumulatedGpuNs(0ull, 25000000ull) == 25000000ull);
    assert(monotonicAccumulatedGpuNs(25000000ull, 25000000ull) == 25000000ull);
    assert(monotonicAccumulatedGpuNs(25000000ull, 0ull) == 25000000ull);
    assert(monotonicAccumulatedGpuNs(25000000ull, 10000000ull) == 25000000ull);
    assert(monotonicAccumulatedGpuNs(0xFFFFFFFFFFFFFFF0ull, 5ull) == 0xFFFFFFFFFFFFFFF0ull);
    assert(monotonicAccumulatedGpuNs(0xFFFFFFFFFFFFFFF0ull, 0xFFFFFFFFFFFFFFFFull) ==
           0xFFFFFFFFFFFFFFFFull);

    // IOUserClientCreator schema: "pid <pid>, <name>" exactly as Stats parseClient expects.
    char creator[64];
    formatUserClientCreator(creator, sizeof(creator), 204, "WindowServer");
    assert(strcmp(creator, "pid 204, WindowServer") == 0);
    formatUserClientCreator(creator, sizeof(creator), 42, "");
    assert(strcmp(creator, "pid 42, unknown") == 0);
    formatUserClientCreator(creator, sizeof(creator), 42, nullptr);
    assert(strcmp(creator, "pid 42, unknown") == 0);

    // Stats parseClient: hasPrefix("pid "), split on first comma, trim, pid > 0, non-empty name.
    assert(strncmp(creator, "pid ", 4) == 0);
    const char *comma = strchr(creator, ',');
    assert(comma != nullptr);
    assert(atoi(creator + 4) == 42);
    assert(strcmp(comma + 2, "unknown") == 0);

    // Overlong names are bounded to PHX_TELEMETRY_NAME_LEN - 1 bytes.
    char longName[64];
    memset(longName, 'a', sizeof(longName) - 1);
    longName[sizeof(longName) - 1] = '\0';
    formatUserClientCreator(creator, sizeof(creator), 1234, longName);
    assert(strlen(creator) == 4 + 4 + 2 + (PHX_TELEMETRY_NAME_LEN - 1));

    // Truncation never overruns or leaves the buffer unterminated.
    char tiny[8];
    memset(tiny, 'Z', sizeof(tiny));
    formatUserClientCreator(tiny, sizeof(tiny), 204, "WindowServer");
    assert(tiny[sizeof(tiny) - 1] == '\0');
    assert(strncmp(tiny, "pid 204", 7) == 0);

    // One aggregated AppUsage entry per client keeps Stats' queues.count stable at 1.
    assert(kAppUsageQueuesPerClient == 1u);
}

static void testGpuTimeResetAndSaturation() {
    PhxTelemetryTracker tracker;
    tracker.reset();
    for (int32_t pid = 1; pid <= static_cast<int32_t>(PHX_TELEMETRY_MAX_PIDS); ++pid) {
        assert(tracker.clientOpen(pid, "proc"));
    }
    // Table is saturated: a new PID is refused, but an existing PID and the device total still update.
    assert(!tracker.clientOpen(9999, "overflow"));
    tracker.addGpuTime(1, 1000000ull, true);
    const uint64_t totalBefore = tracker.totalGpuBusyNs();
    tracker.addGpuTime(9999, 5000000ull, true);
    assert(tracker.totalGpuBusyNs() == totalBefore + 5000000ull);

    PhxGpuTelemetrySnapshot snap{};
    tracker.snapshot(snap, 1000000000ull, 4ull << 30, 2ull << 30);
    uint64_t pid1Before = 0;
    bool found = false;
    for (uint32_t i = 0; i < snap.pidCount; ++i) {
        if (snap.pids[i].pid == 1) {
            pid1Before = snap.pids[i].accumulatedGpuNs;
            found = true;
        }
    }
    assert(found && pid1Before == 1000000ull);

    // Slot reclaim on close resets the tracker entry; the published value must not move backwards.
    tracker.clientClose(1);
    assert(tracker.clientOpen(1, "reused"));
    tracker.snapshot(snap, 1050000000ull, 4ull << 30, 2ull << 30);
    uint64_t pid1AfterReset = 0;
    for (uint32_t i = 0; i < snap.pidCount; ++i) {
        if (snap.pids[i].pid == 1) {
            pid1AfterReset = snap.pids[i].accumulatedGpuNs;
        }
    }
    assert(pid1AfterReset == 0ull);
    assert(phx::telemetry::monotonicAccumulatedGpuNs(pid1Before, pid1AfterReset) == pid1Before);

    // Single-submit sanity cap still rejects absurd durations without moving any accumulator.
    const uint64_t totalNow = tracker.totalGpuBusyNs();
    tracker.addGpuTime(1, phx::telemetry::kMaxSingleSubmitNs + 1ull, true);
    assert(tracker.totalGpuBusyNs() == totalNow);
}

int main() {
    testTicksToNs();
    testPidLifecycleAndMemory();
    testUtilSlidingWindow();
    testMaxPidsBound();
    testSmuTelemetryHelpers();
    testNativeTelemetryCompat();
    testGpuTimeResetAndSaturation();
    printf("test_phx_telemetry: PASS\n");
    return 0;
}
