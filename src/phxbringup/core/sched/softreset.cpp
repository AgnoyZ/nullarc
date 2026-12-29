// SPDX-License-Identifier: MIT
// sched/softreset.cpp — recovering a queue the kills did not free, and what a caller learns of it.
//
// The pinned driver has no reset: once both of hangCheck's kills have run and the fence still does not move, the
// queue is wedged until the driver is reloaded. softReset() drops the work that will never finish AND proves the
// restarted ring is alive again (Item 265):
//
//   1. Under gpuLock, BEFORE the hardware callback: if nothing was captured yet, the oldest unfinished submission
//      of the first stuck queue is snapshotted -- the reset is about to erase exactly that evidence.
//   2. Ops::softReset -- the IP layer's reset (ip::Device::softReset and the GFX11 hardware recovery sequence),
//      with NO lock held: the blocks take their own leaf locks, as killWaves takes the RLC lock. Its Status and the
//      RingRestart plan it returns are the hardware's verdict: a non-Ok status latches deviceLost and is returned.
//   3. Under gpuLock: every submission still in flight is reported lost, each queue restarts from the plan's write
//      pointer (0 = empty ring; a reset that re-emitted the GFX clear-state preamble keeps that prefix), the fence
//      is set to the newest sequence, and `generation` is bumped. resetInProgress gates every submit until the
//      probe is over.
//   4. With NO lock held: the liveness probe. A NOP + RELEASE_MEM fence probe is written on each restarted ring,
//      the doorbell is rung and the fence is polled for kProbeMagic for at most probeTimeoutMs. A ring that does
//      not retire it is NOT reported as recovered: deviceLost latches (ProbeTimeout) and softReset returns Timeout.
//   5. Under gpuLock: the probe packets are scrubbed, the scheduler's fence value is published again and
//      resetInProgress clears.
//
// What that gives a caller: a Ticket taken before the reset reports Faulted (its work was lost, it did not
// finish), a Ticket that finished before the reset stays Ok (the lost range is exact), and every waiter on
// retired() is released, because nothing older than the newest sequence is running any more. A ticket from a
// reset/lost generation is NEVER reported Ok by the fence: result()/resultLockFree() answer Faulted for it, and
// once deviceLost is latched every unfinished ticket (of any generation) answers Faulted instead of Busy forever.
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
        if (__atomic_load_n(&generation, __ATOMIC_ACQUIRE) == gen) {
            if (r >= t.seq) return Status::Ok;
            // Item 265: a latched device-lost never promises completion: unfinished work is Faulted, not Busy.
            return __atomic_load_n(&deviceLost, __ATOMIC_ACQUIRE) != 0 ? Status::Faulted : Status::Busy;
        }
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
    if (retired() >= t.seq) return Status::Ok;
    return __atomic_load_n(&deviceLost, __ATOMIC_ACQUIRE) != 0 ? Status::Faulted : Status::Busy;
}

Status Scheduler::resultLockFree(const Ticket &t) const {
    if (t.seq == 0) return Status::BadArgument;
    const uint32_t gen = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
    if (gen != t.generation) return Status::StaleHandle;
    const uint64_t r = retired();
    // Same generation/fence ordering check as result(): a reset that ran while we sampled retired() must not
    // let a lost ticket of the previous generation report Ok from the newly published fence.
    if (__atomic_load_n(&generation, __ATOMIC_ACQUIRE) != gen) return Status::StaleHandle;
    if (r >= t.seq) return Status::Ok;
    return __atomic_load_n(&deviceLost, __ATOMIC_ACQUIRE) != 0 ? Status::Faulted : Status::Busy;
}

bool Scheduler::lostSeq(uint64_t seq) {
    if (!seq || !gpuLock) return false;
    bool found = false;
    phx_os_mutex_lock(gpuLock);
    for (uint32_t i = 0; i < lostCount && i < kLostHistory; i++)
        if (seq >= lost[i].lo && seq <= lost[i].hi) { found = true; break; }
    phx_os_mutex_unlock(gpuLock);
    return found;
}

