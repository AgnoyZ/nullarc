// SPDX-License-Identifier: MIT
// vm/gpuvm.cpp — the 4-level GPUVM page tables, a context's table budget, and the hardware VMID lender.
// A port of the live PhxBringup.cpp's ptTable / ptTablePhys / vmPte / vmMap / vmUnmap / vmMapUma / vmidFree and
// vmBind / hwv[8] onto os_iface, with the three differences phx_vm.h's header names.
//
// Table layout, the live one: table i is page i % 16 of chunk i / 16, table 0 is the root. A PDE is
// child | 7 (VALID | SYSTEM | SNOOPED); gmc_v11 has translate_further off, so there is no BFS/TF.
//
// The walk is ITERATIVE (shifts 39, 30, 21, then the leaf at 12) and never allocates memory: it hands out
// tables the context already reserved (prepare() did that, with no lock held). So the walk cannot block and
// cannot fail for want of memory under gpuLock, and its frame is a few locals whatever the depth.
#include "phx_vm.h"
#include "../mm/wired_budget.h"

namespace phx {
namespace vm {

// Item 268 refusal accounting: a page-table budget refusal (range/table cap, walk out of reserved tables) is
// Refusal::Pt; a chunk allocation/mapping failure inside ensureTables() is Refusal::Alloc (the kernel had no
// memory for the page-table chunk, consistent with BoTable's "kernel allocation" -> Alloc).
namespace {
inline void notePt(mm::WiredBudget *b, const char *why, uint64_t bytes) {
    if (b) b->refused(mm::Refusal::Pt, why, bytes);
}
inline void noteAlloc(mm::WiredBudget *b, const char *why, uint64_t bytes) {
    if (b) b->refused(mm::Refusal::Alloc, why, bytes);
}
} // namespace

// ---- shared-state discipline (RC4) ------------------------------------------------------------------------------
// walk() runs under gpuLock and is the only writer of `used`; prepare()/prepareRange() run with NO lock held
// (phx_os_mem_alloc may sleep) and are the only writers of `reserved` and of the chunk pointers. A reader in
// another thread (spacePrepare, revokeWindow) therefore sees those fields only through __atomic_* with an
// explicit order: publication is acquire/release, value exchange is relaxed. The page-table memory itself stays
// plain, protected by gpuLock as before.

// ---- table lookup: the live ptTable() (a table's physical address -> the kernel's mapping) -----------------------------
// NULL when no chunk of this context holds `phys`: an address the walk treats as "absent" and never dereferences.
static uint64_t *chunkTable(const Space &sp, uint64_t phys) {
    for (uint32_t k = 0; k < kPtChunks; k++) {
        // acquire on the pointer publishes the chunk's phys/kva and its zeroed, flushed contents
        if (!__atomic_load_n(&sp.chunk[k], __ATOMIC_ACQUIRE)) break;   // chunks are allocated in order, never holes
        if (phys - sp.chunkPhys[k] < kPtChunkBytes)
            return reinterpret_cast<uint64_t *>(sp.chunkKva[k] + (phys - sp.chunkPhys[k]));
    }
    return nullptr;
}

// ---- preparation: chunks are allocated HERE, with no lock held, before the walk --------------------------------------
Status Space::prepare(uint32_t pages) {
    if (!os) return Status::NotReady;
    // Worst case each of the `pages` pages needs its own leaf table and three new directories: 4 tables a page.
    // Reserving that is what lets the walk never allocate. (A sparse client touches a fraction of it.)
    const uint64_t want = 1ull + 4ull * pages;
    if (want > kMaxTables) {
        notePt(budget, "page-table budget", static_cast<uint64_t>(pages) * kPageBytes);
        return Status::NoResources;
    }
    if (__atomic_load_n(&reserved, __ATOMIC_ACQUIRE) >= want) return Status::Ok;   // the steady state: one compare
    return ensureTables(static_cast<uint32_t>(want)) ? Status::Ok : Status::NoMemory;
}

Status Space::prepareRange(uint64_t va, uint64_t bytes, uint32_t usedNow) {
    if (!os) return Status::NotReady;
    // Validate the range without forming va + bytes: an aligned high va (or bytes) can wrap uint64_t and pass
    // the old sum check, while the loop below would then spend up to 2^48/2MiB iterations before rejecting.
    if (bytes == 0 || (va & (kPageBytes - 1)) || (bytes & (kPageBytes - 1)) || va >= (1ull << 48) ||
        bytes > (1ull << 48) - va)
        return Status::BadArgument;
    // Count the tables walk() will hand out for this exact range. Table indexes are handed out in increasing
    // order, so reserving this many is what makes the walk allocation-free: the root, each new directory level,
    // and one leaf table per 2 MiB window (a leaf table covers 512 pages).
    uint64_t need = 1;                       // the root
    uint64_t cur = va, end = va + bytes;
    uint32_t lastL2 = ~0u, lastL1 = ~0u;
    while (cur < end) {
        const uint32_t l2 = static_cast<uint32_t>((cur >> 39) & 511);
        const uint32_t l1 = static_cast<uint32_t>((cur >> 30) & 511);
        if (l2 != lastL2) { need++; lastL2 = l2; lastL1 = ~0u; }
        if (l1 != lastL1) { need++; lastL1 = l1; }
        need++;                              // this window's leaf table
        // Stop as soon as the table budget is exceeded: a huge page-aligned range would otherwise walk every
        // 2 MiB window (up to 134M iterations) before the check below rejects it.
        if (need > kMaxTables) { notePt(budget, "page-table budget", bytes); return Status::NoResources; }
        cur = (cur & ~((1ull << 21) - 1)) + (1ull << 21);
    }
    if (need > kMaxTables) { notePt(budget, "page-table budget", bytes); return Status::NoResources; }
    // The walk allocates at `used`, so the reservation must cover the tables already handed out plus this
    // range's own. Item 268: do NOT silently clamp the reservation to kMaxTables here. When usedNow + need exceeds
    // the hard cap, refuse cleanly with NoResources and count Refusal::Pt rather than returning Ok and failing
    // later inside walk() (where the same refusal used to be invisible). The walk stays allocation-free.
    if (usedNow > kMaxTables || need > static_cast<uint64_t>(kMaxTables) - usedNow) {
        notePt(budget, "page-table budget", bytes);
        return Status::NoResources;
    }
    const uint64_t want = static_cast<uint64_t>(usedNow) + need;
    if (__atomic_load_n(&reserved, __ATOMIC_ACQUIRE) >= want) return Status::Ok;
    return ensureTables(static_cast<uint32_t>(want)) ? Status::Ok : Status::NoMemory;
}

uint32_t Space::capacityPages() const {
    const uint32_t r = __atomic_load_n(&reserved, __ATOMIC_ACQUIRE);
    return r < kMaxTables ? (kMaxTables - r) / 4 : 0;
}

// The live ptTablePhys(), for a whole range of tables: allocates, zeroes and flushes the chunks that hold
// tables [0, upto). A chunk already present is kept. NO mutex held: phx_os_mem_alloc may sleep.
bool Space::ensureTables(uint32_t upto) {
    if (upto > kMaxTables) upto = kMaxTables;
    const uint32_t chunksNeeded = (upto + kPtChunkPages - 1) / kPtChunkPages;
    for (uint32_t k = 0; k < chunksNeeded; k++) {
        if (__atomic_load_n(&chunk[k], __ATOMIC_ACQUIRE)) continue;
        phx_os_mem *m = nullptr;
        // inTaskWithPhysicalMask(kernel_task, PhysicallyContiguous, 64 KiB, kPtAddrMask), as the live code
        if (phx_os_mem_alloc(os, PHX_OS_MEM_CONTIG, kPtChunkBytes, kPageBytes, &m) != 0 || !m) {
            noteAlloc(budget, "page-table chunk allocation", kPtChunkBytes);
            return false;
        }
        struct phx_os_mem_info info;
        if (phx_os_mem_info(os, m, 0, &info) != 0 || !info.kva) {
            phx_os_mem_free(os, m);
            noteAlloc(budget, "page-table chunk map", kPtChunkBytes);
            return false;
        }
        uint8_t *p = static_cast<uint8_t *>(info.kva);
        for (uint32_t o = 0; o < kPtChunkBytes; o += 64)
            for (uint32_t q = 0; q < 64; q += 8) reinterpret_cast<uint64_t *>(p + o + q)[0] = 0;
        // Flush the whole chunk in ONE range call (the live loop's effect, and resetTables()' shape). The old
        // per-line loop passed bytes == 0, so the backend executed no clflush at all: the GPU walked a stale,
        // all-zero root and CP stalled on the first INDIRECT_BUFFER (RC1, live 6CDF4F65).
        phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, p, kPtChunkBytes);
        // publish the fully initialised chunk last: a reader that sees the pointer also sees its phys/kva and
        // the zeroed, flushed contents (release); `reserved` publishes the whole batch.
        __atomic_store_n(&chunkPhys[k], info.phys, __ATOMIC_RELAXED);
        __atomic_store_n(&chunkKva[k], p, __ATOMIC_RELAXED);
        __atomic_store_n(&chunk[k], m, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&reserved, upto, __ATOMIC_RELEASE);
    return true;
}

void Space::releaseChunks() {
    for (uint32_t k = 0; k < kPtChunks; k++) {
        phx_os_mem *m = __atomic_load_n(&chunk[k], __ATOMIC_ACQUIRE);
        if (m) {
            phx_os_mem_free(os, m);
            __atomic_store_n(&chunkKva[k], static_cast<uint8_t *>(nullptr), __ATOMIC_RELAXED);
            __atomic_store_n(&chunk[k], static_cast<phx_os_mem *>(nullptr), __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&used, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&reserved, 0u, __ATOMIC_RELEASE);
    rootPhys = 0; hw = 0; busy = false;
    for (uint32_t i = 0; i < kMaxTables / 32; i++) leafBitmap_[i] = 0;
}

uint64_t *Space::tableKva(uint32_t index) const {
    if (index >= __atomic_load_n(&reserved, __ATOMIC_ACQUIRE) || index / kPtChunkPages >= kPtChunks) return nullptr;
    const uint32_t k = index / kPtChunkPages;
    uint8_t *p = __atomic_load_n(&chunkKva[k], __ATOMIC_ACQUIRE);
    if (!p) return nullptr;
    return reinterpret_cast<uint64_t *>(p + static_cast<uint64_t>(index % kPtChunkPages) * kPageBytes);
}

uint64_t Space::tablePhys(uint32_t index) const {
    if (index >= __atomic_load_n(&reserved, __ATOMIC_ACQUIRE) || index / kPtChunkPages >= kPtChunks) return 0;
    const uint32_t k = index / kPtChunkPages;
    const uint64_t phys = __atomic_load_n(&chunkPhys[k], __ATOMIC_ACQUIRE);
    if (!phys) return 0;
    return phys + static_cast<uint64_t>(index % kPtChunkPages) * kPageBytes;
}

// ---- the walk -----------------------------------------------------------------------------------------------------
// The address of the leaf PTE for `va`. With alloc, an absent directory is taken from the reserved budget.
// NULL when the walk meets an absent directory it may not fill, or when the budget is empty.
// Iterative: three directory levels, then the leaf table. No recursion (blueprint §4.1).
uint64_t *Space::walk(uint64_t va, bool alloc) {
    uint32_t usedNow = __atomic_load_n(&used, __ATOMIC_ACQUIRE);
    if (usedNow == 0) return nullptr;
    uint64_t tbl = rootPhys;
    for (int shift = kTopShift; shift >= 21; shift -= 9) {
        uint64_t *t = chunkTable(*this, tbl);
        if (!t) return nullptr;
        uint64_t *e = t + ((va >> shift) & 511);
        if (!(*e & 1)) {
            // out of tables: prepare() was not called for this (or a concurrent walk consumed the reservation)
            if (!alloc || usedNow >= __atomic_load_n(&reserved, __ATOMIC_ACQUIRE)) return nullptr;
            const uint64_t child = tablePhys(usedNow);
            if (!child) return nullptr;
            __atomic_store_n(&used, usedNow + 1, __ATOMIC_RELEASE);
            usedNow++;
            *e = child | kPdeFlags;
            phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, e, sizeof(uint64_t));
        }
        tbl = *e & kPtAddrMask;
    }
    uint64_t *t = chunkTable(*this, tbl);
    if (!t) return nullptr;
    markLeaf(tbl);   // this table holds leaf PTEs (revokePhys clears leaves, never a PDE)
    return t + ((va >> 12) & 511);
}

void Space::markLeaf(uint64_t tblPhys) {
    // The table's index from its physical address. As in chunkTable(), acquire on chunk[k] publishes the
    // chunk's phys mapping; reading chunk[k]/chunkPhys[k] plainly here would race prepareRange's publish.
    for (uint32_t k = 0; k < kPtChunks; k++) {
        if (!__atomic_load_n(&chunk[k], __ATOMIC_ACQUIRE)) break;
        const uint64_t cphys = __atomic_load_n(&chunkPhys[k], __ATOMIC_RELAXED);
        if (tblPhys - cphys < kPtChunkBytes) {
            const uint32_t idx = k * kPtChunkPages + static_cast<uint32_t>(tblPhys - cphys) / kPageBytes;
            if (idx < kMaxTables) leafBitmap_[idx / 32] |= 1u << (idx % 32);
            return;
        }
    }
}

// ---- mapping ------------------------------------------------------------------------------------------------------
static bool rangeOk(uint64_t va, uint64_t bytes) {
    if (!bytes || (bytes & (kPageBytes - 1)) || (va & (kPageBytes - 1))) return false;
    return va <= kVaMask && bytes - 1 <= kVaMask - va;   // page aligned, non-empty, inside 48 bits, no wrap
}

Status Space::mapEncoded(uint64_t va, uint64_t off, uint64_t bytes, EncodePage encodePage, void *ctx) {
    if (!encodePage) return Status::BadArgument;
    if (!busy) return Status::NotReady;
    if (!rangeOk(va, bytes)) return Status::BadArgument;
    Status r = Status::Ok;
    for (uint64_t p = 0; p < bytes; p += kPageBytes) {
        const uint64_t leaf = encodePage(ctx, off + p);
        if (!leaf) { r = Status::Faulted; break; }
        uint64_t *pte = walk(va + p, true);
        // NULL only when the reserved tables ran out: the walk itself never allocates, so this is the caller's
        // prepare() having been too small (NoResources), never a memory failure at this point.
        if (!pte) {
            notePt(budget, "page tables", bytes);
            r = Status::NoResources;
            break;
        }
        *pte = leaf;
        phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, pte, sizeof(uint64_t));
    }
    // Rollback over the WHOLE requested range: a leaf can never survive a failed map. The rollback walk
    // allocates nothing, so it cannot fail.
    if (r != Status::Ok) unmap(va, bytes);
    return r;
}

// The encoder for system pages: the physical page of `mem` at `off`, with the caller's policy.
struct SysEncoder { const phx_os_mem *mem; phx_os_ctx *os; PteFlags flags; };
static uint64_t encodeSysPage(void *ctx, uint64_t off) {
    SysEncoder *s = static_cast<SysEncoder *>(ctx);
    struct phx_os_mem_info info;
    if (phx_os_mem_info(s->os, s->mem, off, &info) != 0) return 0;
    return encode(info.phys, s->flags);
}

Status Space::mapPages(uint64_t va, const phx_os_mem *mem, uint64_t off, uint64_t bytes, const PteFlags &flags) {
    if (!mem) return Status::BadArgument;
    // mapEncoded validates va and bytes; mapPages owns the BO-side offset contract: page aligned and
    // off + bytes must not wrap uint64_t (otherwise the encoder would receive a wrapped small offset and
    // silently map the wrong physical page).
    if (!bytes || (bytes & (kPageBytes - 1)) || (off & (kPageBytes - 1)) || off > ~0ull - (bytes - 1))
        return Status::BadArgument;
    SysEncoder enc{mem, os, flags};
    return mapEncoded(va, off, bytes, encodeSysPage, &enc);
}

Status Space::mapPagesBatched(uint64_t va, const phx_os_mem *mem, uint64_t off, uint64_t bytes, const PteFlags &flags) {
    if (!mem || !bytes || (bytes & (kPageBytes - 1)) || (off & (kPageBytes - 1)) || off > ~0ull - (bytes - 1)) return Status::BadArgument;
    SysEncoder enc{mem, os, flags};
    return mapEncodedBatched(va, off, bytes, encodeSysPage, &enc);
}

Status Space::mapEncodedBatched(uint64_t va, uint64_t off, uint64_t bytes, EncodePage encodePage, void *ctx) {
    if (!encodePage || !busy || !rangeOk(va, bytes)) return !encodePage || !rangeOk(va, bytes) ? Status::BadArgument : Status::NotReady;
    uint64_t *runStart = nullptr, *runEnd = nullptr;
    auto flushRun = [&]() {
        if (runStart && runEnd > runStart) phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, runStart,
            static_cast<uint64_t>(runEnd - runStart) * sizeof(uint64_t));
        runStart = runEnd = nullptr;
    };
    Status r = Status::Ok;
    for (uint64_t p = 0; p < bytes; p += kPageBytes) {
        const uint64_t leaf = encodePage(ctx, off + p);
        if (!leaf) { r = Status::Faulted; break; }
        uint64_t *pte = walk(va + p, true);
        if (!pte) { notePt(budget, "page tables", bytes); r = Status::NoResources; break; }
        *pte = leaf;
        if (runStart && pte == runEnd && (reinterpret_cast<uintptr_t>(pte) >> 12) == (reinterpret_cast<uintptr_t>(runStart) >> 12)) runEnd = pte + 1;
        else { flushRun(); runStart = pte; runEnd = pte + 1; }
    }
    flushRun();
    if (r != Status::Ok) unmapBatched(va, bytes);
    return r;
}

Status Space::unmap(uint64_t va, uint64_t bytes) {
    if (!rangeOk(va, bytes)) return Status::BadArgument;
    for (uint64_t p = 0; p < bytes; p += kPageBytes) {
        uint64_t *pte = walk(va + p, false);
        if (pte && *pte) {
            *pte = 0;
            phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, pte, sizeof(uint64_t));
        }
    }
    return Status::Ok;
}

