// SPDX-License-Identifier: MIT
// vcn_arena.h — pure geometry for the coherent all-MC arena pool.
//
// Stage 10F: the arena is ONE contiguous physical range, mapped into the kernel coherent page table as a single
// kLocalRw span (SYSTEM=0, SNOOPED=0, MTYPE=4) instead of a run of kSysPage host windows. Two plan sources:
//   * primary: a 128 MiB (else 64 MiB) slice of the high-UMA carve-out (d->uma_), 2 MiB aligned, CPU-accessed
//     through a long-lived PHX_OS_MEM_WB_ALIAS mapping;
//   * fallback: the remaining BAR0 aperture (planArenaRegion), when the UMA pool is off or cannot serve the slice.
// The MC VA still has to lie inside the firmware's framebuffer carve-out (the MC address the VCN names), so the
// BAR0 plan is bounded by both the aperture and the carve-out. The host-RAM planner stays below for the geometry
// tests and for reference.
//
// Pure C++ (no OS, no IOKit, no STL) so it compiles into the kext and into the host tests unchanged.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace phx {
namespace vcn {

// Keep the pool on a large boundary; the live proven `vcndecode` arena starts at the first MiB after the windows.
constexpr uint64_t kArenaAlign = 2ull << 20;      // 2 MiB
// One host-RAM allocation. A SYS_PAGES chunk is wired and mapped page-by-page by the coherent table.
constexpr uint64_t kArenaChunkBytes = 16ull << 20;   // 16 MiB
constexpr uint32_t kMaxArenaChunks = 8;              // 8 x 16 MiB = 128 MiB = PHXN_VCN_MAX_MC_ARENA
// A pool smaller than this cannot hold even the smallest context (stack+context+fw_shared+fence+ring+one frame),
// so refuse it and fail closed rather than advertise an arena the Device can never satisfy.
constexpr uint64_t kArenaMinPool = 1ull << 20;    // 1 MiB

struct ArenaRegion {
    uint64_t off = 0;     // byte offset of the pool inside the framebuffer carve-out (MC VA base = fbMcBase + off)
    uint64_t bytes = 0;   // pool length: a whole number of 16 MiB chunks, <= kMaxArenaChunks * kArenaChunkBytes
    bool     ok = false;  // false: no usable pool; the caller must fail closed
};

// Plan the coherent-MC arena pool inside the CPU-visible BAR0 aperture (the Stage 10F fallback backing).
//   windowsEnd      first byte after the VCN kernel windows (a BAR0 offset)
//   aperLen         length of the BAR0 (framebuffer) aperture, the CPU-visible window
//   fbSize          whole framebuffer carve-out in bytes (0 = unknown, do not bound by it)
//   maxArenaBytes   per-context cap; the device pool is at most 2 x this
// Returns ok=false for any geometry that cannot hold a useful pool. All arithmetic is overflow-checked.
// On the live 780M geometry (aperLen 256 MiB, windowsEnd ~197 MiB) this plans the proven 58 MiB pool at 0x0C600000.
inline ArenaRegion planArenaRegion(uint64_t windowsEnd, uint64_t aperLen, uint64_t fbSize,
                                   uint64_t maxArenaBytes) {
    ArenaRegion r;
    if (windowsEnd == 0 || aperLen == 0 || maxArenaBytes == 0) return r;
    // Round the base up to the pool alignment without wrapping.
    if (windowsEnd > UINT64_MAX - (kArenaAlign - 1ull)) return r;
    const uint64_t base = (windowsEnd + (kArenaAlign - 1ull)) & ~(kArenaAlign - 1ull);
    if (base < windowsEnd || base >= aperLen) return r;

    uint64_t avail = aperLen - base;
    if (fbSize) {
        if (base >= fbSize) return r;                 // the pool would start outside the carve-out
        const uint64_t fbAvail = fbSize - base;
        if (fbAvail < avail) avail = fbAvail;
    }

    if (maxArenaBytes > (UINT64_MAX / 2ull)) return r;   // 2 * maxArenaBytes would overflow
    uint64_t pool = 2ull * maxArenaBytes;                // two contexts' worth, when the aperture allows it
    if (pool > avail) pool = avail;
    pool &= ~(kArenaAlign - 1ull);                       // whole alignment units
    if (pool < kArenaMinPool) return r;

    r.off = base;
    r.bytes = pool;
    r.ok = true;
    return r;
}

// Ordered coherent-arena candidates for initCoherentIdentity(). The kernel tries one backing per entry
// until one succeeds; an empty list means fail closed.
//   * high-UMA requested and admitted: the full 128 MiB high-UMA slice, then a 64 MiB retry for a
//     fragmented/degraded UMA pool, then the hardware-proven BAR0 carve-out;
//   * legacy (debug.phx_vcn_arena_source=0) or UMA unavailable: only the BAR0 carve-out.
// The 128 -> 64 -> 58 MiB order is pure policy so tests can pin the exact fallback chain without
// touching a real UMA pool. UMA candidates carry only the allocation request; the allocator assigns
// off (vramOffset). BAR0 candidates carry the planned geometry from planArenaRegion().
struct CoherentArenaCandidate {
    enum Backing : uint32_t { BackingNone = 0, BackingUma = 1, BackingBar0 = 2 };
    uint32_t backing = BackingNone;
    uint64_t bytes = 0;
    uint64_t off = 0;
};

constexpr uint32_t kMaxCoherentArenaCandidates = 3;

inline uint32_t planCoherentArenaCandidates(bool highUmaRequested, bool umaAvailable,
                                            uint64_t windowsEnd, uint64_t aperLen, uint64_t fbSize,
                                            uint64_t maxArenaBytes,
                                            CoherentArenaCandidate *out, uint32_t maxCandidates) {
    if (!out || maxCandidates == 0 || maxArenaBytes == 0) return 0;
    uint32_t n = 0;
    if (highUmaRequested && umaAvailable) {
        if (maxArenaBytes >= kArenaMinPool && n < maxCandidates)
            out[n++] = CoherentArenaCandidate{CoherentArenaCandidate::BackingUma, maxArenaBytes, 0};
        const uint64_t half = maxArenaBytes / 2ull;
        if (half >= kArenaMinPool && half < maxArenaBytes && n < maxCandidates)
            out[n++] = CoherentArenaCandidate{CoherentArenaCandidate::BackingUma, half, 0};
    }
    const ArenaRegion r = planArenaRegion(windowsEnd, aperLen, fbSize, maxArenaBytes);
    if (r.ok && n < maxCandidates)
        out[n++] = CoherentArenaCandidate{CoherentArenaCandidate::BackingBar0, r.bytes, r.off};
    return n;
}

// Plan the coherent-MC arena pool that lives in host system RAM.
//   windowsEnd      first byte after the VCN kernel windows (a framebuffer-carve-out offset)
//   fbSize          whole framebuffer carve-out in bytes (0 = unknown, do not bound by it)
//   targetPoolBytes desired pool size (the shell asks for PHXN_VCN_MAX_MC_ARENA = 128 MiB)
// Returns ok=false for any geometry that cannot hold a useful pool. All arithmetic is overflow-checked.
inline ArenaRegion planSysArenaRegion(uint64_t windowsEnd, uint64_t fbSize, uint64_t targetPoolBytes) {
    ArenaRegion r;
    if (windowsEnd == 0 || targetPoolBytes == 0) return r;
    // Round the base up to the pool alignment without wrapping.
    if (windowsEnd > UINT64_MAX - (kArenaAlign - 1ull)) return r;
    const uint64_t base = (windowsEnd + (kArenaAlign - 1ull)) & ~(kArenaAlign - 1ull);
    if (base < windowsEnd) return r;

    // The MC VA must stay inside the framebuffer carve-out when its size is known.
    if (fbSize) {
        if (base >= fbSize) return r;                 // the pool would start outside the carve-out
        const uint64_t fbAvail = fbSize - base;
        if (targetPoolBytes > fbAvail) targetPoolBytes = fbAvail;
    }

    const uint64_t maxPool = kArenaChunkBytes * static_cast<uint64_t>(kMaxArenaChunks);
    if (targetPoolBytes > maxPool) targetPoolBytes = maxPool;
    uint64_t pool = targetPoolBytes & ~(kArenaChunkBytes - 1ull);   // whole 16 MiB chunks
    if (pool < kArenaMinPool) return r;

    r.off = base;
    r.bytes = pool;
    r.ok = true;
    return r;
}

} // namespace vcn
} // namespace phx