Status Scheduler::wait(const Ticket &t, uint64_t timeoutNs) {
    const uint64_t start = os ? phx_os_time_ns(os) : 0;
    for (;;) {
        const Status r = result(t);
        if (r != Status::Busy) return r;
        const uint64_t elapsed = phx_os_time_ns(os) - start;
        if (timeoutNs && elapsed >= timeoutNs) return Status::Busy;
        const uint64_t ep = progressEpochRead();
        (void)waitForProgress(ep, timeoutNs ? timeoutNs - elapsed : 0);
    }
}

Status Scheduler::waitForProgress(uint64_t sinceEpoch, uint64_t timeoutNs) {
    if (!os || !gpuLock) return Status::NotReady;
    phx_os_mutex_lock(gpuLock);
    if (deviceLostLatch()) { phx_os_mutex_unlock(gpuLock); return Status::Faulted; }
    if (progressEpochRead() != sinceEpoch) { phx_os_mutex_unlock(gpuLock); return Status::Ok; }
    const uint64_t slice = timeoutNs == 0 || timeoutNs > kWaitSliceNs ? kWaitSliceNs : timeoutNs;
    const int timed = phx_os_mutex_sleep(gpuLock, this, slice);
    phx_os_mutex_unlock(gpuLock);
    return timed ? Status::Busy : Status::Ok;
}

void Scheduler::latchDeviceLostLocked(DeviceLostReason why) {
    if (__atomic_load_n(&deviceLost, __ATOMIC_RELAXED) != 0) return;
    __atomic_store_n(&deviceLostReason, static_cast<uint32_t>(why), __ATOMIC_RELAXED);
    __atomic_store_n(&deviceLost, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&progressEpoch, 1ull, __ATOMIC_ACQ_REL);
    captureFaultLocked(FaultReason::DeviceLost, 0xffffffffu, 0, 0, 0);
    phx_os_mutex_wake(gpuLock, this);
}

// One queue, under gpuLock: its unfinished range goes into the lost history, and it restarts from the plan.
void Scheduler::restartQueue(Queue &c, uint32_t lostGen, uint64_t nowNs, const RingRestart &rr) {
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
                if (dec.context_banned && !isCtxCompositorLocked(recoveryClass.guilty_ctx_id))
                    recordPidQuarantineLocked(dec.guilty_pid, PHX_CTX_ROLE_APP, static_cast<uint32_t>(FaultReason::SoftReset), nowNs);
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
    c.wptr = rr.wptr;
    c.doneEnd = 0;
    for (uint32_t i = 0; i < kDepth; i++) {
        histStore(&c.fseq[i], 0); c.fend[i] = 0; c.fvmid[i] = 0; c.fctx[i] = 0; c.fgen[i] = 0; c.fpid[i] = 0;
        c.fibVa[i] = 0; c.fibDw[i] = 0;
        c.fSubmitNs[i] = 0; c.fHasTs[i] = 0;
    }
    // the ring itself is restarted too: the packets a CP re-reading from the old wptr would execute again are gone.
    // A reset that re-programmed the ring (the GFX clear-state preamble) owns the prefix [0, keepPrefixDw); the
    // rest is zeroed. (Plain stores: the ring is BAR0 memory, written under gpuLock exactly as submit writes it; the
    // WC drain below publishes them.)
    volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(aper->fb + c.ringOff);
    for (uint32_t i = rr.keepPrefixDw; i < c.ringDw; i++) ring[i] = 0;
    if (c.wbOff) {
        // The writeback says where the CP's write pointer is: the plan's wptr (0 for an empty ring, the end of the
        // preamble otherwise). A reader of the writeback never sees a wptr from before the reset.
        volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(aper->fb + c.wbOff + kWbWptrOff);
        __atomic_store_n(&wb[0], static_cast<uint32_t>(c.wptr), __ATOMIC_RELEASE);
        __atomic_store_n(&wb[1], static_cast<uint32_t>(c.wptr >> 32), __ATOMIC_RELEASE);
    }
    // the fence says everything is finished: every waiter on retired() is released. (result()/resultLockFree()
    // answer Faulted for the tickets the lost[] ranges name: this fence value is a generation barrier, never a
    // completion claim for dropped pre-reset work.)
    const uint64_t nowSeq = __atomic_load_n(&gSeq, __ATOMIC_ACQUIRE);
    writeFence(c, nowSeq);
    c.lastDone = nowSeq;
    c.killedSeq = 0;
    c.killedCtx = 0;
    c.killedAll = false;
    c.resets++;
}