Status Space::unmapBatched(uint64_t va, uint64_t bytes) {
    if (!rangeOk(va, bytes)) return Status::BadArgument;
    uint64_t *runStart = nullptr, *runEnd = nullptr;
    auto flushRun = [&]() {
        if (runStart && runEnd > runStart)
            phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, runStart,
                               static_cast<uint64_t>(runEnd - runStart) * sizeof(uint64_t));
        runStart = runEnd = nullptr;
    };
    for (uint64_t p = 0; p < bytes; p += kPageBytes) {
        uint64_t *pte = walk(va + p, false);
        if (!pte || !*pte) { flushRun(); continue; }
        *pte = 0;
        if (runStart && pte == runEnd && (reinterpret_cast<uintptr_t>(pte) >> 12) == (reinterpret_cast<uintptr_t>(runStart) >> 12)) runEnd = pte + 1;
        else { flushRun(); runStart = pte; runEnd = pte + 1; }
    }
    flushRun();
    return Status::Ok;
}

Status Space::applyBatchInternal(const BatchOp *ops, uint32_t count, uint32_t *appliedOut, bool *mutated) {
    if (appliedOut) *appliedOut = 0;
    if (mutated) *mutated = false;
    if (!ops || !count || !busy) return !ops || !count ? Status::BadArgument : Status::NotReady;
    if (!busy) return Status::NotReady;
    for (uint32_t i = 0; i < count; i++) {
        if (!rangeOk(ops[i].va, ops[i].bytes)) return Status::BadArgument;
        if (ops[i].kind == BatchOp::Kind::MapSys && (!ops[i].mem || (ops[i].off & (kPageBytes - 1)) || ops[i].off > ~0ull - (ops[i].bytes - 1))) return Status::BadArgument;
        if (ops[i].kind == BatchOp::Kind::MapEncoded && !ops[i].encodePage) return Status::BadArgument;
        if (ops[i].kind != BatchOp::Kind::MapSys && ops[i].kind != BatchOp::Kind::MapEncoded && ops[i].kind != BatchOp::Kind::Unmap) return Status::BadArgument;
        for (uint32_t j = 0; j < i; j++)
            if (ops[i].va < ops[j].va + ops[j].bytes && ops[j].va < ops[i].va + ops[i].bytes) return Status::BadArgument;
        if (!rangeOk(ops[i].va, ops[i].bytes)) return Status::BadArgument;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (mutated) *mutated = true;
        Status r = Status::BadArgument;
        if (ops[i].kind == BatchOp::Kind::MapSys) r = mapPagesBatched(ops[i].va, ops[i].mem, ops[i].off, ops[i].bytes, ops[i].flags);
        else if (ops[i].kind == BatchOp::Kind::MapEncoded) r = mapEncodedBatched(ops[i].va, ops[i].off, ops[i].bytes, ops[i].encodePage, ops[i].ctx);
        else if (ops[i].kind == BatchOp::Kind::Unmap) r = unmapBatched(ops[i].va, ops[i].bytes);
        if (r != Status::Ok) {
            for (uint32_t j = 0; j < i; j++) if (ops[j].kind != BatchOp::Kind::Unmap) unmapBatched(ops[j].va, ops[j].bytes);
            return r;
        }
    }
    if (appliedOut) *appliedOut = count;
    return Status::Ok;
}

