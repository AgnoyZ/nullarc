// SPDX-License-Identifier: MIT
// phx_telemetry_compat.h — pure, host-testable helpers for native macOS telemetry compatibility
// (official Stats.app, Activity Monitor, iStat Menus) exposed by PhxAccel.kext.
//
// No IOKit, no allocation, no locks: these are the schema/format/unit rules that both the kext and
// tests/test_phx_telemetry.cpp compile. Keep every rule here rather than open-coded in nvrm-accel.cpp.
//
// Verified against exelban/stats v3.1.5:
//   * Modules/GPU/reader.swift: reads PerformanceStatistics["In use system memory"] as Int bytes and
//     sysctlbyname("iogpu.wired_limit_mb") as the MiB limit.
//   * Modules/GPU/reader.swift ProcessReader.readClients()/parseClient(): iterates kIOServicePlane
//     children of every IOAccelerator, requires IOUserClientCreator == "pid <pid>, <name>" (prefix
//     "pid ", comma-separated pid > 0) and AppUsage == [[String: Any]] whose dictionaries carry
//     accumulatedGPUTime as NSNumber (uint64 nanoseconds). Times are summed across entries and
//     queues.count is reported separately; one stable entry per client keeps queues == 1.
//   * SMC/smc.swift getValue(): decodes AppleSMC keys by the type the key advertises (sp78/sp96/flt ).

#ifndef PHX_TELEMETRY_COMPAT_H
#define PHX_TELEMETRY_COMPAT_H

#include <stddef.h>
#include <stdint.h>

#include "PhxTelemetry.h"

namespace phx::telemetry {

// ---- property / sysctl names -------------------------------------------------------------------

inline constexpr const char *kInUseSystemMemoryKey = "In use system memory";
inline constexpr const char *kIogpuNodeName = "iogpu";
inline constexpr const char *kIogpuWiredLimitMbKey = "wired_limit_mb";
inline constexpr const char *kIogpuWiredLimitMbSysctl = "iogpu.wired_limit_mb";
inline constexpr const char *kAppUsageKey = "AppUsage";
inline constexpr const char *kAccumulatedGpuTimeKey = "accumulatedGPUTime";
inline constexpr const char *kIOUserClientCreatorKey = "IOUserClientCreator";

// Stats parseClient() expects a non-empty AppUsage array. One aggregated dictionary per client keeps
// queues.count stable at 1 across refreshes (the delta formula divides by elapsed time, not queues).
inline constexpr uint32_t kAppUsageQueuesPerClient = 1u;

// ---- iogpu.wired_limit_mb ----------------------------------------------------------------------

inline constexpr uint32_t kDefaultWiredLimitMb = 4096u;   // 4 GiB Radeon 780M UMA carve-out fallback
inline constexpr uint32_t kMaxWiredLimitMb = 1048576u;    // 1 TiB sanity ceiling

// Derive the iogpu.wired_limit_mb value (MiB) from the PhxBringup VRAM total. 0 (telemetry not up
// yet) falls back to 4096; otherwise round up to whole MiB so used <= limit always holds.
inline uint32_t wiredLimitMbFromVramTotal(uint64_t vramTotalBytes) {
    if (vramTotalBytes == 0ull) {
        return kDefaultWiredLimitMb;
    }
    const uint64_t bytesPerMiB = 1ull << 20;
    if (vramTotalBytes > ~0ull - (bytesPerMiB - 1ull)) {
        return kMaxWiredLimitMb;  // would overflow the round-up below
    }
    uint64_t mib = (vramTotalBytes + bytesPerMiB - 1ull) / bytesPerMiB;
    if (mib == 0ull) {
        mib = 1ull;
    }
    if (mib > kMaxWiredLimitMb) {
        mib = kMaxWiredLimitMb;
    }
    return static_cast<uint32_t>(mib);
}

// "In use system memory" is the active VRAM usage in bytes. On this UMA APU the 4096 MiB ceiling
// reported by iogpu.wired_limit_mb is the VRAM total, so vramUsedBytes / inUseVidMemoryBytes is the
// quantity that keeps used <= limit (GART/host system memory is accounted separately as
// inUseSysMemoryBytes and is not part of the VRAM ceiling).
inline uint64_t inUseSystemMemoryBytes(uint64_t vramUsedBytes) {
    return vramUsedBytes;
}

// Per-PID accumulatedGPUTime must be monotonically non-decreasing for Stats' delta calculation
// ((delta_ns / elapsed_ns) * 100%). If a backing tracker slot is reset or a PID is reused and the
// candidate is lower, hold the previously published value instead of wrapping backwards.
inline uint64_t monotonicAccumulatedGpuNs(uint64_t previousNs, uint64_t candidateNs) {
    return candidateNs >= previousNs ? candidateNs : previousNs;
}

// ---- IOUserClientCreator / AppUsage schema -----------------------------------------------------

// Format exactly "pid <pid>, <name>" (Stats parseClient checks hasPrefix("pid "), splits on the
// first comma, trims whitespace, requires pid > 0). The name is bounded to PHX_TELEMETRY_NAME_LEN-1
// bytes, matching PhxPidTelemetry::procName. Always NUL-terminates when cap > 0.
inline size_t formatUserClientCreator(char *dst, size_t cap, int32_t pid, const char *name) {
    if (!dst || cap == 0) {
        return 0;
    }
    size_t pos = 0;
    auto put = [&](char c) {
        if (pos + 1 < cap) {
            dst[pos] = c;
        }
        pos++;
    };
    put('p');
    put('i');
    put('d');
    put(' ');

    char digits[24];
    size_t nd = 0;
    uint64_t magnitude = 0;
    if (pid < 0) {
        put('-');
        magnitude = static_cast<uint64_t>(-(static_cast<int64_t>(pid)));
    } else {
        magnitude = static_cast<uint64_t>(pid);
    }
    do {
        digits[nd++] = static_cast<char>('0' + (magnitude % 10ull));
        magnitude /= 10ull;
    } while (magnitude != 0ull && nd < sizeof(digits));
    while (nd > 0) {
        put(digits[--nd]);
    }

    put(',');
    put(' ');
    const char *safeName = (name && name[0] != '\0') ? name : "unknown";
    for (size_t i = 0; i + 1 < PHX_TELEMETRY_NAME_LEN && safeName[i] != '\0'; ++i) {
        put(safeName[i]);
    }
    if (pos < cap) {
        dst[pos] = '\0';
    } else {
        dst[cap - 1] = '\0';
    }
    return pos;
}

}  // namespace phx::telemetry

#endif  // PHX_TELEMETRY_COMPAT_H