// The post-reset liveness probe on one restarted queue. Emission and cleanup run under gpuLock; the poll runs with
// no lock held (it sleeps), while resetInProgress keeps submits away from the ring.
bool Scheduler::probeQueue(Queue &c) {
    const uint64_t t0 = phx_os_time_ns(os);
    // The probe goes right after the plan's write pointer. If the ring tail cannot hold it (never true for the
    // adopted geometries: 10 dwords + the 16 reserved ones), the probe wraps to slot 0.
    uint64_t pw = c.wptr;
    if (pw + kProbeDwords + kRingKeepDw > c.ringDw) pw = 0;
    const uint64_t fenceMc = mcBase + c.fenceOff;
    volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(aper->fb + c.ringOff);
    phx_os_mutex_lock(gpuLock);
    {
        const uint32_t mask = c.ringDw - 1u;
        auto put = [&](uint32_t idx, uint32_t v) { ring[(static_cast<uint32_t>(pw) + idx) & mask] = v; };
        put(0, kP3Nop);
        put(1, 0u);
        put(2, kP3ReleaseMem);
        put(3, kFenceGcr);
        put(4, kFenceDataSel);
        put(5, static_cast<uint32_t>(fenceMc));
        put(6, static_cast<uint32_t>(fenceMc >> 32));
        put(7, static_cast<uint32_t>(kProbeMagic));
        put(8, static_cast<uint32_t>(kProbeMagic >> 32));
        put(9, 0u);
        c.wptr = pw + kProbeDwords;
        if (c.wbOff) {
            volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(aper->fb + c.wbOff + kWbWptrOff);
            wb[0] = static_cast<uint32_t>(c.wptr);
            wb[1] = static_cast<uint32_t>(c.wptr >> 32);
        }
        // The live gpuSubmit drain, in the same order: sfence, ring-base read-back, HDP flush, wptr shadow, drain,
        // mfence, doorbell.
        atomic_sfence();
        (void)*ringBase(c);
        hdpFlush(os);
        (void)ring[(static_cast<uint32_t>(pw) + 0u) & mask];
        hdpFlush(os);
        atomic_mfence();
        __atomic_store_n(reinterpret_cast<volatile uint64_t *>(aper->doorbell + c.dbByte), c.wptr, __ATOMIC_RELEASE);
    }
    phx_os_mutex_unlock(gpuLock);
    if (ops.probeArm) ops.probeArm(ops.ctx, qiOf(c), c.fenceOff);

    bool ok = false;
    const uint64_t deadline = t0 + static_cast<uint64_t>(probeTimeoutMs) * 1000000ull;
    for (;;) {
        if (queueFence(c) == kProbeMagic) { ok = true; break; }
        if (probeTimeoutMs == 0 || phx_os_time_ns(os) >= deadline) break;
        phx_os_sleep_us(os, 1000);   // yields; no lock is held
    }

    phx_os_mutex_lock(gpuLock);
    {
        // Scrub the probe packets behind the CP's read pointer and publish the scheduler's fence value again: the
        // probe's magic belongs to no sequence the caller was ever given. wptr stays after the probe (the CP's rptr
        // is there now); a rewound wptr would desynchronise the ring.
        const uint32_t mask = c.ringDw - 1u;
        for (uint32_t i = 0; i < kProbeDwords; i++)
            ring[(static_cast<uint32_t>(pw) + i) & mask] = 0;
        const uint64_t nowSeq = __atomic_load_n(&gSeq, __ATOMIC_ACQUIRE);
        writeFence(c, nowSeq);
        c.lastDone = nowSeq;
        hdpFlush(os);
    }
    phx_os_mutex_unlock(gpuLock);
    if (ok) atomic_add_i32(&probePasses, 1);
    else atomic_add_i32(&probeFailures, 1);
    return ok;
}