Status Space::applyBatch(const BatchOp *ops, uint32_t count, uint32_t *appliedOut) {
    bool mutated = false;
    return applyBatchInternal(ops, count, appliedOut, &mutated);
}

Status Space::applyBatchAndFlush(const BatchOp *ops, uint32_t count, uint32_t *appliedOut) {
    bool mutated = false;
    const Status r = applyBatchInternal(ops, count, appliedOut, &mutated);
    if (hw && mutated) { const Status f = tlbFlush(os, hw); if (r == Status::Ok && f != Status::Ok) return f; }
    return r;
}

uint64_t Space::readPte(uint64_t va) const {
    if (__atomic_load_n(&used, __ATOMIC_ACQUIRE) == 0) return 0;
    uint64_t tbl = rootPhys;
    for (int shift = kTopShift; shift >= 21; shift -= 9) {
        uint64_t *t = chunkTable(*this, tbl);
        if (!t) return 0;
        const uint64_t e = t[(va >> shift) & 511];
        if (!(e & 1)) return 0;
        tbl = e & kPtAddrMask;
    }
    uint64_t *t = chunkTable(*this, tbl);
    return t ? t[(va >> 12) & 511] : 0;
}

// Fail-closed (S4): clear every LEAF whose page lies in [physLo, physHi). Only tables recorded as leaves are
// scanned, so a directory's PDE (child | 7) can never be mistaken for a mapping into the range.
uint32_t Space::revokePhys(uint64_t physLo, uint64_t physHi) {
    if (physLo >= physHi) return 0;
    uint32_t n = 0;
    const uint32_t usedNow = __atomic_load_n(&used, __ATOMIC_ACQUIRE);
    for (uint32_t idx = 0; idx < usedNow && idx < kMaxTables; idx++) {
        if (!(leafBitmap_[idx / 32] & (1u << (idx % 32)))) continue;   // a directory (or the root): not a leaf
        uint64_t *t = tableKva(idx);
        if (!t) continue;
        for (uint32_t e = 0; e < 512; e++) {
            const uint64_t pte = t[e];
            const uint64_t pa = pte & kPtAddrMask;
            if ((pte & 1) && pa >= physLo && pa < physHi) {
                t[e] = 0;
                phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, &t[e], sizeof(uint64_t));
                n++;
            }
        }
    }
    return n;
}

