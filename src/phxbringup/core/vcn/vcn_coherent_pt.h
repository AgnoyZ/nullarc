// SPDX-License-Identifier: MIT
// vcn_coherent_pt.h — the kernel-owned 4-level page table behind the coherent all-MC arena (MC VA -> backing PA).
//
// The coherent-MC design has the VCN fetch the job at `fbMcBase + offset` under a programmed client VMID 8..15 whose
// page table maps that MC address VA to the real backing physical page. Stage 10A moved the arena backing off the
// uncached PCIe BAR0 aperture and into cacheable host system RAM (PHX_OS_MEM_SYS_PAGES), so a span is now either:
//   * a scatter-gather host-RAM span (`mem != nullptr`): each 4 KiB page is resolved through phx_os_mem_info() and
//     encoded with phx::vm::kSysPage (VALID | SYSTEM | SNOOPED | EXEC | READ | WRITE, MTYPE=4); the physical pages
//     are not necessarily contiguous, which is exactly what wired system pages look like, or
//   * a physically contiguous span (`mem == nullptr`): `phys` is the frame-buffer physical address, encoded with
//     phx::vm::kLocalRw (VALID | EXEC | READ | WRITE, SYSTEM=0, SNOOPED=0, MTYPE=4). The kernel fence page, which
//     stays in VRAM, is mapped this way.
//
// Geometry: the walk is the same 4-level walk core/vm/gpuvm.cpp implements (shifts 39, 30, 21, then the leaf at
// 12). A directory entry is `child | kPdeFlags` (VALID | SYSTEM | SNOOPED = 7), matching gpuvm's PDE. The VA is
// NOT the PA: the VCN names the IB and its buffers by MC address (`fbMcBase + offset` = 0x80_0C60_0000 on the 780M),
// but a system-page leaf must carry the host physical page and a VRAM leaf the frame-buffer physical page.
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
    // The table budget. A 2 MiB leaf window is one table, plus at most one table per directory level. The live
    // Stage 10A coherent geometry needs 68 tables (128 MiB pool + fence). The same immutable root is also the
    // Stage 1 shared VCN GPUVM table; 3072 tables (the GCVM Space budget) cover ~6 GiB of sparse 2 MiB windows
    // across all dynamic BOs. Map calls fail closed with NoResources past this cap.
    static constexpr uint32_t kMaxTables = 3072u;
    static constexpr uint32_t kMaxChunks = (kMaxTables + kChunkPages - 1) / kChunkPages;
    // The shell maps 8 x 16 MiB sys-page chunks + the fence page = 9 spans; keep headroom for the fallback path.
    static constexpr uint32_t kMaxSpans  = 16u;

    // One range the table must map. Exactly one of `mem` / `phys` selects the backing kind:
    //   mem != nullptr : a PHX_OS_MEM_SYS_PAGES allocation of at least `bytes` bytes; page p maps to the host
    //                    physical page phx_os_mem_info(mem, p - va) reports, with kSysPage flags. `phys` must be 0.
    //   mem == nullptr : a physically contiguous range starting at `phys` (page aligned, non-zero), with kLocalRw
    //                    flags (the kernel fence page in VRAM).
    struct Span {
        uint64_t          va    = 0;      // page aligned; the MC address the VCN names and the MMHUB walks
        uint64_t          bytes = 0;      // non-zero multiple of 4096; va + bytes <= 2^48
        const phx_os_mem *mem   = nullptr;  // non-null: scatter-gather host RAM (PHX_OS_MEM_SYS_PAGES)
        uint64_t          phys  = 0;      // mem == null: page aligned contiguous physical base (e.g. fbPhys + off)
    };

    CoherentPageTable() {}
    ~CoherentPageTable() { destroy(); }
    CoherentPageTable(const CoherentPageTable &) = delete;
    CoherentPageTable &operator=(const CoherentPageTable &) = delete;

    // Allocates and fills the table so each span maps va -> its backing page for page. NO lock held (it allocates
    // memory, which may sleep). Every byte of every span maps its resolved physical page; every byte outside the
    // spans is left unmapped (a 0 leaf), including the rest of any 2 MiB window a span only partially fills.
    // Ok; BadArgument for an empty/misaligned/overflowing/ambiguous span or a system-page span whose per-page
    // phx_os_mem_info fails or yields a bad physical page; NoResources past kMaxTables; NoMemory when a chunk
    // allocation fails (nothing is left allocated on any failure).
    Status build(phx_os_ctx *os, const Span *spans, uint32_t n);
    // Create/clear an empty table with just a root (for dynamic-only use; build() with spans is the static form).
    Status init(phx_os_ctx *os);

    // Frees every chunk. NO lock held. Safe to call twice and on a never-built table.
    void destroy();

    bool     ready() const { return chunks_ > 0; }
    uint64_t rootPhys() const { return rootPhys_; }
    uint32_t tableCount() const { return tables_; }

    // The entry at `level` for `va`: 0 = PDB2, 1 = PDB1, 2 = PDB0, 3 = the leaf PTE. 0 when the walk stops early
    // (an absent directory or an unmapped leaf). Allocation-free; for tests and diagnostics.
    uint64_t readEntry(uint64_t va, uint32_t level) const;

    // ---- mutable dynamic mappings on the same shared root (Stage 1 VCN GPUVM BOs) ---------------------------
    // These methods may allocate table chunks (phx_os_mem_alloc, may sleep): callers MUST hold NO phx_os_mutex
    // and serialize table mutations themselves (the shell uses a gate, the Device lock is never held here).
    // Both map forms validate the whole range first: page aligned, non-zero, inside 48 bits, inside the backing
    // allocation, and no existing leaf in the range (a remap must unmap first). Every PTE/PDE line is flushed
    // before returning; on any failure every leaf written by this call is rolled back to 0.
    Status mapLocal(uint64_t va, uint64_t phys, uint64_t bytes);
    Status mapMem(uint64_t va, const phx_os_mem *mem, uint64_t off, uint64_t bytes);
    // Clears every mapped leaf in [va, va+bytes) and flushes each line. Unmapped leaves are skipped.
    Status unmap(uint64_t va, uint64_t bytes);

private:
    uint64_t *tableKva(uint32_t index) const;
    uint64_t  tablePhys(uint32_t index) const;
    uint64_t *tableForPhys(uint64_t phys) const;
    bool      ensureTable(uint32_t index);
    Status    walkAlloc(uint64_t va, uint64_t phys, uint64_t pteFlags);
    Status    ensureRoot();
    uint64_t *leafFor(uint64_t va, bool alloc, Status *errOut = nullptr);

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