Status Scheduler::softReset() {
    if (!os || !aper || !gpuLock) return Status::NotReady;
    // A latched device-lost is terminal until the driver is reloaded: never reset a device already proven dead.
    if (__atomic_load_n(&deviceLost, __ATOMIC_ACQUIRE) != 0) return Status::Faulted;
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
    // 2. the hardware, with no lock held: the IP layer's reset + GFX11 recovery (MES queue reset / GRBM soft reset,
    //    GCVM fault clear, TLB flush, clear-state preamble) and the restart plan it prepared.
    ResetPlan plan{};
    const Status hw = ops.softReset(ops.ctx, &plan);
    // 3. the scheduler's view, under gpuLock
    phx_os_mutex_lock(gpuLock);
    const uint64_t now = phx_os_time_ns(os);
    atomic_add_i32(&resetAttempts, 1);
    __atomic_store_n(&lastResetHwStatus, static_cast<int32_t>(hw), __ATOMIC_RELAXED);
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
        RingRestart rr = plan.q[k];
        // Sanitize what the callback returned: a plan can keep a prefix and continue at a wptr, never past the ring.
        if (rr.keepPrefixDw > c.ringDw) rr.keepPrefixDw = 0;
        if (rr.wptr >= c.ringDw) rr.wptr = 0;
        if (rr.keepPrefixDw > rr.wptr) rr.keepPrefixDw = static_cast<uint32_t>(rr.wptr);
        restartQueue(c, lostGen, now, rr);
        c.lastProgress = now;
    }
    for (uint32_t k = 0; k < kQueues; k++) q[k].generation = gen;
    __atomic_add_fetch(&progressEpoch, 1ull, __ATOMIC_ACQ_REL);
    phx_os_mutex_wake(gpuLock, this);
    // Bounded reset retries: a reset that keeps hang-checking again inside the window is not recovering anything;
    // the watchdog's stage 3 turns this counter into a deviceLost latch instead of another reset.
    const uint64_t winNs = static_cast<uint64_t>(resetRetryWindowMs) * 1000000ull;
    if (resetsInWindow == 0 || now < resetWindowStartNs || now - resetWindowStartNs >= winNs) {
        resetWindowStartNs = now;
        resetsInWindow = 0;
    }
    resetsInWindow++;
    if (hw != Status::Ok) {
        atomic_add_i32(&resetFailures, 1);
        latchDeviceLostLocked(DeviceLostReason::ResetCallbackFailed);
    } else {
        __atomic_store_n(&resetInProgress, 1u, __ATOMIC_RELEASE);
    }
    hdpFlush(os);
    phx_os_mutex_unlock(gpuLock);
    if (hw != Status::Ok) {
        phx_os_log(os, PHX_OS_LOG_ERROR,
                   "sched: soft reset hardware callback failed (%d); device lost latched (attempt %d)",
                   static_cast<int>(hw), __atomic_load_n(&resetAttempts, __ATOMIC_RELAXED));
        return hw;
    }
    // 4. Liveness probe: prove the restarted hardware actually retires a packet before calling this a success.
    bool probeOk = true;
    uint32_t slowestMs = 0;
    for (uint32_t k = 0; k < kQueues; k++) {
        Queue &c = q[k];
        if (!isReady(c)) continue;
        const uint64_t pt0 = phx_os_time_ns(os);
        const bool ok = probeQueue(c);
        const uint32_t ms = static_cast<uint32_t>((phx_os_time_ns(os) - pt0) / 1000000ull);
        if (ms > slowestMs) slowestMs = ms;
        if (!ok) probeOk = false;
    }
    __atomic_store_n(&lastProbeMs, slowestMs, __ATOMIC_RELAXED);
    // 5. publish the verdict
    phx_os_mutex_lock(gpuLock);
    if (!probeOk) latchDeviceLostLocked(DeviceLostReason::ProbeTimeout);
    __atomic_store_n(&resetInProgress, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&progressEpoch, 1ull, __ATOMIC_ACQ_REL);
    phx_os_mutex_wake(gpuLock, this);
    hdpFlush(os);
    phx_os_mutex_unlock(gpuLock);
    if (!probeOk) {
        phx_os_log(os, PHX_OS_LOG_ERROR,
                   "sched: soft reset liveness probe FAILED after %u ms; device lost latched (no reset loop)",
                   slowestMs);
        return Status::Timeout;
    }
    atomic_add_i32(&softResets, 1);
    phx_os_log(os, PHX_OS_LOG_INFO, "sched: soft reset ok: probe retired in %u ms (attempt %d, generation %u)",
               slowestMs, __atomic_load_n(&resetAttempts, __ATOMIC_RELAXED), gen);
    return Status::Ok;
}

} // namespace phx::sched
} // namespace phx
