// SPDX-License-Identifier: MIT
// bo_table.cpp — the BO table (blueprint §2.1.2): the live IOAccelPhxNativeClient's bos[]/maps[] and its
// doBoCreate / doBoFree / doBoImportHost / doGemVa / ibCovered, decision for decision, on os_iface.
//
// Two things are deliberately different from the pinned kext, both invisible to userspace (ABI 1.12 is unchanged):
//   * the free-slot search is O(1): a 64-word bitmap and __builtin_ctzll yield the LOWEST free slot, which is
//     exactly the index the live `while (h < PHXN_MAX_BOS && bos[h].md) h++` loop produced, so userspace sees the
//     same handle sequence (tests/core/test_pinned_parity.cpp checks 10^4 random operations for 100% identity);
//   * every Bo carries a generation (BoHandle {slot, gen}); kernel-side holders of a handle resolve to nothing
//     once the slot was released, instead of to whatever the slot now holds (the "BO handle 308 twice" class).
//
// Locking: lock_ (rank Client) is the live client lock. The GPU and UMA services are called under it exactly as
// the live code called owner->; they take their own locks in the DAG's order. No blocking os call under lock_:
// memory is allocated before the table is locked, freed after it is unlocked (the dance doBoFree() did by hand).
#include "phx_mm.h"
#include "../PhxSecurityLimits.h"
#include "mm/wired_budget.h"
#include "mm/uma_pool.h"

// free() defers to the zombie ring and reaps through it: both live in bo_fence_retire.cpp (bool BoTable::deferZombie,
// void BoTable::reapLocked / reap / reapRetired / closeAll).

