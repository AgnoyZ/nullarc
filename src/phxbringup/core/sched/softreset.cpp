// SPDX-License-Identifier: MIT
// sched/softreset.cpp — recovering a queue the kills did not free, and what a caller learns of it.
//
// The pinned driver has no reset: once both of hangCheck's kills have run and the fence still does not move, the
// queue is wedged until the driver is reloaded. softReset() drops the work that will never finish:
//
//   1. Under gpuLock, BEFORE the hardware callback: if nothing was captured yet, the oldest unfinished submission
//      of the first stuck queue is snapshotted -- the reset is about to erase exactly that evidence.
//   2. Ops::softReset -- the IP layer's reset (ip::Device::softReset), with NO lock held: the blocks take their
//      own leaf locks, as killWaves takes the RLC lock.
//   3. Under gpuLock: every submission still in flight is reported lost, each queue restarts empty with its fence
//      at the newest sequence, and `generation` is bumped.
//
// What that gives a caller: a Ticket taken before the reset reports Faulted (its work was lost, it did not
// finish), and every waiter on retired() is released, because nothing older than the newest sequence is running
// any more. Without the generation, a lost submission would be Busy forever.
#include "phx_sched.h"

namespace phx {
namespace sched {

void Scheduler::rememberLost(uint64_t lo, uint64_t hi, uint32_t lostGen) {
    if (lostCount == kLostHistory) {   // full: forget the oldest
        lostEvicted = true;            // ... and remember WHOSE it was: the count alone cannot say
        if (lost[0].generation > lostEvictedGen) lostEvictedGen = lost[0].generation;
        for (uint32_t i = 1; i < kLostHistory; i++) lost[i - 1] = lost[i];
        lostCount--;
    }
    // Tag with the generation the lost tickets carry (the one before this reset), not the already-bumped live
    // generation. Under gpuLock.
    lost[lostCount++] = Lost{lo, hi, lostGen};
}

Status Scheduler::result(const Ticket &t) const {
    if (t.seq == 0) return Status::BadArgument;
    // Hot path: a ticket of the LIVE generation is decided by the fence alone. Double-check `generation` after
    // reading retired(): a reset bumps generation BEFORE it restarts the rings/writes the new fence, so either
    // the generation stayed constant (the reset has not published anything yet -> the fence answer is valid) or
    // the recheck sees the bump and falls into the cold path below. Without the recheck, a reset landing between
    // the generation load and retired() could make a lost ticket read the restarted fence as "Ok".
    const uint32_t gen = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
    if (gen == t.generation) {
        const uint64_t r = retired();
        if (__atomic_load_n(&generation, __ATOMIC_ACQUIRE) == gen)
            return r >= t.seq ? Status::Ok : Status::Busy;
    }
    // COLD path, and the only one that touches the lost history. rememberLost() appends under gpuLock and
    // SHIFTS the array when it is full, so reading lost[] / lostCount / the eviction watermark without the
    // lock would race with a reset landing right now. The caller holds no lock (wait() sleeps and retries
    // outside it), so take it here: the hot gen == t.generation path above stays lock-free.
    phx_os_mutex_lock(gpuLock);
    const uint32_t genLocked = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < lostCount && i < kLostHistory; i++)
        if (lost[i].generation == t.generation && t.seq >= lost[i].lo && t.seq <= lost[i].hi) {
            phx_os_mutex_unlock(gpuLock);
            return Status::Faulted;
        }
    // No range matches. Either the distance is beyond the whole history, or this ticket's generation had a
    // range EVICTED -- which the distance alone does not show, since a dual-queue reset records two ranges
    // per generation. Either way the answer is unknown, and unknown must never read as finished: the reset
    // moved every fence to the newest sequence, so falling through would report Ok for work that never ran.
    const bool stale = (genLocked - t.generation >= kLostHistory) ||
                       (lostEvicted && t.generation <= lostEvictedGen);
    phx_os_mutex_unlock(gpuLock);
    if (stale) return Status::StaleHandle;
    // Not lost: then the fence decides. A ticket taken before a reset that is in no lost range retired before
    // the reset took the lock, and its sequence is <= the reset's fence.
    return retired() >= t.seq ? Status::Ok : Status::Busy;
}

Status Scheduler::resultLockFree(const Ticket &t) const {
    if (t.seq == 0) return Status::BadArgument;
    const uint32_t gen = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
    if (gen != t.generation) return Status::StaleHandle;
    const uint64_t r = retired();
    // Same generation/fence ordering check as result(): a reset that ran while we sampled retired() must not
    // let a lost ticket of the previous generation report Ok from the newly published fence.
    if (__atomic_load_n(&generation, __ATOMIC_ACQUIRE) != gen) return Status::StaleHandle;
    return r >= t.seq ? Status::Ok : Status::Busy;
}

Status Scheduler::wait(const Ticket &t, uint64_t timeoutNs) {
    const uint64_t start = os ? phx_os_time_ns(os) : 0;
    for (;;) {
        const Status r = result(t);
        if (r != Status::Busy) return r;
        if (timeoutNs && phx_os_time_ns(os) - start >= timeoutNs) return Status::Busy;
        phx_os_sleep_us(os, 1000);   // may block: never under a mutex
    }
}

// One queue, under gpuLock: its unfinished range goes into the lost history, and it restarts empty.
void Scheduler::restartQueue(Queue &c, uint32_t lostGen, uint64_t nowNs) {
    if (!isReady(c)) return;
    if (c.tail != c.head) {
        // The fence's last value is what the GPU finished before the reset: entries at or below it are DONE even if
        // the retire thread has not popped them yet. They must stay Ok -- their ticket may be waited on after the
        // reset -- so the lost history starts at the first entry above the fence. Announcing a finished submission
        // would turn completed work into a false Faulted, which is exactly what a reset must not do.
        const uint64_t done = queueFence(c);
        uint32_t first = c.head;
        while (first != c.tail && histLoad(&c.fseq[first & (kDepth - 1)]) <= done) first++;
        if (first != c.tail) {
            classifyQueueLocked(c, done, true);
            if (recoveryClass.found_guilty && recoveryClass.guilty_ctx_id != 0u &&
                isCtxRegisteredLocked(recoveryClass.guilty_ctx_id)) {
                phx_recovery_decision_t dec{};
                (void)phx_ctx_recovery_on_event(&recovery, recoveryClass.guilty_ctx_id,
                                                recoveryClass.guilty_vmid,
                                                PHX_HANG_EVENT_QUEUE_RESET_FAIL, nowNs, &dec);
                __atomic_store_n(&recoveryFailClosed, recovery.fail_closed ? 1u : 0u, __ATOMIC_RELEASE);
            }
            const uint32_t firstSlot = first & (kDepth - 1), lastSlot = (c.tail - 1) & (kDepth - 1);
            const uint64_t lo = histLoad(&c.fseq[firstSlot]), hi = histLoad(&c.fseq[lastSlot]);
            rememberLost(lo, hi, lostGen);
            if (ops.lost) {
                // in sequence order, oldest first
                for (uint32_t i = first; i != c.tail; i++)
                    ops.lost(ops.ctx, histLoad(&c.fseq[i & (kDepth - 1)]), c.fpid[i & (kDepth - 1)]);
            }
            atomic_add_i32(&lostSubmits, static_cast<int32_t>(c.tail - first));
        }
    }
    __atomic_store_n(&c.head, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&c.tail, 0u, __ATOMIC_RELEASE);
    c.wptr = 0;
    c.doneEnd = 0;
    for (uint32_t i = 0; i < kDepth; i++) {
        histStore(&c.fseq[i], 0); c.fend[i] = 0; c.fvmid[i] = 0; c.fctx[i] = 0; c.fgen[i] = 0; c.fpid[i] = 0;
        c.fSubmitNs[i] = 0; c.fHasTs[i] = 0;
    }
    // the ring itself is restarted too: the packets a CP re-reading from 0 would execute again are gone, and the
    // writeback says 0 -- a reader of the writeback never sees a wptr from before the reset. (Plain stores: the
    // ring is BAR0 memory, written under gpuLock exactly as submit writes it; the WC drain below publishes them.)
    volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(aper->fb + c.ringOff);
    for (uint32_t i = 0; i < c.ringDw; i++) ring[i] = 0;
    if (c.wbOff) {
        volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(aper->fb + c.wbOff + kWbWptrOff);
        __atomic_store_n(&wb[0], 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&wb[1], 0u, __ATOMIC_RELEASE);
    }
    // the fence says everything is finished: every waiter on retired() is released
    const uint64_t nowSeq = __atomic_load_n(&gSeq, __ATOMIC_ACQUIRE);
    writeFence(c, nowSeq);
    c.lastDone = nowSeq;
    c.killedSeq = 0;
    c.killedCtx = 0;
    c.killedAll = false;
    c.resets++;
}

Status Scheduler::softReset() {
    if (!os || !aper || !gpuLock) return Status::NotReady;
    // 1. The snapshot, BEFORE the hardware callback. A direct reset, or a watchdog configuration that skipped
    //    stage 1, still records what it is about to erase while the history is exactly what the reset will drop;
    //    captureFaultLocked is a no-op when an earlier (stage 1) capture already holds the evidence. Same gpuLock
    //    scope as the restart below -- no lock is held across the callback (baseline reset lock scope).
    phx_os_mutex_lock(gpuLock);
    for (uint32_t k = 0; k < kQueues; k++) {
        Queue &c = q[k];
        if (!isReady(c)) continue;
        const uint64_t done = queueFence(c);
        bool inFlight = false;
        for (uint32_t i = c.head; i != c.tail; i++)
            if (histLoad(&c.fseq[i & (kDepth - 1)]) > done) { inFlight = true; break; }
        if (inFlight) { captureFaultLocked(FaultReason::SoftReset, k, 0, 0, 0); break; }
    }
    phx_os_mutex_unlock(gpuLock);
    // 2. the hardware, with no lock held
    ops.softReset(ops.ctx);
    // 3. the scheduler's view, under gpuLock
    phx_os_mutex_lock(gpuLock);
    const uint64_t now = phx_os_time_ns(os);
    // Bump the generation BEFORE any queue fence is republished. A lock-free reader that loaded the old
    // generation and then samples retired() can otherwise observe the restarted fence while its generation
    // recheck still sees the old value (the old code bumped last); with the bump first, every observer of the
    // restarted fence either sees the new generation or catches the change in its post-retired recheck. Readers
    // that take the cold path block on gpuLock until the lost ranges below are recorded.
    const uint32_t gen = __atomic_add_fetch(&generation, 1u, __ATOMIC_ACQ_REL);
    const uint32_t lostGen = gen - 1u;
    for (uint32_t k = 0; k < kQueues; k++) {
        Queue &c = q[k];
        if (!isReady(c)) continue;
        restartQueue(c, lostGen, now);
        c.lastProgress = now;
    }
    for (uint32_t k = 0; k < kQueues; k++) q[k].generation = gen;
    hdpFlush(os);
    phx_os_mutex_unlock(gpuLock);
    atomic_add_i32(&softResets, 1);
    return Status::Ok;
}

} // namespace phx::sched
} // namespace phx
