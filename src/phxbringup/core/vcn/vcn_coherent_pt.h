// SPDX-License-Identifier: MIT
// vcn_coherent_pt.h — the kernel-owned 4-level page table behind the coherent all-MC arena (MC VA -> frame-buffer PA).
//
// The coherent-MC design fills one kernel VRAM arena through the BAR0 aperture and has the VCN fetch it at
// `fbMcBase + offset`. Stage 8A proved that a packet naming vmid 0 cannot fetch that IB: nothing ever programs
// MMHUB VM_CONTEXT0 on this bring-up. The fix (Stage 8B, Option A) runs the arena under a *programmed* client VMID
// 8..15 whose page table maps the arena's MC-address VA to its real frame-buffer physical address, exactly the way
// the hardware-proven Stage 4D vmid-8 path ran a translated IB. This class builds that table.
//
// Geometry: the walk is the same 4-level walk core/vm/gpuvm.cpp implements (shifts 39, 30, 21, then the leaf at
// 12). A directory entry is `child | kPdeFlags` (VALID | SYSTEM | SNOOPED = 7), matching gpuvm's PDE. A leaf is
// phx::vm::kLocalRw — VALID | EXEC | READ | WRITE, SYSTEM=0, SNOOPED=0, MTYPE=4 — the live kext's VRAM / high-UMA
// PTE (kPteLocalRwFlags). EXEC is mandatory: the command processor fetches the IB through this leaf.
//
// VA is NOT PA on this part. The VCN names the IB and its buffers by MC address (`fbMcBase + offset` = 0x80_0C60_0000
// on the 780M), which is the address the MMHUB walks, but the frame buffer itself lives at `fbPhys + offset`
// (0x78_0C60_0000), so each leaf's address field must be the *physical* page. This mirrors the live VRAM encoder
// (PhxUmaPool.h `encodePagePte`: `(phys & kPtAddrMask) | kPteLocalRwFlags`); mapping VA == PA would point the walk
// at 512 GiB + off, which is not populated.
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
        uint64_t va;      // page aligned; the MC address the VCN names and the MMHUB walks
        uint64_t phys;    // page aligned; the frame-buffer physical address that va maps to
        uint64_t bytes;   // non-zero multiple of 4096; va + bytes and phys + bytes <= 2^48
    };

    CoherentPageTable() {}
    ~CoherentPageTable() { destroy(); }
    CoherentPageTable(const CoherentPageTable &) = delete;
    CoherentPageTable &operator=(const CoherentPageTable &) = delete;

    // Allocates and fills the table so each span maps va -> phys page for page. NO lock held (it allocates memory,
    // which may sleep). Every byte of every span maps `span.phys + (page - span.va)` as the leaf's physical page;
    // every byte outside the spans is left unmapped (a 0 leaf), including the rest of any 2 MiB window a span only
    // partially fills.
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
    Status    walkAlloc(uint64_t va, uint64_t phys);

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