// vmidFree's zeroing: the tables this context used go back to zero and it is no longer lent. The chunks are
// KEPT (the live kext keeps them in VmCtx::chunk[] too): a reused context then needs no allocation. The hardware
// VMID must have been released first (VmidLender::release), so nothing can be walking these tables.
void Space::resetTables() {
    const uint32_t usedNow = __atomic_load_n(&used, __ATOMIC_ACQUIRE);
    for (uint32_t k = 0; k < kPtChunks && k * kPtChunkPages < usedNow; k++) {
        uint8_t *p = __atomic_load_n(&chunkKva[k], __ATOMIC_ACQUIRE);
        if (!p) break;
        const uint32_t n = usedNow - k * kPtChunkPages < kPtChunkPages ? usedNow - k * kPtChunkPages : kPtChunkPages;
        for (uint32_t o = 0; o < n * kPageBytes; o += 64)
            for (uint32_t q = 0; q < 64; q += 8) reinterpret_cast<uint64_t *>(p + o + q)[0] = 0;
        phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, p, static_cast<uint64_t>(n) * kPageBytes);
    }
    for (uint32_t i = 0; i < kMaxTables / 32; i++) leafBitmap_[i] = 0;
    __atomic_store_n(&reserved, 1u, __ATOMIC_RELEASE);   // a reused context reserves again in acquire()
    __atomic_store_n(&used, 1u, __ATOMIC_RELEASE);
    busy = false;
    hw = 0;
}

