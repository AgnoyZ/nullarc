// SPDX-License-Identifier: MIT
// bo_fence_retire.cpp — a BO is freed only once the GPU is done with it (faithful port of upstream PR #18,
// tools/upstream34_layout/bo_fence_retire.py: Zombie / kMaxZombies / kZombieBatch, gpuBusy, deferZombie,
// reapZombies, and the clientClose drain), as members of phx::mm::BoTable.
//
// Why: doBoFree() released a BO's backing the moment the client freed it. A submission still in flight that reads
// or writes that BO then lands in pages the kernel had already handed to someone else (and the L2's write-backs
// land there after the fence). amdgpu keeps a BO until its fences signal; this does the same: the BO's GPU
// mappings are dropped at once (map slots, PTEs, TLB), its backing is held on a zombie list until
// gpuRetired() >= the client's lastSeq, and only then released.
//
// Locking: lock_ is the client lock (rank Client). gpuRetired() is a lock-free reader and unmap takes only the
// GPU lock, so both may be called under the client lock. mem_free and umaFree may sleep, so the reaper pops a
// bounded batch (kZombieBatch = 32) under the lock, drops it, releases the batch outside the lock, and repeats:
// no 1024-entry array on the kernel stack (G4: -Wframe-larger-than=1024), no sleep under the client lock.
#include "phx_mm.h"
#include "mm/wired_budget.h"
#include "mm/uma_pool.h"

namespace phx {
namespace mm {

// BoTable::gpuBusy(seq) is the inline in phx_mm.h: a ready GPU whose retired sequence is behind lastSeq.

// Holds a freed BO's backing until the GPU retires seq. False when the list is full (the caller then reaps, and
// gives up only if the GPU is stuck). lock_ held; the bounded wait is done with the lock dropped, as the live code.
bool BoTable::deferZombie(const Bo &freed, uint64_t seq) {
    if (nZombies_ == kMaxZombies) {
        reapLocked(false);
        if (nZombies_ < kMaxZombies) goto append;
        for (int i = 0; i < 2000 && nZombies_ == kMaxZombies; i++) {
            unlock();
            phx_os_sleep_us(os_, 1000);   // IOSleep(1): may not run under the client lock
            lock();
            reapLocked(false);
        }
        if (nZombies_ == kMaxZombies)
            return false;
    }
append:
    zq_[nZombies_].bo = freed;
    zq_[nZombies_].seq = seq;
    nZombies_++;
    phx::atomic_fetch_add_i32(&deferredCount, 1);   // debug.phx_bo_deferred (this client)
    if (counters_) phx::atomic_fetch_add_i32(&counters_->deferred, 1);
    return true;
}

// Releases the deferred BOs the GPU is done with (all of them when all is set). A batch is moved out under the
// lock and released outside it: mem_free and umaFree may sleep (umaFree waits, bounded, for the GPU).
// lock_ held on entry and on return.
void BoTable::reapLocked(bool all) {
    for (;;) {
        const uint64_t done = (gpu_ && gpu_->gpuReady()) ? gpu_->gpuRetired() : ~0ull;
        Zombie batch[kZombieBatch];
        uint32_t n = 0;
        for (uint32_t i = 0; i < nZombies_ && n < kZombieBatch; i++) {
            if (!all && zq_[i].seq > done)
                continue;
            batch[n++] = zq_[i];
            zq_[i--] = zq_[--nZombies_];   // swap-remove: the list stays compact, order is not relied on
        }
        if (!n)
            return;
        unlock();
        for (uint32_t i = 0; i < n; i++)
            releaseBacking(batch[i].bo);
        lock();
        if (nZombies_)
            continue;
        return;
    }
}

void BoTable::reap(bool all) {
    lock();
    reapLocked(all);
    unlock();
}

// The sched retire path (and WAITSEQ): reaps whatever the GPU has retired; returns the zombies left. Takes lock_.
uint32_t BoTable::reapRetired(uint64_t retiredSeq) {
    (void)retiredSeq;   // the GPU's own retired counter is the source of truth, read under the lock in reapLocked
    lock();
    reapLocked(false);
    const uint32_t left = nZombies_;
    unlock();
    return left;
}

// clientClose: the VMID has been torn down first (closingVmid/closingSeq, the UMA staging's order), so the GPU is
// past every submission of this client by the time this runs. Counts a close that still had work running after
// vmidFree's bounded wait (debug.phx_bo_close_busy), drains the zombies, then every live Bo: unmap, settle its
// pool, release the backing outside the lock, in bounded batches. Leaves 0 live / 0 zombie / every slot free.
void BoTable::closeAll() {
    lock();
    if (gpu_ && gpu_->gpuReady() && gpu_->gpuRetired() < lastSeq_) {
        phx::atomic_fetch_add_i32(&closeBusyCount, 1);
        if (counters_) phx::atomic_fetch_add_i32(&counters_->closeBusy, 1);
    }
    reapLocked(true);
    Bo pending[kZombieBatch];
    uint32_t n = 0;
    for (uint32_t h = 1; h < kMaxBos; h++) {
        Bo &b = bos_[h];
        if (!b.live())
            continue;
        unmapAllLocked(h, &b);
        if (b.backing == Backing::Uma)
            umaUsed_ = umaUsed_ >= b.size ? umaUsed_ - b.size : 0;
        else if (b.backing == Backing::Host)
            hostUsed_ = hostUsed_ >= b.size ? hostUsed_ - b.size : 0;
        else if (b.backing == Backing::Shared) {
            sharedUsed_ = sharedUsed_ >= b.size ? sharedUsed_ - b.size : 0;
            if (sharedBos_) sharedBos_--;
        }
        else if (b.domain == 2)
            gttUsed_ = gttUsed_ >= b.size ? gttUsed_ - b.size : 0;
        else if (b.bits & kPlacedHiPool)
            hiUsed_ = hiUsed_ >= b.size ? hiUsed_ - b.size : 0;
        else
            visUsed_ = visUsed_ >= b.size ? visUsed_ - b.size : 0;
        pending[n++] = b;
        b = Bo{}; liveBos_--; putFreeSlotLocked(h);
        if (n == kZombieBatch) {
            unlock();
            for (uint32_t i = 0; i < n; i++)
                releaseBacking(pending[i]);
            lock();
            n = 0;
        }
    }
    unlock();
    for (uint32_t i = 0; i < n; i++)
        releaseBacking(pending[i]);
}

} // namespace phx::mm
} // namespace phx
