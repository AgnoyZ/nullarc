// SPDX-License-Identifier: MIT
// vcn_arena.h — pure geometry for the coherent all-MC arena pool.
//
// Stage 10A moved the coherent arena's backing off the uncached PCIe BAR0 aperture and into cacheable host system
// RAM. The pool is a run of PHX_OS_MEM_SYS_PAGES chunks (16 MiB each, up to 8 = 128 MiB, the per-context cap
// PHXN_VCN_MAX_MC_ARENA). The kernel coherent page table maps each chunk's MC VA (`fbMcBase + offset`) to its host
// physical pages, so the VCN fetches at `fbMcBase + offset` while the CPU fills and reads the *same* cacheable host
// memory directly -- no BAR0 write-combining read storm, no per-call HDP drain.
//
// The MC VA must still lie inside the firmware's framebuffer carve-out (the MC address the VCN names), so the base
// stays 2 MiB-aligned just above the VCN kernel windows and the pool is bounded by the carve-out when its size is
// known. It is NO LONGER bounded by the 256 MiB BAR0 aperture: the backing is host RAM, not the aperture.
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
