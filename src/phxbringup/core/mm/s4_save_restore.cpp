// SPDX-License-Identifier: MIT
// s4_save_restore.cpp — see s4_save_restore.h. The live algorithm of s4_sleep_uma.cpp (PR #20), line for line
// where os_iface allows; the differences are the three the blueprint names: WC windows and SYS_PAGES buffers
// instead of IOBufferMemoryDescriptor / IODeviceMemory::map, umaLock through phx_os_mutex, and a fail-closed
// path that revokes the window through the VM layer's callback instead of walking VmCtx itself.
#include "s4_save_restore.h"
#include "../phx_atomic.h"

#ifdef PHX_OS_SIM
// sim-only (os_iface_sim.h): the kext backend has no such call and the kernel build never defines PHX_OS_SIM
extern "C" void phx_os_sim_wc_window_readonly(phx_os_ctx *, phx_os_mem *);
#define PHX_OS_SIM_MARK_READONLY(os, win) phx_os_sim_wc_window_readonly((os), (win))
#else
#define PHX_OS_SIM_MARK_READONLY(os, win) ((void)(os))
#endif

namespace phx {
namespace mm {

namespace {
inline void copyBytes(volatile uint8_t *dst, const uint8_t *src, uint64_t n) { for (uint64_t i = 0; i < n; i++) dst[i] = src[i]; }   // bcopy
inline void copyBytesTo(uint8_t *dst, const volatile uint8_t *src, uint64_t n) { for (uint64_t i = 0; i < n; i++) dst[i] = src[i]; }
} // namespace

Status S4SaveRestore::init(phx_os_ctx *os, UmaPool *pool, RevokeWindowFn revoke, void *revokeUser) {
    if (!os || !pool || !revoke || !pool->lock()) return Status::BadArgument;
    os_ = os; pool_ = pool; revoke_ = revoke; revokeUser_ = revokeUser;
    for (uint32_t i = 0; i < kMaxSlots; i++) slots_[i] = Slot{};
    suspended_ = false; held_ = 0;
    pool->setObserver(this);
    return Status::Ok;
}

void S4SaveRestore::destroy() {
    // from stop(): the hold is over, every copy goes, and anything whose release was deferred goes through
    dropBackups();
    releaseDeferred();
}

// ---- the mirror ------------------------------------------------------------------------------------------
// The entry's index is the pool's own slot index, so a slot given out again after it was given back is the same
// entry with its new serial, and an old identity never matches it. umaLock held (called from the observer).
bool S4SaveRestore::slotAdd(uint32_t slot, uint64_t ownerId, uint64_t serial, uint64_t offset, uint64_t bytes) {
    if (slot >= kMaxSlots) return false;
    Slot &e = slots_[slot];
    if (e.ownerId == ownerId && e.serial == serial) return true;
    if (e.copy) return false;   // a copy of another allocation is still held here: it is not this one's place
    e = Slot{};
    e.ownerId = ownerId; e.serial = serial; e.offset = offset; e.bytes = bytes; e.slot = slot;
    return true;
}

// Takes the entry away only if it is the one named: a release that comes late, for an allocation the pool has
// already given out again, must not remove the new one. umaLock held. A copy held in the entry is never dropped
// here: that is dropBackups().
void S4SaveRestore::slotRemove(uint64_t ownerId, uint32_t slot, uint64_t serial) {
    if (slot >= kMaxSlots) return;
    Slot &e = slots_[slot];
    if (e.ownerId != ownerId || e.serial != serial) return;
    if (e.copy) {
        // A copy of it is still held: the pool has given the slot up (a free that passed its own check before the
        // hold was published), but the entry stays for the copy alone, which is dropped unrestored.
        e.orphan = true;
        return;
    }
    e = Slot{};
}

// Releases every copy the mirror holds: the pointer is taken under umaLock, the release is outside it (it may
// sleep), so a drop racing another drop or the restore releases each copy exactly once. Called from the restore,
// from the abort, and from destroy(). The slots that were freed while suspended are NOT given back here.
void S4SaveRestore::dropBackups() {
    phx_os_mutex * const umaLock = pool_->lock();
    for (uint32_t i = 0; i < kMaxSlots; i++) {
        Slot &e = slots_[i];
        phx_os_mem *copy = nullptr;
        phx_os_mutex_lock(umaLock);
        copy = e.copy;   // claimed: nobody else can release it
        e.copy = nullptr;
        if (e.orphan)
            e = Slot{};   // its slot was already given up: the entry lived for the copy alone
        phx_os_mutex_unlock(umaLock);
        if (copy)
            phx_os_mem_free(os_, copy);
    }
    held_ = 0;
}

// The slots freed while suspended, given back now that the hold has ended and gpuRetired() reads a live fence
// again. The identities are read under umaLock and released outside it: free may wait for the GPU. It defers
// again only if a new sleep began meanwhile, which is correct.
void S4SaveRestore::releaseDeferred() {
    phx_os_mutex * const umaLock = pool_->lock();
    for (uint32_t i = 0; i < kMaxSlots; i++) {
        uint64_t ownerId = 0, serial = 0;
        uint32_t slot = 0;
        phx_os_mutex_lock(umaLock);
        Slot &e = slots_[i];
        if (e.freeing && e.serial) {
            ownerId = e.ownerId;
            serial = e.serial;
            slot = e.slot;
            e.freeing = false;
        }
        phx_os_mutex_unlock(umaLock);
        if (serial) {
            const Status r = pool_->free(ownerId, slot, serial, 0);
            if (r == Status::Busy) {   // a new hold began meanwhile: it is deferred again
                phx_os_mutex_lock(umaLock);
                Slot &s = slots_[i];
                if (s.ownerId == ownerId && s.serial == serial) s.freeing = true;
                phx_os_mutex_unlock(umaLock);
            } else {
                phx_os_mutex_lock(umaLock);
                slotRemove(ownerId, slot, serial);
                phx_os_mutex_unlock(umaLock);
            }
        }
    }
}

// ---- one range of the carve-out, to or from a system-memory buffer, in bounded pieces ---------------------
// A piece is mapped write-combining (the mapping zeroUmaRange uses), copied, and unmapped before the next piece
// is mapped: no multi-hundred-MiB kernel virtual range, no large frame, no lock (the caller sees to that).
//  toBuffer = true:   carve-out -> buffer. The HDP flush and mfence come first, so what the GPU last wrote is in
//                     the carve-out before the CPU reads it. The buffer is ordinary memory nothing else touches.
//  toBuffer = false:  buffer -> carve-out. After the copy and BEFORE the mapping is released, every 64-byte line
//                     of what was written is written back and invalidated, then fenced. The high-UMA leaf PTE is
//                     SYSTEM=0 / SNOOPED=0: the GPU does not snoop the CPU caches, so a dirty line left behind
//                     would be evicted to the carve-out later and overwrite the data just restored (the
//                     corruption zeroUmaRange() showed). The HDP flush then makes the GPU's view of it current.
Status S4SaveRestore::copyRange(uint64_t carveOffset, uint64_t bytes, uint8_t *buffer, bool toBuffer) {
    if (!buffer || !bytes || (carveOffset & 4095ull) || (bytes & 4095ull)) return Status::BadArgument;
    const uint64_t fbPhys = pool_->probeResult().geometry.physBase;
    for (uint64_t off = 0; off < bytes; off += kS4UmaChunkBytes) {
        const uint64_t n = bytes - off < kS4UmaChunkBytes ? bytes - off : kS4UmaChunkBytes;
        if (toBuffer) {
            phx_os_cache_maint(os_, PHX_OS_CACHE_WC_DRAIN, nullptr, 0);   // hdpFlush()
            phx::atomic_mfence();
        }
        phx_os_mem *win = nullptr;
        if (phx_os_mem_alloc(os_, PHX_OS_MEM_WC_ALIAS, n, fbPhys + carveOffset + off, &win) != 0)
            return Status::NoMemory;
        struct phx_os_mem_info info;
        if (phx_os_mem_info(os_, win, 0, &info) != 0 || !info.kva) { phx_os_mem_free(os_, win); return Status::NoMemory; }
        volatile uint8_t *const va = static_cast<volatile uint8_t *>(info.kva);
        if (toBuffer) {
            PHX_OS_SIM_MARK_READONLY(os_, win);   // a read-only window publishes nothing on close (sim: keeps the counter honest)
            copyBytesTo(buffer + off, va, n);
        } else {
            copyBytes(va, buffer + off, n);
            // write back + invalidate every 64-byte CPU cache line of the restored piece while the mapping is live
            phx_os_cache_maint(os_, PHX_OS_CACHE_WB_INV, const_cast<const uint8_t *>(static_cast<uint8_t *>(info.kva)), n);
            phx::atomic_mfence();
            phx::atomic_sfence();
        }
        phx_os_mem_free(os_, win);
        if (!toBuffer)
            phx_os_cache_maint(os_, PHX_OS_CACHE_WC_DRAIN, nullptr, 0);   // hdpFlush()
    }
    return Status::Ok;
}

// ---- the fail-closed path ----------------------------------------------------------------------------------
// What a failed save or a failed restore comes to: nothing is left half-true. The pool is tripped, so no further
// slot is given out and no PTE is encoded for one, and every page-table entry that points into the high-UMA
// window is cleared, so the GPU faults on the next access to a high-UMA BO instead of reading what the firmware
// left in the carve-out. The revoke takes gpuLock itself; umaLock and gpuLock are never held together here.
Status S4SaveRestore::failClosed() {
    phx_os_mutex * const umaLock = pool_->lock();
    phx::uma::Range window{};
    // umaLock is not recursive and tripFault() takes it itself: the window is read and the lock dropped first
    phx_os_mutex_lock(umaLock);
    window = pool_->window();
    phx_os_mutex_unlock(umaLock);
    pool_->tripFault();
    const uint64_t fbPhys = pool_->probeResult().geometry.physBase;
    const uint64_t lo = fbPhys + window.offset, hi = fbPhys + window.end();
    if (hi > lo)
        revoke_(revokeUser_, lo, hi);
    phx::atomic_fetch_add_i64(&counters_.fails, 1);
    return Status::Faulted;
}

// ---- the save ----------------------------------------------------------------------------------------------
// setPowerState(0), once the GPU is drained and held. With umaLock: the pool's live bytes against the cap, and
// per slot what the mirror says of it. With no lock held: the descriptor and the copy. Any failure: every copy is
// released and the pool fails closed. Nothing is listed on the stack: the mirror is walked in place. It cannot
// gain an entry meanwhile (alloc refuses while suspended), but one can still leave: a free that passed its own
// check before the hold was published. So each slot is read under umaLock, and the copy is kept only if the entry
// still names the same allocation when it is done.
Status S4SaveRestore::save() {
    phx_os_mutex * const umaLock = pool_->lock();
    // the hold: from here a free is marked, not done, and no slot is given out
    phx_os_mutex_lock(umaLock);
    pool_->setSuspended(true);
    suspended_ = true;
    const bool active = pool_->activeMode() != 0;
    const uint64_t used = pool_->statsLocked().usedBytes;   // umaLock held: the pool's own under-lock view
    const int capMb = capMb_;
    phx_os_mutex_unlock(umaLock);
    if (!active)
        return Status::Ok;   // nothing in the pool to carry
    const uint64_t cap = capMb > 0 ? static_cast<uint64_t>(capMb) << 20 : 0;
    if (used > cap) {
        phx_os_log(os_, PHX_OS_LOG_ERROR, "s4: high-UMA %llu MiB live, cap %d MiB: failing closed",
                   static_cast<unsigned long long>(used >> 20), capMb);
        return failClosed();
    }
    bool ok = true;
    for (uint32_t i = 0; i < kMaxSlots && ok; i++) {
        uint64_t ownerId = 0, serial = 0, offset = 0, len = 0;
        phx_os_mutex_lock(umaLock);
        Slot &e = slots_[i];
        const bool live = e.serial != 0 && e.bytes != 0 && !e.orphan && !e.copy;
        ownerId = e.ownerId; serial = e.serial; offset = e.offset; len = e.bytes;
        phx_os_mutex_unlock(umaLock);
        if (!live)
            continue;
        phx_os_mem *copy = nullptr;
        if (phx_os_mem_alloc(os_, PHX_OS_MEM_SYS_PAGES, len, PHX_OS_PAGE_BYTES, &copy) != 0) {
            phx_os_log(os_, PHX_OS_LOG_ERROR, "s4: high-UMA copy of slot %u (%llu bytes) could not be allocated",
                       i, static_cast<unsigned long long>(len));
            ok = false;
            break;
        }
        struct phx_os_mem_info info;
        if (phx_os_mem_info(os_, copy, 0, &info) != 0 || !info.kva ||
            copyRange(offset, len, static_cast<uint8_t *>(info.kva), true) != Status::Ok) {
            phx_os_mem_free(os_, copy);
            phx_os_log(os_, PHX_OS_LOG_ERROR, "s4: high-UMA slot %u could not be read back", i);
            ok = false;
            break;
        }
        phx_os_mutex_lock(umaLock);
        const bool same = e.ownerId == ownerId && e.serial == serial && !e.orphan && !e.copy;
        if (same)
            e.copy = copy;   // kept in the mirror: it travels into the image with the rest of the kernel
        phx_os_mutex_unlock(umaLock);
        if (!same) {
            phx_os_mem_free(os_, copy);   // the slot was given up while it was being read: there is nothing to carry
            continue;
        }
    }
    if (!ok) {
        dropBackups();
        return failClosed();
    }
    // What is held, over the whole mirror: a repeated sleep (a second setPowerState(0) before any wake) saves
    // nothing new, since every live slot already has its copy, and must not report 0 for what it still holds.
    uint32_t held = 0;
    uint64_t heldBytes = 0;
    phx_os_mutex_lock(umaLock);
    for (uint32_t i = 0; i < kMaxSlots; i++) {
        const Slot &e = slots_[i];
        if (e.copy && !e.orphan) {
            held++;
            heldBytes += e.bytes;
        }
    }
    phx_os_mutex_unlock(umaLock);
    held_ = held;
    phx::atomic_store_i64(&counters_.savedBos, static_cast<int64_t>(held));
    phx::atomic_store_i64(&counters_.savedBytes, static_cast<int64_t>(heldBytes));
    phx_os_log(os_, PHX_OS_LOG_INFO, "s4: %u high-UMA slot(s), %llu MiB saved into system memory",
               held, static_cast<unsigned long long>(heldBytes >> 20));
    return Status::Ok;
}

// ---- the restore ------------------------------------------------------------------------------------------
// The gfx adoptQueue(), before the hold ends: each saved range goes back into the carve-out and is flushed out of
// the CPU caches, so the GPU reads what was saved. On any failure the pool fails closed. Either way every copy is
// released afterwards: they were only needed until the data was back. Each copy is claimed under umaLock and
// released outside it, so a free that is still on its way (it passed its check before the hold) cannot take the
// entry away under this loop.
Status S4SaveRestore::restore() {
    phx_os_mutex * const umaLock = pool_->lock();
    uint32_t n = 0;
    bool ok = true;
    for (uint32_t i = 0; i < kMaxSlots && ok; i++) {
        Slot &e = slots_[i];
        phx_os_mem *copy = nullptr;
        uint64_t offset = 0, len = 0;
        bool orphan = false;
        phx_os_mutex_lock(umaLock);
        copy = e.copy;   // claimed: dropBackups() below will not see it again
        e.copy = nullptr;
        orphan = e.orphan;
        offset = e.offset;
        len = e.bytes;
        phx_os_mutex_unlock(umaLock);
        if (!copy)
            continue;
        // An orphaned copy is not written back: the pool no longer has the slot, and nothing can be given it while
        // the hold lasts.
        bool restored = false;
        if (!orphan) {
            struct phx_os_mem_info info;
            restored = phx_os_mem_info(os_, copy, 0, &info) == 0 && info.kva &&
                       copyRange(offset, len, static_cast<uint8_t *>(info.kva), false) == Status::Ok;
            if (!restored)
                phx_os_log(os_, PHX_OS_LOG_ERROR, "s4: high-UMA slot %u could not be written back", i);
        }
        phx_os_mem_free(os_, copy);
        if (!restored && !orphan)
            ok = false;
        if (restored)
            n++;
    }
    dropBackups();
    // the hold ends
    phx_os_mutex_lock(umaLock);
    pool_->setSuspended(false);
    suspended_ = false;
    phx_os_mutex_unlock(umaLock);
    if (!ok)
        return failClosed();
    phx::atomic_store_i64(&counters_.restoredBos, static_cast<int64_t>(n));
    phx_os_log(os_, PHX_OS_LOG_INFO, "s4: %u high-UMA slot(s) restored", n);
    releaseDeferred();
    return Status::Ok;
}

// ---- the abort ---------------------------------------------------------------------------------------------
// debug.phx_s4_abort: the wake found the GPU still up, so the power was never lost. The carve-out still holds
// what it held, so nothing is restored; the copies are released, the hold ends, and the deferred releases go
// through. No register is read. No lock held across another call.
Status S4SaveRestore::abort() {
    dropBackups();
    phx_os_mutex * const umaLock = pool_->lock();
    phx_os_mutex_lock(umaLock);
    pool_->setSuspended(false);
    suspended_ = false;
    phx_os_mutex_unlock(umaLock);
    releaseDeferred();
    phx_os_log(os_, PHX_OS_LOG_INFO, "s4: sleep called off: hold released, nothing restored");
    return Status::Ok;
}

void S4SaveRestore::mirrorStats(uint32_t *entries, uint64_t *heldBytes) const {
    phx_os_mutex * const umaLock = pool_->lock();
    uint32_t n = 0;
    uint64_t b = 0;
    phx_os_mutex_lock(umaLock);
    for (uint32_t i = 0; i < kMaxSlots; i++) {
        const Slot &e = slots_[i];
        if (e.serial == 0) continue;
        n++;
        if (e.copy && !e.orphan) b += e.bytes;
    }
    phx_os_mutex_unlock(umaLock);
    if (entries) *entries = n;
    if (heldBytes) *heldBytes = b;
}

} // namespace phx::mm
} // namespace phx
