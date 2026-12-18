// SPDX-License-Identifier: MIT
// vcn_coherent_pt.cpp — see vcn_coherent_pt.h. Pure C++17 over os_iface; the PTE policy comes from phx_vm.h so
// these leaves are byte-identical to the ones gpuvm/uma_pool already write on the 780M.
#include "vcn_coherent_pt.h"

#include "../phx_vm.h"

namespace phx {
namespace vcn {

namespace {
constexpr uint64_t kVaMask = (1ull << 48) - 1;

bool rangeOk(uint64_t va, uint64_t bytes) {
    if (!bytes || (va & (CoherentPageTable::kPageBytes - 1)) || (bytes & (CoherentPageTable::kPageBytes - 1)))
        return false;
    return va <= kVaMask && bytes - 1 <= kVaMask - va;
}

// A span's geometry is valid independent of its backing. The backing-specific checks (mem has a valid per-page
// physical address; a contiguous phys is non-zero) run in build(), where the os context is available.
bool spanOk(const CoherentPageTable::Span &s) {
    if (!s.bytes || (s.va & (CoherentPageTable::kPageBytes - 1)) ||
        (s.bytes & (CoherentPageTable::kPageBytes - 1)))
        return false;
    if (s.va > kVaMask || s.bytes - 1 > kVaMask - s.va) return false;       // VA inside 48 bits, no wrap
    if (s.mem) return s.phys == 0;                                          // scatter-gather: phys must be unset
    if (!s.phys || (s.phys & (CoherentPageTable::kPageBytes - 1))) return false;
    return s.phys <= kVaMask && s.bytes - 1 <= kVaMask - s.phys;            // PA inside 48 bits, no wrap
}
} // namespace

uint64_t *CoherentPageTable::tableKva(uint32_t index) const {
    const uint32_t k = index / kChunkPages;
    if (k >= chunks_ || !chunkKva_[k]) return nullptr;
    return reinterpret_cast<uint64_t *>(chunkKva_[k] + static_cast<uint64_t>(index % kChunkPages) * kPageBytes);
}

uint64_t CoherentPageTable::tablePhys(uint32_t index) const {
    const uint32_t k = index / kChunkPages;
    if (k >= chunks_) return 0;
    return chunkPhys_[k] + static_cast<uint64_t>(index % kChunkPages) * kPageBytes;
}

uint64_t *CoherentPageTable::tableForPhys(uint64_t phys) const {
    for (uint32_t k = 0; k < chunks_; k++) {
        if (phys - chunkPhys_[k] < kChunkBytes)
            return reinterpret_cast<uint64_t *>(chunkKva_[k] + (phys - chunkPhys_[k]));
    }
    return nullptr;
}

// Makes tables [0, index] exist. Chunks are allocated in order (a table's chunk is index / kChunkPages), so this
// only ever grows the tail. NO lock held: phx_os_mem_alloc may sleep. A new chunk is zeroed and flushed before it
// can be reached through any directory entry.
bool CoherentPageTable::ensureTable(uint32_t index) {
    const uint32_t need = index / kChunkPages + 1u;
    if (need > kMaxChunks) return false;
    while (chunks_ < need) {
        const uint32_t c = chunks_;
        phx_os_mem *m = nullptr;
        if (phx_os_mem_alloc(os_, PHX_OS_MEM_CONTIG, kChunkBytes, kPageBytes, &m) != 0 || !m) return false;
        struct phx_os_mem_info info;
        if (phx_os_mem_info(os_, m, 0, &info) != 0 || !info.kva) {
            phx_os_mem_free(os_, m);
            return false;
        }
        uint8_t *p = static_cast<uint8_t *>(info.kva);
        for (uint32_t o = 0; o < kChunkBytes; o++) p[o] = 0;
        if (phx_os_cache_maint(os_, PHX_OS_CACHE_FLUSH_LINE, p, kChunkBytes) != 0) {
            phx_os_mem_free(os_, m);
            return false;
        }
        chunk_[c] = m;
        chunkPhys_[c] = info.phys;
        chunkKva_[c] = p;
        chunks_ = c + 1u;
    }
    return true;
}

// Walks to `va`'s leaf. With alloc, an absent directory consumes the next table from the budget; NULL on an
// absent directory when alloc is false, when the budget is empty (NoResources), or when a chunk allocation fails
// (NoMemory). Every new directory entry is flushed before it can be seen by the MMHUB walk.
uint64_t *CoherentPageTable::leafFor(uint64_t va, bool alloc, Status *errOut) {
    if (errOut) *errOut = Status::Ok;
    uint64_t *t = tableKva(0);
    if (!t) {
        if (errOut) *errOut = Status::NoMemory;
        return nullptr;
    }
    for (int shift = phx::vm::kTopShift; shift >= 21; shift -= 9) {
        uint64_t *e = t + ((va >> shift) & 511);
        if (!(*e & 1)) {
            if (!alloc) return nullptr;
            const uint32_t idx = tables_;
            if (idx >= kMaxTables) {
                if (errOut) *errOut = Status::NoResources;
                return nullptr;
            }
            if (!ensureTable(idx)) {
                if (errOut) *errOut = Status::NoMemory;
                return nullptr;
            }
            const uint64_t child = tablePhys(idx);
            if (!child) {
                if (errOut) *errOut = Status::NoMemory;
                return nullptr;
            }
            tables_ = idx + 1u;
            *e = child | phx::vm::kPdeFlags;
            phx_os_cache_maint(os_, PHX_OS_CACHE_FLUSH_LINE, e, sizeof(uint64_t));
        }
        t = tableForPhys(*e & phx::vm::kPtAddrMask);
        if (!t) {
            if (errOut) *errOut = Status::NoMemory;
            return nullptr;
        }
    }
    return t + ((va >> 12) & 511);
}

Status CoherentPageTable::walkAlloc(uint64_t va, uint64_t phys, uint64_t pteFlags) {
    Status err = Status::Ok;
    uint64_t *leaf = leafFor(va, true, &err);
    if (!leaf) return err != Status::Ok ? err : Status::NoMemory;
    *leaf = (phys & phx::vm::kPtAddrMask) | pteFlags;
    return Status::Ok;
}

Status CoherentPageTable::ensureRoot() {
    if (!os_) return Status::BadArgument;
    if (chunks_ > 0 && rootPhys_ != 0) return Status::Ok;
    if (!ensureTable(0)) return Status::NoMemory;
    tables_ = 1;
    rootPhys_ = tablePhys(0);
    return rootPhys_ ? Status::Ok : Status::NoMemory;
}

Status CoherentPageTable::init(phx_os_ctx *os) {
    if (!os) return Status::BadArgument;
    if (ready() && os_ && os_ != os) return Status::Busy;
    destroy();
    os_ = os;
    return ensureRoot();
}

Status CoherentPageTable::mapLocal(uint64_t va, uint64_t phys, uint64_t bytes) {
    if (!os_) return Status::NotReady;
    if (!rangeOk(va, bytes)) return Status::BadArgument;
    if (!phys || (phys & (kPageBytes - 1)) || phys > kVaMask || bytes - 1 > kVaMask - phys) return Status::BadArgument;
    const Status root = ensureRoot();
    if (root != Status::Ok) return root;
    // Refuse a range that already contains a leaf: remaps must unmap first.
    for (uint64_t p = va; p < va + bytes; p += kPageBytes) {
        Status e = Status::Ok;
        uint64_t *leaf = leafFor(p, false, &e);
        if (leaf && *leaf) return Status::BadArgument;
    }
    uint64_t mapped = 0;
    for (uint64_t p = va; p < va + bytes; p += kPageBytes) {
        Status e = Status::Ok;
        uint64_t *leaf = leafFor(p, true, &e);
        if (!leaf) {
            (void)unmap(va, mapped);
            return e != Status::Ok ? e : Status::NoMemory;
        }
        *leaf = ((phys + (p - va)) & phx::vm::kPtAddrMask) | phx::vm::encodeBits(phx::vm::kLocalRw);
        phx_os_cache_maint(os_, PHX_OS_CACHE_FLUSH_LINE, leaf, sizeof(uint64_t));
        mapped += kPageBytes;
    }
    phx::atomic_mfence();
    return Status::Ok;
}

Status CoherentPageTable::mapMem(uint64_t va, const phx_os_mem *mem, uint64_t off, uint64_t bytes) {
    if (!os_) return Status::NotReady;
    if (!mem || !rangeOk(va, bytes)) return Status::BadArgument;
    if ((off & (kPageBytes - 1)) || bytes - 1 > UINT64_MAX - off) return Status::BadArgument;
    struct phx_os_mem_info head;
    if (phx_os_mem_info(os_, mem, 0, &head) != 0 || head.bytes < bytes || off > head.bytes ||
        bytes > head.bytes - off)
        return Status::BadArgument;
    const Status root = ensureRoot();
    if (root != Status::Ok) return root;
    for (uint64_t p = va; p < va + bytes; p += kPageBytes) {
        Status e = Status::Ok;
        uint64_t *leaf = leafFor(p, false, &e);
        if (leaf && *leaf) return Status::BadArgument;
    }
    uint64_t mapped = 0;
    const uint64_t sysFlags = phx::vm::encodeBits(phx::vm::kSysPage);
    for (uint64_t p = va; p < va + bytes; p += kPageBytes) {
        const uint64_t pageOff = off + (p - va);
        struct phx_os_mem_info info;
        if (phx_os_mem_info(os_, mem, pageOff, &info) != 0 || !info.phys ||
            (info.phys & (kPageBytes - 1)) || info.phys > kVaMask) {
            (void)unmap(va, mapped);
            return Status::BadArgument;
        }
        Status e = Status::Ok;
        uint64_t *leaf = leafFor(p, true, &e);
        if (!leaf) {
            (void)unmap(va, mapped);
            return e != Status::Ok ? e : Status::NoMemory;
        }
        *leaf = (info.phys & phx::vm::kPtAddrMask) | sysFlags;
        phx_os_cache_maint(os_, PHX_OS_CACHE_FLUSH_LINE, leaf, sizeof(uint64_t));
        mapped += kPageBytes;
    }
    phx::atomic_mfence();
    return Status::Ok;
}

Status CoherentPageTable::unmap(uint64_t va, uint64_t bytes) {
    if (!rangeOk(va, bytes)) return Status::BadArgument;
    if (chunks_ == 0) return Status::Ok;
    for (uint64_t p = va; p < va + bytes; p += kPageBytes) {
        uint64_t *leaf = leafFor(p, false);
        if (leaf && *leaf) {
            *leaf = 0;
            phx_os_cache_maint(os_, PHX_OS_CACHE_FLUSH_LINE, leaf, sizeof(uint64_t));
        }
    }
    phx::atomic_mfence();
    return Status::Ok;
}

Status CoherentPageTable::build(phx_os_ctx *os, const Span *spans, uint32_t n) {
    destroy();
    if (!os || !spans || n == 0 || n > kMaxSpans) return Status::BadArgument;
    for (uint32_t i = 0; i < n; i++)
        if (!spanOk(spans[i])) return Status::BadArgument;

    os_ = os;
    if (!ensureTable(0)) { destroy(); return Status::NoMemory; }   // the root table
    tables_ = 1;
    rootPhys_ = tablePhys(0);
    if (!rootPhys_) { destroy(); return Status::NoMemory; }

    const uint64_t sysFlags = phx::vm::encodeBits(phx::vm::kSysPage);
    const uint64_t vramFlags = phx::vm::encodeBits(phx::vm::kLocalRw);
    for (uint32_t i = 0; i < n; i++) {
        const Span &s = spans[i];
        if (s.mem) {
            // A system-page span must describe a real allocation of at least `bytes` bytes.
            struct phx_os_mem_info head;
            if (phx_os_mem_info(os_, s.mem, 0, &head) != 0 || head.bytes < s.bytes) {
                destroy();
                return Status::BadArgument;
            }
        }
        const uint64_t end = s.va + s.bytes;
        for (uint64_t p = s.va; p < end; p += kPageBytes) {
            const uint64_t pageOff = p - s.va;
            uint64_t phys = 0;
            uint64_t flags = vramFlags;
            if (s.mem) {
                struct phx_os_mem_info info;
                if (phx_os_mem_info(os_, s.mem, pageOff, &info) != 0 || !info.phys ||
                    (info.phys & (kPageBytes - 1)) || info.phys > kVaMask) {
                    destroy();
                    return Status::BadArgument;
                }
                phys = info.phys;
                flags = sysFlags;
            } else {
                phys = s.phys + pageOff;
            }
            const Status st = walkAlloc(p, phys, flags);
            if (st != Status::Ok) {
                destroy();
                return st;
            }
        }
    }

    // clflush + mfence every PD/PT page after its entries were populated, then one fence for the whole table.
    for (uint32_t i = 0; i < tables_; i++) {
        uint64_t *page = tableKva(i);
        if (!page) {
            destroy();
            return Status::NoMemory;
        }
        if (phx_os_cache_maint(os_, PHX_OS_CACHE_FLUSH_LINE, page, kPageBytes) != 0) {
            destroy();
            return Status::NoMemory;
        }
    }
    phx::atomic_mfence();
    return Status::Ok;
}

void CoherentPageTable::destroy() {
    for (uint32_t k = 0; k < chunks_; k++) {
        if (chunk_[k]) {
            if (os_) phx_os_mem_free(os_, chunk_[k]);
            chunk_[k] = nullptr;
        }
        chunkPhys_[k] = 0;
        chunkKva_[k] = nullptr;
    }
    chunks_ = 0;
    tables_ = 0;
    rootPhys_ = 0;
    os_ = nullptr;
}

uint64_t CoherentPageTable::readEntry(uint64_t va, uint32_t level) const {
    if (!ready() || level > 3) return 0;
    uint64_t tblPhys = rootPhys_;
    for (uint32_t l = 0; l < level; l++) {
        const uint64_t *t = tableForPhys(tblPhys);
        if (!t) return 0;
        const uint64_t e = t[(va >> (phx::vm::kTopShift - 9 * static_cast<int>(l))) & 511];
        if (!(e & 1)) return 0;
        tblPhys = e & phx::vm::kPtAddrMask;
    }
    const uint64_t *t = tableForPhys(tblPhys);
    return t ? t[(va >> (phx::vm::kTopShift - 9 * static_cast<int>(level))) & 511] : 0;
}

} // namespace vcn
} // namespace phx