// A context is lent: it reserves room for `pages` (the walk will never allocate) and starts from an empty root.
// NO mutex held (prepare may sleep).
Status Space::acquire(phx_os_ctx *ctx, uint32_t pages) {
    if (!ctx) return Status::BadArgument;
    if (busy) return Status::Busy;
    if (!os) os = ctx;
    if (!ensureTables(1)) return Status::NoMemory;          // the root chunk (kept across reuses: no-op then)
    rootPhys = __atomic_load_n(&chunkPhys[0], __ATOMIC_ACQUIRE);
    busy = true;
    hw = 0;
    __atomic_store_n(&used, 1u, __ATOMIC_RELEASE);
    const Status r = prepare(pages);
    if (r != Status::Ok) { busy = false; __atomic_store_n(&used, 0u, __ATOMIC_RELEASE); return r; }
    return Status::Ok;
}

Status Space::init(phx_os_ctx *ctx) {
    if (!ctx) return Status::BadArgument;
    if (os != ctx) { releaseChunks(); os = ctx; }
    return Status::Ok;
}

// ---- the hardware VMID lender (= vmBind / hwv[8]) --------------------------------------------------------------
void VmidLender::init(phx_os_ctx *ctx, Space *sp, Retire *r) {
    os = ctx; spaces = sp; retire = r; tick = 0;
    for (uint32_t i = 0; i < kNumHwVmids; i++) hw[i] = Hw{};
}

