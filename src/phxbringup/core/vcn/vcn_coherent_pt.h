// SPDX-License-Identifier: MIT
// vcn_coherent_pt.h — the kernel-owned 4-level GPUVM identity page table behind the coherent all-MC arena.
//
// The coherent-MC design fills one kernel VRAM arena through the BAR0 aperture and has the VCN fetch it at
// `fbMcBase + offset`. Stage 8A proved that a packet naming vmid 0 cannot fetch that IB: nothing ever programs
// MMHUB VM_CONTEXT0 on this bring-up. The fix (Stage 8B, Option A) runs the arena under a *programmed* client VMID
// 8..15 whose page table identity-maps the arena (VA == MC), exactly the way the hardware-proven Stage 4D vmid-8
// path ran a translated IB. This class builds that table.
//
// Geometry: the walk is the same 4-level walk core/vm/gpuvm.cpp implements (shifts 39, 30, 21, then the leaf at
// 12). A directory entry is `child | kPdeFlags` (VALID | SYSTEM | SNOOPED = 7), matching gpuvm's PDE. A leaf is
// phx::vm::kLocalRw — VALID | EXEC | READ | WRITE, SYSTEM=0, SNOOPED=0, MTYPE=4 — the live kext's VRAM / high-UMA
// PTE (kPteLocalRwFlags). EXEC is mandatory: the command processor fetches the IB through this leaf.
//
// The table is built once, before any client exists, and never mutates while a VMID points at it: every coherent
// context shares it. Its own pages are ordinary host RAM (PHX_OS_MEM_CONTIG chunks of <= 64 KiB, the size
// backend_iokit's inTaskWithPhysicalMask accepts) and the MMHUB walks them by physical address.
#pragma once

#include "../os_iface.h"
#include "../phx_err.h"

namespace phx {
namespace vcn {

class CoherentPageTable {
public:
    static constexpr uint32_t kPageBytes  = 4096u;
    static constexpr uint32_t kChunkBytes = 64u << 10;                 // one physically contiguous chunk
    static constexpr uint32_t kChunkPages = kChunkBytes / kPageBytes;  // 16 tables per chunk
    static constexpr uint64_t kWinBytes   = 2ull << 20;                // one leaf table covers 2 MiB
    // The table budget. A 2 MiB leaf window is one table, plus at most one table per directory level; the live
    // geometry needs 33 (fence window + 29 arena windows + root + PDB1 + PDB0). 160 tables is > 300 MiB of mapped
    // VA, far past anything the 256 MiB BAR0 aperture can describe.
    static constexpr uint32_t kMaxTables = 160u;
    static constexpr uint32_t kMaxChunks = (kMaxTables + kChunkPages - 1) / kChunkPages;
    static constexpr uint32_t kMaxSpans  = 4u;

    struct Span {
        uint64_t va;      // page aligned; treated as the physical address too (identity map)
        uint64_t bytes;   // non-zero multiple of 4096; va + bytes <= 2^48
    };

    CoherentPageTable() {}
    ~CoherentPageTable() { destroy(); }
    CoherentPageTable(const CoherentPageTable &) = delete;
    CoherentPageTable &operator=(const CoherentPageTable &) = delete;

    // Allocates and fills the identity table over the union of the spans. NO lock held (it allocates memory, which
    // may sleep). Every byte of every span maps VA -> VA with the VRAM leaf policy; every byte outside the spans is
    // left unmapped (a 0 leaf), including the rest of any 2 MiB window a span only partially fills.
    // Ok; BadArgument for an empty/misaligned/overflowing span; NoResources past kMaxTables; NoMemory when a chunk
    // allocation fails (nothing is left allocated on any failure).
    Status build(phx_os_ctx *os, const Span *spans, uint32_t n);

    // Frees every chunk. NO lock held. Safe to call twice and on a never-built table.
    void destroy();

    bool     ready() const { return chunks_ > 0; }
    uint64_t rootPhys() const { return rootPhys_; }
    uint32_t tableCount() const { return tables_; }

    // The entry at `level` for `va`: 0 = PDB2, 1 = PDB1, 2 = PDB0, 3 = the leaf PTE. 0 when the walk stops early
    // (an absent directory or an unmapped leaf). Allocation-free; for tests and diagnostics.
    uint64_t readEntry(uint64_t va, uint32_t level) const;

private:
    uint64_t *tableKva(uint32_t index) const;
    uint64_t  tablePhys(uint32_t index) const;
    uint64_t *tableForPhys(uint64_t phys) const;
    bool      ensureTable(uint32_t index);
    Status    walkAlloc(uint64_t va);

    phx_os_ctx *os_ = nullptr;
    phx_os_mem *chunk_[kMaxChunks] = {};
    uint64_t    chunkPhys_[kMaxChunks] = {};
    uint8_t    *chunkKva_[kMaxChunks] = {};
    uint32_t    chunks_ = 0;
    uint32_t    tables_ = 0;
    uint64_t    rootPhys_ = 0;
};

} // namespace vcn
} // namespace phx
