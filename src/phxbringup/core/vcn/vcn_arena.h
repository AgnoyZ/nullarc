// SPDX-License-Identifier: MIT
// vcn_arena.h — pure geometry for the coherent all-MC arena pool.
//
// The coherent-MC arena is CPU-filled through the BAR0 aperture and fetched by the VCN at `fbMcBase + offset`, so
// the *same* byte offset must be valid in both address spaces: every arena offset has to lie inside the CPU-visible
// BAR0 aperture. The pool starts at the next alignment boundary after the VCN kernel windows and is bounded by what
// is actually left of the aperture (and by the framebuffer carve-out when its size is known). This split out of the
// shell so the host tests can pin the exact live geometry.
//
// Stage 6H root cause: the shell reserved `2 x PHXN_VCN_MAX_MC_ARENA` (2 x 128 MiB) immediately above the windows,
// but the live BAR0 aperture is only 256 MiB and the windows end near 197 MiB. `base + 256 MiB` can never fit, so
// arenaAlloc failed closed on every create and the transport silently fell back to GPUVM. The planner below sizes
// the pool to the aperture instead of assuming 2 x the per-context cap.
//
// Pure C++ (no OS, no IOKit, no STL) so it compiles into the kext and into the host tests unchanged.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace phx {
namespace vcn {

// Keep the pool on a large boundary; the live proven `vcndecode` arena starts at the first MiB after the windows.
constexpr uint64_t kArenaAlign = 2ull << 20;      // 2 MiB
// A pool smaller than this cannot hold even the smallest context (stack+context+fw_shared+fence+ring+one frame),
// so refuse it and fail closed rather than advertise an arena the Device can never satisfy.
constexpr uint64_t kArenaMinPool = 1ull << 20;    // 1 MiB

struct ArenaRegion {
    uint64_t off = 0;     // byte offset of the pool inside the CPU-visible BAR0 aperture
    uint64_t bytes = 0;   // pool length (a whole number of alignment units, <= 2 * maxArenaBytes)
    bool     ok = false;  // false: no usable pool; the caller must fail closed
};

// Plan the coherent-MC arena pool.
//   windowsEnd      first byte after the VCN kernel windows (a BAR0 offset)
//   aperLen         length of the BAR0 (framebuffer) aperture, the CPU-visible window
//   fbSize          whole framebuffer carve-out in bytes (0 = unknown, do not bound by it)
//   maxArenaBytes   per-context cap; the device pool is at most 2 x this
// Returns ok=false for any geometry that cannot hold a useful pool. All arithmetic is overflow-checked.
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

} // namespace vcn
} // namespace phx