uint32_t VmidLender::vmidOf(uint32_t ctx) const {
    if (!spaces || ctx == 0 || ctx > kMaxCtx) return 0;
    return spaces[ctx - 1].hw;
}

Status VmidLender::rebind(uint32_t ctx, uint32_t slot) {
    const uint32_t vmid = kFirstHwVmid + slot;
    Hw &h = hw[slot];
    if (h.ctx) spaces[h.ctx - 1].hw = 0;
    h.ctx = ctx; h.lastSeq = 0;
    const Status r = vmidProgram(os, vmid, spaces[ctx - 1].rootPhys);
    if (r != Status::Ok) { h.ctx = 0; return r; }   // nothing is bound: the caller sees Timeout, never a half-bind
    spaces[ctx - 1].hw = vmid;
    return Status::Ok;
}

uint32_t VmidLender::bind(uint32_t ctx, uint64_t deadlineNs, Status *status) {
    if (status) *status = Status::Ok;
    if (!spaces || !os || ctx == 0 || ctx > kMaxCtx || !spaces[ctx - 1].busy) {
        if (status) *status = Status::BadArgument;
        return 0;
    }
    Space &c = spaces[ctx - 1];
    const uint64_t now = ++tick;
    if (c.hw) { hw[c.hw - kFirstHwVmid].lastUse = now; return c.hw; }
    int pick = -1;
    for (uint32_t spin = 0; pick < 0; spin++) {
        const uint64_t done = retire ? retire->gpuRetired() : ~0ull;
        uint64_t oldest = ~0ull;
        for (uint32_t i = 0; i < kNumHwVmids; i++) {
            if (!hw[i].ctx) { pick = static_cast<int>(i); break; }
            if (hw[i].lastSeq <= done && hw[i].lastUse < oldest) { oldest = hw[i].lastUse; pick = static_cast<int>(i); }
        }
        if (pick >= 0) break;
        // the live loop's budget (40001 spins x 50 us ~ 2 s), and a deadline the caller may shorten
        if (spin > 40000 || (deadlineNs && phx_os_time_ns(os) >= deadlineNs)) {
            if (status) *status = Status::Timeout;
            return 0;
        }
        phx_os_delay_us(os, 50);   // under the under-lock cap: legal while gpuLock is held
    }
    if (rebind(ctx, static_cast<uint32_t>(pick)) != Status::Ok) {
        if (status) *status = Status::Timeout;
        return 0;
    }
    hw[pick].lastUse = now;
    return kFirstHwVmid + static_cast<uint32_t>(pick);
}

void VmidLender::noteSeq(uint32_t vmid, uint64_t seq) {
    if (valid(vmid)) hw[vmid - kFirstHwVmid].lastSeq = seq;
}

void VmidLender::release(uint32_t ctx) {
    if (!spaces || ctx == 0 || ctx > kMaxCtx) return;
    Space &c = spaces[ctx - 1];
    if (c.hw) { hw[c.hw - kFirstHwVmid] = Hw{}; c.hw = 0; }
}

} // namespace phx::vm
} // namespace phx