namespace phx {
namespace mm {

namespace {
constexpr uint32_t kWords = kMaxBos / 64;
constexpr uint64_t kVaMask = (1ull << 48) - 1;
inline bool vaCanonical(uint64_t va) {
    // the live vaCanonical(): bits 63..47 all equal bit 47
    const uint64_t top = va >> 47;
    return top == 0 || top == 0x1FFFF;
}
inline void zeroBytes(volatile uint8_t *p, uint64_t n) { for (uint64_t i = 0; i < n; i++) p[i] = 0; }   // bzero
inline uint64_t min64(uint64_t a, uint64_t b) { return a < b ? a : b; }
} // namespace

BoTable::BoTable() : freeCount_(kMaxBos - 1), liveBos_(0), liveMaps_(0), nZombies_(0) {
    for (uint32_t i = 0; i < kWords; i++) used_[i] = 0;
    for (uint32_t i = 0; i < kMaxBos; i++) gen_[i] = 0;
    used_[0] = 1;   // slot 0 is never handed out: handle 0 is the userspace "no handle", the live table starts at 1
}

Status BoTable::init(phx_os_ctx *os, uint64_t ownerId, WiredBudget *budget, UmaPool *uma, GpuMapper *gpu, uint32_t vmid,
                     const Budgets &budgets, BoCounters *counters, SurfaceShare *share) {
    os_ = os; ownerId_ = ownerId; budget_ = budget; uma_ = uma; gpu_ = gpu; vmid_ = vmid; budgets_ = budgets;
    counters_ = counters; share_ = share;
    lock_ = phx_os_mutex_alloc(os, "phx_client", PHX_OS_RANK_CLIENT);
    return lock_ ? Status::Ok : Status::NoMemory;
}

void BoTable::destroy() {
    if (lock_) { phx_os_mutex_free(lock_); lock_ = nullptr; }
}

// ---- the O(1) lowest-free slot --------------------------------------------------------------------------
uint32_t BoTable::takeFreeSlotLocked() {
    for (uint32_t w = 0; w < kWords; w++) {
        const uint64_t free = ~used_[w];
        if (!free) continue;
        const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(free));
        used_[w] |= 1ull << bit;
        freeCount_--;
        return w * 64 + bit;
    }
    return kMaxBos;
}
void BoTable::putFreeSlotLocked(uint32_t slot) {
    if (slot >= kMaxBos) return;
    used_[slot / 64] &= ~(1ull << (slot % 64));
    freeCount_++;
    gen_[slot] = (gen_[slot] + 1) & ((1u << kGenBits) - 1u);   // the next Bo in this slot is a different Bo
}

const Bo *BoTable::lookupUserspace(uint32_t userspaceHandle) const {
    if (userspaceHandle == 0 || userspaceHandle >= kMaxBos) return nullptr;
    return bos_[userspaceHandle].live() ? &bos_[userspaceHandle] : nullptr;
}

Bo *BoTable::lookup(BoHandle h) {
    if (h.slot() >= kMaxBos || !bos_[h.slot()].live()) return nullptr;
    return bos_[h.slot()].gen == h.gen() ? &bos_[h.slot()] : nullptr;
}
// The userspace handle is slot + 1 (the table indexes by slot, which is what the live code did with h).
Bo *BoTable::lookupUserspace(uint32_t userspaceHandle) {
    if (userspaceHandle == 0 || userspaceHandle >= kMaxBos) return nullptr;
    return bos_[userspaceHandle].live() ? &bos_[userspaceHandle] : nullptr;
}

// ---- create ---------------------------------------------------------------------------------------------
Status BoTable::create(const BoCreateIn &in, BoHandle *out, uint64_t *outSize, uint32_t *outDomain, uint32_t *outBits) {
    uint64_t size = in.boSize;
    if (size == 0) return Status::BadArgument;
    // (size + 4095) & ~4095 wrapped to 0 for a near-UINT64_MAX request, which then reached the allocator and the
    // quota as a zero-byte BO. roundUpPage rejects zero and any rounding that would wrap.
    if (!phx::roundUpPage(size, &size)) return Status::BadArgument;
    uint64_t align = in.alignment;
    if (align && ((align & (align - 1)) || align > (2ull << 20))) return Status::BadArgument;
    if (align < 4096) align = 4096;
    const uint64_t d = in.domains, f = in.domainFlags;
    if (d == 0 || (d & ~(kDomainGtt | kDomainVram))) return Status::Unsupported;
    if (f & (kCreateEncrypted | kCreateCpMqdGfx9 | kCreatePreemptible)) return Status::Unsupported;
    const bool wantsHiUma = (d & kDomainVram) && (f & kCreateNoCpuAccess) && !(f & kCreateCpuAccessRequired);

    lock();
    reapLocked(false);   // what the GPU has retired comes back before a slot is looked for (#18)

    // The live code takes the lowest free slot here and keeps it on every refusal below; so does this.
    const uint32_t h = takeFreeSlotLocked();
    if (h >= kMaxBos) {
        if (budget_) budget_->refused(Refusal::Handles, "BO handle", size);
        unlock();
        logRefusal("handles", size, d, f);
        return Status::NoResources;
    }

    if (wantsHiUma && uma_) {
        // umaAlloc takes umaLock and zeroes through a WC window (a blocking alloc): NO lock held, as live.
        unlock();
        phx::uma::HighUmaAllocator::Allocation a{};
        const Status r = uma_->alloc(ownerId_, size, align, &a);
        lock();
        if (r != Status::Ok && reclaimIdleLocked(size, nullptr) > 0) {
            unlock();
            a = phx::uma::HighUmaAllocator::Allocation{};
            const Status retry = uma_->alloc(ownerId_, size, align, &a);
            lock();
            if (retry == Status::Ok) {
                Bo &b = bos_[h]; b = Bo{}; b.backing = Backing::Uma; b.gen = gen_[h]; b.size = a.bytes; b.domain = 4;
                b.bits = kPlacedHiPool | kPlacedZeroed; b.uma.ownerId = ownerId_; b.uma.serial = a.serial;
                b.uma.offset = a.vramOffset; b.uma.slot = a.slot; b.lastUseTick = ++useTick_; liveBos_++; umaUsed_ += a.bytes;
                accountMemory(b, true); *out = makeHandle(h, b.gen); *outSize = a.bytes; *outDomain = 4; *outBits = b.bits;
                unlock(); return Status::Ok;
            }
        }
        if (r == Status::Ok) {
            Bo &b = bos_[h];
            b = Bo{};
            b.backing = Backing::Uma; b.gen = gen_[h]; b.size = a.bytes; b.domain = 4;
            b.bits = kPlacedHiPool | kPlacedZeroed;
            b.uma.ownerId = ownerId_; b.uma.serial = a.serial; b.uma.offset = a.vramOffset; b.uma.slot = a.slot;
            b.lastUseTick = ++useTick_;
            liveBos_++;
            umaUsed_ += a.bytes;
            accountMemory(b, true);
            *out = makeHandle(h, b.gen); *outSize = a.bytes; *outDomain = 4; *outBits = b.bits;
            unlock();
            return Status::Ok;
        }
    }

    uint32_t domain, bits;
    uint64_t *pool;
    uint64_t poolCap;                 // the cap the chosen pool is settled against after the allocation
    uint64_t effectiveGttCap = budgets_.gttCap;
    if (d & kDomainVram) {
        if (phx::quotaAllows(visUsed_, size, budgets_.visTotal)) {
            domain = 4; bits = kPlacedCpuMappable | kPlacedZeroed; pool = &visUsed_; poolCap = budgets_.visTotal;
        } else if (wantsHiUma && phx::quotaAllows(hiUsed_, size, budgets_.hiTotal)) {
            domain = 4; bits = kPlacedHiPool | kPlacedZeroed; pool = &hiUsed_; poolCap = budgets_.hiTotal;
        } else if (!wantsHiUma && !(f & kCreateCpuAccessRequired) && budgets_.vramOverflowToHiUma && uma_) {
            // Item 265 P2: device-local VRAM that does not require CPU access overflows the visible + wired high
            // pools -> try the verified high-UMA carve-out (a UMA Bo has no CPU map, which is exactly the
            // contract of a request that did not set CPU_ACCESS_REQUIRED). The lock is dropped for umaAlloc, the
            // same dance as the wantsHiUma path above; the slot stays reserved.
            unlock();
            phx::uma::HighUmaAllocator::Allocation a{};
            const Status ur = uma_->alloc(ownerId_, size, align, &a);
            lock();
            if (ur == Status::Ok) {
                Bo &b = bos_[h];
                b = Bo{};
                b.backing = Backing::Uma; b.gen = gen_[h]; b.size = a.bytes; b.domain = 4;
                b.bits = kPlacedHiPool | kPlacedZeroed;
                b.uma.ownerId = ownerId_; b.uma.serial = a.serial; b.uma.offset = a.vramOffset; b.uma.slot = a.slot;
                b.lastUseTick = ++useTick_;
                liveBos_++;
                umaUsed_ += a.bytes;
                accountMemory(b, true);
                *out = makeHandle(h, b.gen); *outSize = a.bytes; *outDomain = 4; *outBits = b.bits;
                unlock();
                return Status::Ok;
            }
            if (reclaimIdleLocked(size, nullptr) > 0) {
                unlock();
                phx::uma::HighUmaAllocator::Allocation retryAlloc{};
                const Status retry = uma_->alloc(ownerId_, size, align, &retryAlloc);
                lock();
                if (retry == Status::Ok) {
                    Bo &b = bos_[h]; b = Bo{}; b.backing = Backing::Uma; b.gen = gen_[h]; b.size = retryAlloc.bytes; b.domain = 4;
                    b.bits = kPlacedHiPool | kPlacedZeroed; b.uma.ownerId = ownerId_; b.uma.serial = retryAlloc.serial;
                    b.uma.offset = retryAlloc.vramOffset; b.uma.slot = retryAlloc.slot; b.lastUseTick = ++useTick_; liveBos_++; umaUsed_ += retryAlloc.bytes;
                    accountMemory(b, true); *out = makeHandle(h, b.gen); *outSize = retryAlloc.bytes; *outDomain = 4; *outBits = b.bits;
                    unlock(); return Status::Ok;
                }
            }
            if (budget_) budget_->refused(Refusal::Vis, "CPU-visible VRAM / high-UMA", size);
            putFreeSlotLocked(h);
            unlock();
            logRefusal("visible+hiuma", size, d, f);
            return Status::NoMemory;
        } else {
            if (reclaimIdleLocked(size, nullptr) > 0) {
                if (phx::quotaAllows(visUsed_, size, budgets_.visTotal)) { domain = 4; bits = kPlacedCpuMappable | kPlacedZeroed; pool = &visUsed_; poolCap = budgets_.visTotal; goto pool_selected; }
                if (wantsHiUma && phx::quotaAllows(hiUsed_, size, budgets_.hiTotal)) { domain = 4; bits = kPlacedHiPool | kPlacedZeroed; pool = &hiUsed_; poolCap = budgets_.hiTotal; goto pool_selected; }
            }
            if (budget_) budget_->refused(wantsHiUma ? Refusal::Hi : Refusal::Vis,
                                          wantsHiUma ? "VRAM (CPU-visible and wired high pools full)" : "CPU-visible VRAM", size);
            putFreeSlotLocked(h);
            unlock();
            logRefusal(wantsHiUma ? "vram high" : "vram visible", size, d, f);
            return Status::NoMemory;
        }
    } else {
        uint64_t umaHiTotal = 0, umaHiFree = 0;
        int umaMode = 0;
        if (uma_ && uma_->queryHiPool(&umaHiTotal, &umaHiFree, &umaMode) && umaMode >= 2) effectiveGttCap = budgets_.umaFullGttCap;
        if (size > budgets_.gttMaxBo || !phx::quotaAllows(gttUsed_, size, effectiveGttCap)) {
            if (size <= budgets_.gttMaxBo && !phx::quotaAllows(gttUsed_, size, effectiveGttCap) &&
                reclaimIdleLocked(size, nullptr) > 0 && phx::quotaAllows(gttUsed_, size, effectiveGttCap)) goto gtt_selected;
            if (budget_) budget_->refused(Refusal::Gtt, "GTT", size);
            putFreeSlotLocked(h);
            unlock();
            logRefusal("gtt", size, d, f);
            return Status::NoMemory;
        }
gtt_selected:
        domain = 2; bits = kPlacedZeroed; pool = &gttUsed_; poolCap = effectiveGttCap;
    }

pool_selected:;

    // Charged once the BO is certain to be made (#17): the pool is chosen and a handle was found. The charge and
    // the kernel allocation are outside the lock in this port; the pool counter is settled after the allocation,
    // under the lock, and the pool is re-checked there (another creator may have filled it meanwhile).
    bool charged = !budget_ || budget_->charge(size, isCompositor_);
    if (!charged && reclaimIdleLocked(size, nullptr) > 0) charged = !budget_ || budget_->charge(size, isCompositor_);
    if (!charged) {
        putFreeSlotLocked(h);
        unlock();
        logRefusal("wired cap", size, d, f);
        return Status::NoMemory;
    }
    unlock();
    phx_os_mem *mem = nullptr;
    if (phx_os_mem_alloc(os_, PHX_OS_MEM_SYS_PAGES, size, PHX_OS_PAGE_BYTES, &mem) != 0) {
        if (budget_) { budget_->uncharge(size); budget_->refused(Refusal::Alloc, "kernel allocation", size); }
        lock(); putFreeSlotLocked(h); unlock();
        logRefusal("kernel alloc", size, d, f);
        return Status::NoMemory;
    }
    // No OS call under lock_ (os_iface.h's rule): resolve the kernel mapping and the memory info, and zero the fresh
    // allocation, all BEFORE the table lock is taken. phx_os_mem_info() is an os_iface call and is not assumed to be
    // non-blocking; the Stage 6D audit flagged it under lock_ (latent, unverified contract). Nothing is published
    // yet, so the lock buys nothing here.
    struct phx_os_mem_info info;
    if (phx_os_mem_info(os_, mem, 0, &info) != 0 || !info.kva) {
        phx_os_mem_free(os_, mem);
        if (budget_) { budget_->uncharge(size); budget_->refused(Refusal::Alloc, "kernel map", size); }
        lock(); putFreeSlotLocked(h); unlock();
        logRefusal("kernel map", size, d, f);
        return Status::NoMemory;
    }
    zeroBytes(static_cast<volatile uint8_t *>(info.kva), size);
    lock();
    if (!phx::quotaAllows(*pool, size, poolCap)) {
        unlock();
        phx_os_mem_free(os_, mem);
        if (budget_) {
            budget_->uncharge(size);
            // The pool that lost the race is the limit that refused; count it in that pool's slot (Item 268).
            const Refusal pr = pool == &visUsed_ ? Refusal::Vis : pool == &hiUsed_ ? Refusal::Hi : Refusal::Gtt;
            budget_->refused(pr, "pool race", size);
        }
        lock(); putFreeSlotLocked(h); unlock();
        logRefusal("pool race", size, d, f);
        return Status::NoMemory;
    }
    *pool += size;
    Bo &b = bos_[h];
    b = Bo{};
    b.backing = Backing::Sys; b.gen = gen_[h]; b.size = size; b.domain = domain; b.bits = bits;
    b.mem = mem; b.kva = static_cast<uint8_t *>(info.kva);
    b.lastUseTick = ++useTick_;
    liveBos_++;
    accountMemory(b, true);
    *out = makeHandle(h, b.gen); *outSize = size; *outDomain = domain; *outBits = bits;
    unlock();
    return Status::Ok;
}

// ---- import ---------------------------------------------------------------------------------------------
Status BoTable::importHost(uint64_t userVa, uint64_t bytes, void *task, BoHandle *out) {
    if (!userVa || !bytes || (userVa & 4095) || (bytes & 4095) || !task) return Status::BadArgument;
    lock();
    if (bytes > budgets_.hostMaxBo || !phx::quotaAllows(hostUsed_, bytes, budgets_.hostCap)) {
        if (budget_) budget_->refused(Refusal::Host, "host import", bytes);
        unlock();
        logRefusal("host import", bytes, 0, 0);
        return Status::NoMemory;
    }
    const uint32_t h = takeFreeSlotLocked();
    if (h >= kMaxBos) {
        if (budget_) budget_->refused(Refusal::Handles, "BO handle (host import)", bytes);
        unlock();
        logRefusal("handles host import", bytes, 0, 0);
        return Status::NoResources;
    }
    unlock();
    if (budget_ && !budget_->charge(bytes, isCompositor_)) { lock(); putFreeSlotLocked(h); unlock(); return Status::NoMemory; }
    phx_os_mem *mem = nullptr;
    if (phx_os_mem_import(os_, userVa, bytes, task, &mem) != 0) {
        if (budget_) budget_->uncharge(bytes);
        lock(); putFreeSlotLocked(h); unlock();
        return Status::NoMemory;
    }
    lock();
    // The quota check above ran before lock_ was dropped for the budget charge and phx_os_mem_import(); another
    // thread of this client may have imported meanwhile. Re-check under the lock before publishing this BO, or two
    // concurrent imports can both pass the stale check and together exceed hostCap.
    if (bytes > budgets_.hostMaxBo || !phx::quotaAllows(hostUsed_, bytes, budgets_.hostCap)) {
        putFreeSlotLocked(h);
        unlock();
        phx_os_mem_free(os_, mem);
        if (budget_) { budget_->uncharge(bytes); budget_->refused(Refusal::Host, "host import", bytes); }
        return Status::NoMemory;
    }
    hostUsed_ += bytes;
    Bo &b = bos_[h];
    b = Bo{};
    b.backing = Backing::Host; b.gen = gen_[h]; b.size = bytes; b.domain = 2; b.bits = 0; b.mem = mem;
    b.lastUseTick = ++useTick_;
    liveBos_++;
    accountMemory(b, true);
    *out = makeHandle(h, b.gen);
    unlock();
    return Status::Ok;
}

// ---- shared backing (cross-process IOSurface plane) ------------------------------------------------------
// The reference was obtained by SurfaceShare::exportBacking/importBacking and is transferred here. A failure
// leaves it with the caller, which must release it.
Status BoTable::createShared(SharedRef ref, phx_os_mem *mem, uint64_t bytes, uint32_t perm, uint32_t surfaceID,
                             uint32_t plane, BoHandle *out) {
    if (!share_ || !ref.valid() || !mem || !bytes || !surfaceID || !out) return Status::BadArgument;
    if (perm == 0 || (perm & ~(ShareRead | ShareWrite)) != 0) return Status::BadArgument;
    lock();
    reapLocked(false);
    const uint32_t h = takeFreeSlotLocked();
    if (h >= kMaxBos) {
        unlock();
        return Status::NoResources;
    }
    Bo &b = bos_[h];
    b = Bo{};
    b.backing = Backing::Shared; b.gen = gen_[h]; b.size = bytes; b.domain = 2; b.bits = 0;
    b.mem = mem; b.share = ref; b.sharePerm = perm; b.shareSurfaceID = surfaceID; b.sharePlane = plane;
    b.lastUseTick = ++useTick_;
    liveBos_++; sharedBos_++; sharedUsed_ += bytes;
    *out = makeHandle(h, b.gen);
    unlock();
    return Status::Ok;
}

bool BoTable::holdsSharedSurface(uint32_t surfaceID, uint32_t plane, uint32_t needPerm, SharedRef *refOut) {
    // needPerm == 0 asks "any live grant"; otherwise every named right must be held.
    if (!surfaceID) return false;
    bool found = false;
    lock();
    for (uint32_t h = 1; h < kMaxBos; h++) {
        const Bo &b = bos_[h];
        if (!b.live() || b.backing != Backing::Shared) continue;
        if (b.shareSurfaceID != surfaceID || b.sharePlane != plane) continue;
        if ((b.sharePerm & needPerm) != needPerm) continue;
        if (refOut) *refOut = b.share;
        found = true;
        break;
    }
    unlock();
    return found;
}

// ---- ticket -> writable-shared-backing binding ----------------------------------------------------------
void BoTable::noteSubmitShared(uint64_t seq, uint32_t vmid) {
    if (!seq || !vmid || !share_) return;
    lock();
    if (!sharedBos_) { unlock(); return; }
    for (uint32_t h = 1; h < kMaxBos; h++) {
        const Bo &b = bos_[h];
        if (!b.live() || b.backing != Backing::Shared || (b.sharePerm & ShareWrite) == 0) continue;
        bool mapped = false;
        for (uint32_t i = 0; i < kMaxMaps; i++) {
            const Map &m = maps_[i];
            if (m.used && !m.pending && m.bo.slot() == h && m.bo.gen() == b.gen) { mapped = true; break; }
        }
        if (!mapped) continue;
        SharedWrite &w = sw_[swPos_];
        w = SharedWrite{};
        w.seq = seq;
        w.vmid = vmid;
        w.bo = makeHandle(h, b.gen).raw;
        w.ref = b.share;
        w.surfaceID = b.shareSurfaceID;
        w.plane = b.sharePlane;
        w.perm = b.sharePerm;
        swPos_ = (swPos_ + 1) % kSharedWriteRing;
        if (swCount_ < kSharedWriteRing) swCount_++;
    }
    unlock();
}

bool BoTable::sharedWriteBinding(uint64_t seq, uint32_t surfaceID, uint32_t plane, SharedRef ref,
                                 uint32_t vmid) const {
    if (!seq || !surfaceID || !ref.valid() || !vmid) return false;
    const_cast<BoTable *>(this)->lock();
    bool ok = false;
    for (uint32_t k = 0; k < swCount_; k++) {
        const SharedWrite &w = sw_[k];
        if (!w.seq || w.seq != seq || w.vmid != vmid || w.surfaceID != surfaceID || w.plane != plane ||
            w.ref.raw != ref.raw || (w.perm & ShareWrite) == 0)
            continue;
        // The binding is only valid while the exact Bo generation it names is still the client's writable shared
        // grant. A release bumps the slot generation, so a stale binding resolves to nothing here.
        BoHandle bh{w.bo};
        if (bh.slot() >= kMaxBos) continue;
        const Bo &b = const_cast<BoTable *>(this)->bos_[bh.slot()];
        if (b.live() && b.gen == bh.gen() && b.backing == Backing::Shared &&
            b.share.raw == ref.raw && (b.sharePerm & ShareWrite)) {
            ok = true;
            break;
        }
    }
    const_cast<BoTable *>(this)->unlock();
    return ok;
}

void BoTable::dropSharedWritesLocked(uint32_t boRaw) {
    for (uint32_t k = 0; k < swCount_; k++)
        if (sw_[k].bo == boRaw) sw_[k] = SharedWrite{};
}

// ---- release helpers ------------------------------------------------------------------------------------
// The ONE place a backing becomes memory again, so it is also the ONE place the telemetry sees it go. Called with
// lock_ NOT held; the observer must not block. Shared backings move no delta (their exporter accounted them once).
void BoTable::accountMemory(const Bo &b, bool add) {
    if (!memObserver_ || !b.live()) return;
    const int64_t sign = add ? 1 : -1;
    const int64_t delta = sign * static_cast<int64_t>(b.size);
    int64_t vram = 0, gtt = 0, host = 0;
    switch (b.backing) {
    case Backing::Uma:  vram = delta; break;               // high-UMA carve-out: VRAM, never wired system RAM
    case Backing::Host: host = delta; break;               // the caller's pages, prepared
    case Backing::Sys:
        if (b.domain == 2) gtt = delta;                    // GTT/system pages
        else vram = delta;                                 // CPU-visible or high-pool VRAM
        break;
    case Backing::Shared: break;                           // another client's IOSurface: mapped, not allocated
    case Backing::None: return;
    }
    if (vram || gtt || host) memObserver_->onMemory(vram, gtt, host);
}

// NO lock held: frees memory / returns a UMA slot (umaFree may wait for the GPU).
void BoTable::releaseBacking(Bo &b) {
    accountMemory(b, false);
    if (b.backing == Backing::Uma) {
        if (uma_) uma_->free(b.uma.ownerId, b.uma.slot, b.uma.serial, 0);
    } else if (b.backing == Backing::Shared) {
        // NOT phx_os_mem_free: the SurfaceShare entry owns the one backing. Dropping the last reference frees it.
        if (share_) share_->release(b.share, 0);
    } else if (b.backing != Backing::None) {
        phx_os_mem_free(os_, b.mem);     // the backend completes a host import before releasing it
        if (budget_) budget_->uncharge(b.size);
    }
    b = Bo{};
}

bool BoTable::hasExecMapLocked(uint32_t slot, uint32_t gen) const {
    for (uint32_t i = 0; i < kMaxMaps; i++) {
        const Map &m = maps_[i];
        if (m.used && !m.pending && m.bo.slot() == slot && m.bo.gen() == gen && (m.flags & kVmPageExecutable)) return true;
    }
    return false;
}

Status BoTable::setReclaimable(uint32_t userspaceHandle, bool reclaimable, uint64_t fenceSeq) {
    lock();
    Bo *b = lookupUserspace(userspaceHandle);
    if (!b) { unlock(); return Status::NotFound; }
    if (b->backing == Backing::Shared) { unlock(); return Status::Unsupported; }
    if (reclaimable && (b->pins || b->mapInFlight)) { unlock(); return Status::Busy; }
    b->reclaimable = reclaimable;
    b->lastFenceSeq = fenceSeq;
    b->lastUseTick = ++useTick_;
    unlock();
    return Status::Ok;
}

uint64_t BoTable::reclaimIdleLocked(uint64_t targetBytes, uint32_t *reclaimedCountOut) {
    reapLocked(false);
    uint64_t total = 0;
    uint32_t count = 0;
    for (;;) {
        uint32_t victim = kMaxBos;
        uint64_t oldest = ~0ull;
        for (uint32_t h = 1; h < kMaxBos; h++) {
            Bo &b = bos_[h];
            const uint64_t seq = b.lastFenceSeq ? b.lastFenceSeq : lastSeq_;
            if (!b.live() || !b.reclaimable || b.backing == Backing::Shared || b.pins || b.mapInFlight ||
                hasExecMapLocked(h, b.gen) || gpuBusy(seq) || b.lastUseTick >= oldest) continue;
            victim = h;
            oldest = b.lastUseTick;
        }
        if (victim >= kMaxBos || (targetBytes && total >= targetBytes)) break;
        Bo freed = bos_[victim];
        unmapAllLocked(victim, &bos_[victim]);
        if (freed.backing == Backing::Uma) umaUsed_ = umaUsed_ >= freed.size ? umaUsed_ - freed.size : 0;
        else if (freed.backing == Backing::Host) hostUsed_ = hostUsed_ >= freed.size ? hostUsed_ - freed.size : 0;
        else if (freed.domain == 2) gttUsed_ = gttUsed_ >= freed.size ? gttUsed_ - freed.size : 0;
        else if (freed.bits & kPlacedHiPool) hiUsed_ = hiUsed_ >= freed.size ? hiUsed_ - freed.size : 0;
        else visUsed_ = visUsed_ >= freed.size ? visUsed_ - freed.size : 0;
        dropSharedWritesLocked(makeHandle(victim, freed.gen).raw);
        bos_[victim] = Bo{};
        liveBos_--;
        putFreeSlotLocked(victim);
        total += freed.size;
        count++;
        unlock();
        releaseBacking(freed);
        lock();
    }
    reclaimedBytesCount += total;
    reclaimedBosCount += count;
    if (reclaimedCountOut) *reclaimedCountOut = count;
    return total;
}

uint64_t BoTable::reclaimIdle(uint64_t targetBytes, uint32_t *reclaimedCountOut) {
    lock();
    const uint64_t n = reclaimIdleLocked(targetBytes, reclaimedCountOut);
    unlock();
    return n;
}

void BoTable::unmapAllLocked(uint32_t userspaceHandle, Bo *b) {
    const uint32_t gen = b ? b->gen : 0;
    for (uint32_t i = 0; i < kMaxMaps; i++) {
        if (maps_[i].used && maps_[i].bo.slot() == userspaceHandle && maps_[i].bo.gen() == gen) {
            // the live code: a UMA Bo's PTEs go only when the client has a VMID; an ordinary Bo's go always
            if ((b && b->backing == Backing::Uma && vmid_ && gpu_) || (vmid_ && gpu_)) gpu_->unmap(vmid_, maps_[i].va, maps_[i].size);
            maps_[i].used = false; liveMaps_--;
        }
    }
}

// ---- free -----------------------------------------------------------------------------------------------
Status BoTable::free(uint32_t userspaceHandle, uint64_t lastSeq) {
    return releaseCommon(userspaceHandle, lastSeq, false);
}
Status BoTable::releaseShared(uint32_t userspaceHandle, uint64_t lastSeq) {
    return releaseCommon(userspaceHandle, lastSeq, true);
}

// ---- bulk-copy pin (selector 127) ------------------------------------------------------------------------
Status BoTable::pinSys(uint32_t userspaceHandle, uint64_t off, uint64_t bytes, BoPin *out) {
    if (!out) return Status::BadArgument;
    *out = BoPin{};
    if (!userspaceHandle || bytes == 0 || (off & 3ull)) return Status::BadArgument;
    lock();
    Bo *b = lookupUserspace(userspaceHandle);
    if (!b) { unlock(); return Status::NotFound; }
    // Only a kernel-backed Sys BO has a kernel view; Host/Uma/Shared BOs have none and cannot be copied here.
    if (b->backing != Backing::Sys || !b->kva || b->size == 0) { unlock(); return Status::Unsupported; }
    if (off > b->size || bytes > b->size - off) { unlock(); return Status::BadArgument; }
    b->pins++;
    b->lastUseTick = ++useTick_;
    out->handle = userspaceHandle;
    out->gen = b->gen;
    out->kva = b->kva;
    out->size = b->size;
    out->off = off;
    unlock();
    return Status::Ok;
}

void BoTable::unpin(const BoPin &pin) {
    if (!pin.handle) return;
    lock();
    // releaseCommon() refuses to free a pinned BO, so the slot still names the same generation here.
    Bo *b = lookup(makeHandle(pin.handle, pin.gen));
    if (b && b->backing == Backing::Sys && b->gen == pin.gen && b->pins) b->pins--;
    unlock();
}

Status BoTable::releaseCommon(uint32_t userspaceHandle, uint64_t lastSeq, bool requireShared) {
    lock();
    // Reap BEFORE resolving `b`: reapLocked() drops lock_ while it releases a batch outside the lock, and another
    // thread could free and reuse this slot meanwhile, leaving `b` dangling or pointing at an unrelated BO.
    reapLocked(false);
    Bo *b = lookupUserspace(userspaceHandle);
    if (!b) { unlock(); return Status::NotFound; }
    // A Shared Bo is a grant over another client's (or the display's) backing: only the selector-23 RELEASE may
    // drop it, and that path may drop nothing else. closeAll() bypasses both (it is the connection teardown).
    const bool shared = b->backing == Backing::Shared;
    if (requireShared != shared) { unlock(); return requireShared ? Status::BadArgument : Status::Unsupported; }
    // A selector-127 bulk copy is reading or writing this BO's kernel mapping with no table lock held. The backing
    // must outlive that copy, so the free is refused (retryable) until unpin() -- never a use-after-free.
    if (b->pins) { unlock(); return Status::Busy; }
    const uint32_t origGen = b->gen;
    while (b->mapInFlight) {
        phx_os_mutex_sleep(lock_, b, 5ull * 1000000ull);
        b = lookupUserspace(userspaceHandle);
        if (!b || b->gen != origGen) { unlock(); return Status::NotFound; }
        if (b->pins) { unlock(); return Status::Busy; }
    }
    unmapAllLocked(userspaceHandle, b);
    dropSharedWritesLocked(makeHandle(userspaceHandle, b->gen).raw);   // a released grant can no longer arm
    if (b->backing == Backing::Uma) {
        const uint64_t freedBytes = b->size;
        umaUsed_ = umaUsed_ >= freedBytes ? umaUsed_ - freedBytes : 0;
        // the slot is cleared before the lock is dropped: a concurrent free of this handle finds nothing
        const Bo freed = *b;
        *b = Bo{}; liveBos_--; putFreeSlotLocked(userspaceHandle);
        if (gpuBusy(lastSeq)) {
            if (deferZombie(freed, lastSeq)) { unlock(); return Status::Ok; }
            // The list is full and the GPU is stuck: the tables no longer reach these pages (unmapAllLocked), so
            // every zombie is released and so is this Bo. (The #18 patch released the zombies but dropped this
            // last Bo on the floor: its IOMemoryDescriptor was never released, one leak per stuck-client free.
            // The sim's leak counter caught the port reproducing it; test_zombie_retire pins the fix.)
            reapLocked(true);
            unlock();
            releaseBacking(const_cast<Bo &>(freed));
            return Status::Ok;
        }
        unlock();
        accountMemory(freed, false);   // this path releases the UMA slot directly, not through releaseBacking()
        if (uma_) uma_->free(freed.uma.ownerId, freed.uma.slot, freed.uma.serial, lastSeq);
        return Status::Ok;
    }
    // Saturating subtraction: a double-release/unwind bug must never wrap a pool counter to a huge value that
    // then refuses every later allocation or makes stats/telemetry negative.
    if (b->backing == Backing::Host) hostUsed_ = hostUsed_ >= b->size ? hostUsed_ - b->size : 0;
    else if (b->backing == Backing::Shared) {
        sharedUsed_ = sharedUsed_ >= b->size ? sharedUsed_ - b->size : 0;
        if (sharedBos_) sharedBos_--;
    }
    else if (b->domain == 2) gttUsed_ = gttUsed_ >= b->size ? gttUsed_ - b->size : 0;
    else if (b->bits & kPlacedHiPool) hiUsed_ = hiUsed_ >= b->size ? hiUsed_ - b->size : 0;
    else visUsed_ = visUsed_ >= b->size ? visUsed_ - b->size : 0;
    const Bo freed = *b;
    *b = Bo{}; liveBos_--; putFreeSlotLocked(userspaceHandle);
    if (gpuBusy(lastSeq)) {
        if (deferZombie(freed, lastSeq)) { unlock(); return Status::Ok; }
        reapLocked(true);   // the list is full and the GPU is stuck: its tables no longer reach these pages
        unlock();
        releaseBacking(const_cast<Bo &>(freed));   // and this one too (see the UMA branch above)
        return Status::Ok;
    }
    unlock();
    releaseBacking(const_cast<Bo &>(freed));
    return Status::Ok;
}

// ---- map / unmap ----------------------------------------------------------------------------------------
Status BoTable::map(uint32_t userspaceHandle, uint64_t vaCanon, uint64_t off, uint64_t size, uint32_t flags, uint32_t op) {
    if (userspaceHandle == 0 || (flags & kVmPagePrt)) return Status::Unsupported;
    if (op == kVaOpClear || op == kVaOpReplace) return Status::Unsupported;
    if (op != kVaOpMap && op != kVaOpUnmap) return Status::BadArgument;
    lock();
    Bo *b = lookupUserspace(userspaceHandle);
    if (!b) { unlock(); return Status::NotFound; }
    if (!vaCanonical(vaCanon)) { unlock(); return Status::BadArgument; }
    const uint64_t va = vaCanon & kVaMask;
    if (((vaCanon | off | size) & 4095) || size == 0) { unlock(); return Status::BadArgument; }
    if (va < 0x10000 || !phx::rangeWithin(va, size, (1ull << 48))) { unlock(); return Status::BadArgument; }
    if (!phx::rangeWithin(off, size, b->size)) { unlock(); return Status::BadArgument; }

    if (op == kVaOpMap) {
        // RC3, the core-side guarantee: a MAP with a GPU that is not ready cannot be recorded. The record is what
        // ibCovered() consults, so recording one with no page tables behind it (vmid 0, prepare skipped) would
        // later vouch for an unmapped range and the CP would stall on it. The shell refuses earlier; this makes
        // the invariant true for every caller of BoTable.
        if (gpu_ && !gpu_->gpuReady()) { unlock(); return Status::NotReady; }
        // A shared plane is data. Never map it executable, whatever the caller asked for.
        if (b->backing == Backing::Shared && (flags & kVmPageExecutable)) { unlock(); return Status::Unsupported; }
        int freei = -1;
        for (uint32_t i = 0; i < kMaxMaps; i++) {
            if (!maps_[i].used) {
                if (freei < 0) freei = static_cast<int>(i);
                continue;
            }
            if (phx::rangesOverlap(va, size, maps_[i].va, maps_[i].size)) { unlock(); return Status::BadArgument; }
        }
        if (freei < 0) {
            if (budget_) budget_->refused(Refusal::Maps, "GPU map slot", size);
            unlock();
            return Status::NoMemory;
        }
        Map &m = maps_[freei];
        m = Map{}; m.used = true; m.pending = gpu_ && gpu_->gpuReady();
        m.bo = makeHandle(userspaceHandle, b->gen); m.va = va; m.size = size; m.off = off; m.flags = flags;
        b->lastUseTick = ++useTick_;
        if (!m.pending) { liveMaps_++; unlock(); return Status::Ok; }
        const BoHandle boHandle = m.bo;
        const uint32_t vmid = vmid_;
        const Backing backing = b->backing;
        const Bo::Uma uma = b->uma;
        phx_os_mem *mem = b->mem;
        const uint32_t sharePerm = b->sharePerm;
        b->mapInFlight++;
        unlock();
        bool r = false;
        if (vmid) {
            if (backing == Backing::Uma) r = gpu_->mapUma(vmid, va, uma.ownerId, uma.slot, uma.serial, off, size,
                                                          (flags & (1u << 2)) != 0);
            else if (backing == Backing::Shared) r = gpu_->mapShared(vmid, va, mem, off, size, (sharePerm & ShareWrite) != 0);
            else r = gpu_->mapSys(vmid, va, mem, off, size);
        }
        lock();
        Bo *b2 = lookup(boHandle);
        if (b2 && b2->mapInFlight) { b2->mapInFlight--; if (!b2->mapInFlight) phx_os_mutex_wake(lock_, b2); }
        if (!r) {
            maps_[freei] = Map{};
            if (budget_) budget_->refused(Refusal::Pt, "GPUVM map", size);
            unlock(); return Status::NoResources;
        }
        maps_[freei].pending = false; liveMaps_++;
        unlock(); return Status::Ok;
    }
    for (;;) {
        b = lookupUserspace(userspaceHandle);
        if (!b) { unlock(); return Status::NotFound; }
        int found = -1;
        for (uint32_t i = 0; i < kMaxMaps; i++) {
            if (maps_[i].used && maps_[i].bo.slot() == userspaceHandle && maps_[i].bo.gen() == b->gen &&
                maps_[i].va == va && maps_[i].size == size) { found = static_cast<int>(i); break; }
        }
        if (found < 0) { unlock(); return Status::BadArgument; }
        if (maps_[found].pending) { phx_os_mutex_sleep(lock_, b, 5ull * 1000000ull); continue; }
        const uint32_t boRaw = maps_[found].bo.raw;
        const BoHandle boHandle{boRaw};
        maps_[found].pending = true; liveMaps_--; dropSharedWritesLocked(boRaw);
        const uint32_t vmid = vmid_;
        if (vmid && gpu_) {
            b->mapInFlight++;
            unlock();
            (void)gpu_->unmap(vmid, va, size);
            lock();
            maps_[found] = Map{};
            Bo *b2 = lookup(boHandle);
            if (b2 && b2->mapInFlight) { b2->mapInFlight--; if (!b2->mapInFlight) phx_os_mutex_wake(lock_, b2); }
            unlock(); return Status::Ok;
        }
        maps_[found] = Map{};
        unlock(); return Status::Ok;
    }
}

bool BoTable::ibCovered(uint64_t vaCanon, uint64_t bytes) const {
    uint64_t cur = vaCanon & kVaMask;
    uint64_t end = 0;
    if (phx::addOverflow(cur, bytes, &end)) return false;
    while (cur < end) {
        bool ok = false;
        for (uint32_t i = 0; i < kMaxMaps; i++) {
            const Map &mp = maps_[i];
            if (mp.used && !mp.pending && (mp.flags & kVmPageExecutable) && cur >= mp.va && cur - mp.va < mp.size) {
                // Resolve through the map's generation, not just its slot: after a slot reuse, the old map entry
                // (if any survived a race) must not vouch for, or be classified by, the new occupant.
                const Bo *mapped = nullptr;
                const uint32_t mslot = mp.bo.slot();
                if (mslot < kMaxBos) {
                    const Bo &mb = bos_[mslot];
                    if (mb.live() && mb.gen == mp.bo.gen()) mapped = &mb;
                }
                // CP instruction fetch from the high UMA carve-out faults on Phoenix (live 2026-11-28): refuse it
                if (mapped && mapped->backing == Backing::Uma) return false;
                cur = min64(mp.va + mp.size, end);
                ok = true;
                break;
            }
        }
        if (!ok) return false;
    }
    return true;
}

// Item 265 P1: one bounded, rate-limited line naming WHY an allocation was refused and how full each pool is.
// Called with lock_ NOT held (it takes it briefly for a consistent snapshot; no allocation, no blocking).
void BoTable::logRefusal(const char *pool, uint64_t size, uint64_t domains, uint64_t flags) {
    if (!os_) return;
    const uint32_t n = __atomic_fetch_add(&refusalLogs_, 1u, __ATOMIC_RELAXED);
    if (n >= 16u && (n & 1023u) != 0u) return;
    lock();
    const uint64_t visU = visUsed_, visT = budgets_.visTotal;
    const uint64_t hiU = hiUsed_, hiT = budgets_.hiTotal;
    const uint64_t gttU = gttUsed_, gttT = budgets_.gttCap;
    const uint64_t hU = hostUsed_, hT = budgets_.hostCap;
    const uint32_t bos = liveBos_;
    unlock();
    phx_os_log(os_, PHX_OS_LOG_ERROR,
               "bo refused: %s sz=%llu dom=0x%llx flg=0x%llx vis=%llu/%llu hi=%llu/%llu gtt=%llu/%llu host=%llu/%llu bos=%u/%u",
               pool, static_cast<unsigned long long>(size), static_cast<unsigned long long>(domains),
               static_cast<unsigned long long>(flags), static_cast<unsigned long long>(visU),
               static_cast<unsigned long long>(visT), static_cast<unsigned long long>(hiU),
               static_cast<unsigned long long>(hiT), static_cast<unsigned long long>(gttU),
               static_cast<unsigned long long>(gttT), static_cast<unsigned long long>(hU),
               static_cast<unsigned long long>(hT), bos, kMaxBos);
}

Stats BoTable::stats() { lock(); Stats s = statsLocked(); unlock(); return s; }
Stats BoTable::statsLocked() const {
    Stats s;
    s.visUsed = visUsed_; s.hiUsed = hiUsed_; s.gttUsed = gttUsed_; s.hostUsed = hostUsed_; s.umaUsed = umaUsed_;
    s.sharedUsed = sharedUsed_;
    s.liveBos = liveBos_; s.liveMaps = liveMaps_; s.zombies = nZombies_; s.freeSlots = freeCount_;
    s.sharedBos = sharedBos_;
    return s;
}

} // namespace phx::mm
} // namespace phx
