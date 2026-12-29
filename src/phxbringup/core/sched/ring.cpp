// SPDX-License-Identifier: MIT
// sched/ring.cpp — queue adoption, the fence, the lock-free reader and the retirement that pops the history.
// A port of the live PhxBringup.cpp's adoptQueue / queueFence / gpuRetired / retireQueueLocked.
#include "phx_sched.h"

namespace phx {
namespace sched {

static bool rangesOverlap(uint64_t aLo, uint64_t aHi, uint64_t bLo, uint64_t bHi) {
    return aLo < bHi && bLo < aHi;
}


// ---- init ----------------------------------------------------------------------------------------------------------
Status Scheduler::init(phx_os_ctx *ctx, const Aperture *ap, uint64_t mc, phx_os_mutex *lock, vm::VmidLender *l,
                        const Ops &o) {
    if (!ctx || !ap || !lock || !l) return Status::BadArgument;
    if (!o.killWaves || !o.softReset) return Status::BadArgument;
    os = ctx; aper = ap; gpuLock = lock; lender = l; ops = o; mcBase = mc;
    for (uint32_t i = 0; i < kQueues; i++) clearQueue(q[i]);
    compositorReserveSlots = 8;
    compositorReserveDw = 128;
    normalClientMaxInFlight = 32;
    allowNormalFallbackToGfx = true;
    submitWaitSliceNs = kWaitSliceNs;
    __atomic_store_n(&compositorWaiting, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&spaceWaiters, 0u, __ATOMIC_RELEASE);
    fairness = SchedFairnessStats{};
    for (uint32_t i = 0; i < kLostHistory; i++) lost[i] = Lost{};
    lostCount = 0; lostEvicted = false; lostEvictedGen = 0;
    __atomic_store_n(&generation, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&gNext, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&lastRetired, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&progressEpoch, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&softResets, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&lostSubmits, 0, __ATOMIC_RELAXED);
    // The retained snapshot and its separate publication word: both are member state that a re-init (tests, a
    // reload) must clear, or a previous boot's fault would read as this one's.
    fault = Fault{};
    __atomic_store_n(&faultPublished, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&clientWaitTimeouts, 0, __ATOMIC_RELAXED);
    lastWaitTimeout = WaitTimeout{};
    // Item 265: a re-init is a fresh device view (tests, a reload): clear the device-lost latch and reset counters.
    __atomic_store_n(&deviceLost, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&deviceLostReason, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&resetInProgress, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&resetAttempts, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&probePasses, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&probeFailures, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&resetFailures, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&resetRetryCapHits, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&lastProbeMs, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&lastResetHwStatus, 0, __ATOMIC_RELAXED);
    resetWindowStartNs = 0; resetsInWindow = 0;
    __atomic_store_n(&deviceLostLogged, 0u, __ATOMIC_RELAXED);
    (void)phx_ctx_recovery_init(&recovery, nullptr);
    for (uint32_t i = 0; i < kDepth; i++) recoveryBatch[i] = phx_batch_submission_t{};
    recoveryClass = phx_batch_classification_t{};
    __atomic_store_n(&recoveryFailClosed, 0u, __ATOMIC_RELEASE);
    return Status::Ok;
}

void Scheduler::clearQueue(Queue &c) {
    // The fields a reader may look at without the lock are written through the atomic helpers.
    c.ready = 0;
    c.gfx = false; c.ringOff = c.ringDw = c.wbOff = c.fenceOff = c.tsOff = 0;
    c.dbByte = c.wptr = c.doneEnd = 0;
    c.lastDone = c.lastProgress = 0; c.killedSeq = 0; c.killedCtx = 0; c.killedAll = false;
    c.generation = 0; c.resets = 0;
    for (uint32_t i = 0; i < kDepth; i++) {
        c.fseq[i] = 0; c.fend[i] = 0; c.fvmid[i] = 0; c.fctx[i] = 0; c.fgen[i] = 0; c.fpid[i] = 0;
        c.fibVa[i] = 0; c.fibDw[i] = 0;
        c.fSubmitNs[i] = 0; c.fHasTs[i] = 0;
    }
    c.head = 0; c.tail = 0;
}

// The live adoptQueue's timestamp window: with the fence 4 KiB aligned and 0x500 bytes left in the aperture,
// the 1 KiB at fence + 0x100 is this queue's timestamp buffer -- unless it overlaps this queue's ring or
// writeback, the other queue's ring / writeback / fence / timestamps. gpuLock held.
void Scheduler::takeTsWindow(Queue &c, uint64_t fence) {
    c.tsOff = 0;
    if ((fence & 0xFFFull) || fence + 0x500ull > aper->fbBytes) return;
    const uint64_t tsStart = fence + 0x100ull, tsEnd = tsStart + 0x400ull;
    const uint64_t ringEnd = c.ringOff + static_cast<uint64_t>(c.ringDw) * 4ull;
    bool overlap = rangesOverlap(tsStart, tsEnd, c.ringOff, ringEnd) || rangesOverlap(tsStart, tsEnd, c.wbOff, c.wbOff + 32ull);
    const Queue &p = q[qiOf(c) ^ 1u];
    if (isReady(p)) {
        const uint64_t pRingEnd = static_cast<uint64_t>(p.ringOff) + static_cast<uint64_t>(p.ringDw) * 4ull;
        overlap = overlap || rangesOverlap(tsStart, tsEnd, p.ringOff, pRingEnd) ||
                  rangesOverlap(tsStart, tsEnd, p.wbOff, p.wbOff + 32ull) ||
                  rangesOverlap(tsStart, tsEnd, p.fenceOff, p.fenceOff + 8ull) ||
                  (p.tsOff != 0 && rangesOverlap(tsStart, tsEnd, p.tsOff, p.tsOff + 0x400ull));
    }
    if (overlap) return;
    c.tsOff = static_cast<uint32_t>(tsStart);
    volatile uint64_t *tsBuf = reinterpret_cast<volatile uint64_t *>(aper->fb + c.tsOff);
    for (uint32_t ti = 0; ti < 128; ti++) tsBuf[ti] = 0;
}

// ---- adoption: the live adoptQueue ---------------------------------------------------------------------------------
Status Scheduler::adopt(uint32_t qi, uint64_t ringOff, uint64_t ringDw, uint64_t wbOff, uint64_t dbByte,
                        uint64_t wptr, uint64_t fenceOff) {
    if (!os || !aper) return Status::NotReady;
    if (qi >= kQueues) return Status::BadArgument;
    if (ringDw < 256 || ringDw > 65536 || (ringDw & (ringDw - 1)) || (ringOff & 0xFF) ||
        ringOff + ringDw * 4 > aper->fbBytes || (wbOff & 7) || wbOff + 32 > aper->fbBytes || (fenceOff & 7) ||
        fenceOff + 8 > aper->fbBytes || (dbByte & 7) || dbByte + 8 > aper->doorbellBytes)
        return Status::BadArgument;
    phx_os_mutex_lock(gpuLock);
    Queue &c = q[qi];
    // Once per boot, not once per call: a retried startup (phxboot re-running its queue step, a second client)
    // that names the SAME ring, writeback, doorbell and fence is already done -- re-clearing would silently drop
    // the live history and reinitialize an active queue. A DIFFERENT geometry on an adopted queue is refused:
    // adoption never reinitializes a queue the device may be driving.
    if (isReady(c)) {
        const bool same = (c.gfx == (qi == 1)) && c.ringOff == ringOff && c.ringDw == ringDw &&
                          c.wbOff == wbOff && c.fenceOff == fenceOff && c.dbByte == dbByte;
        phx_os_mutex_unlock(gpuLock);
        return same ? Status::Ok : Status::Busy;
    }
    clearQueue(c);
    c.gfx = qi == 1;
    c.ringOff = static_cast<uint32_t>(ringOff);
    c.ringDw = static_cast<uint32_t>(ringDw);
    c.wbOff = static_cast<uint32_t>(wbOff);
    c.fenceOff = static_cast<uint32_t>(fenceOff);
    c.dbByte = dbByte;
    c.wptr = c.doneEnd = wptr;
    c.generation = generation;
    takeTsWindow(c, fenceOff);
    // the fence says "everything up to the current sequence is finished"
    writeFence(c, __atomic_load_n(&gSeq, __ATOMIC_ACQUIRE));
    hdpFlush(os);
    c.ready = 1;
    phx_os_mutex_unlock(gpuLock);
    return Status::Ok;
}

// The 64-bit fence as two dwords, low first (the CP writes it with one RELEASE_MEM).
void Scheduler::writeFence(const Queue &c, uint64_t v) {
    volatile uint32_t *f = reinterpret_cast<volatile uint32_t *>(aper->fb + c.fenceOff);
    __atomic_store_n(&f[0], static_cast<uint32_t>(v), __ATOMIC_RELEASE);
    __atomic_store_n(&f[1], static_cast<uint32_t>(v >> 32), __ATOMIC_RELEASE);
}

// ---- the fence and the lock-free reader -----------------------------------------------------------------------------
uint64_t Scheduler::queueFence(const Queue &c) const {
    const volatile uint32_t *f = reinterpret_cast<const volatile uint32_t *>(aper->fb + c.fenceOff);
    const uint32_t hi = __atomic_load_n(&f[1], __ATOMIC_ACQUIRE);
    const uint32_t lo = __atomic_load_n(&f[0], __ATOMIC_ACQUIRE);
    return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
}

// Everything up to the returned sequence has finished: the oldest submission still running on any queue, minus
// one. Lock-free. An entry is written before `tail` moves past it, and a slot is reused only after `head` left
// it (kMaxOutstanding 63 of 64), so a reader that loaded `tail` never sees a slot being rewritten.
uint64_t Scheduler::retired() const {
    const uint64_t floor = __atomic_load_n(&lastRetired, __ATOMIC_ACQUIRE);
    uint64_t r = __atomic_load_n(&gSeq, __ATOMIC_ACQUIRE);
    for (uint32_t k = 0; k < kQueues; k++) {
        const Queue &c = q[k];
        if (!isReady(c)) continue;
        const uint64_t done = queueFence(c);
        // head FIRST (acquire: a slot below head may be reused, one at or above it is stable until we are past
        // it), then tail. Between the two loads entries may be retired or added: both only ever make the answer
        // smaller. A soft reset moves BOTH to 0, so the pair may also be stale-mixed (head after the reset, tail
        // before it, or the other way round); such a range is not a history at all and is ignored -- the fence is
        // the ground truth, and everything at or below it HAS finished.
        const uint32_t head = __atomic_load_n(&c.head, __ATOMIC_ACQUIRE);
        const uint32_t tail = __atomic_load_n(&c.tail, __ATOMIC_ACQUIRE);
        if (tail - head > kMaxOutstanding) { if (done < r) r = done; continue; }
        for (uint32_t i = head; i != tail; i++) {
            const uint64_t s = histLoad(&c.fseq[i & (kDepth - 1)]);
            if (s > done) {
                if (s - 1 < r) r = s - 1;
                break;
            }
        }
    }
    // Monotonic: a sample taken while a soft reset moved head / tail under the reader may be conservative (the
    // fence fallback), but it must never answer BELOW an answer already given -- everything at or below that one
    // has finished, permanently.
    if (r < floor) r = floor;
    uint64_t prev = floor;
    while (prev < r && !__atomic_compare_exchange_n(&lastRetired, &prev, r, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    return r;
}

// The live retireQueueLocked: pops what the fence passed, with the telemetry. gpuLock held.
void Scheduler::retireLocked(Queue &c) {
    if (!isReady(c)) return;
    const uint64_t done = queueFence(c);
    if (c.head == c.tail || histLoad(&c.fseq[c.head & (kDepth - 1)]) > done) return;
    const uint64_t nowNs = phx_os_time_ns(os);
    bool advanced = false;
    while (c.head != c.tail && histLoad(&c.fseq[c.head & (kDepth - 1)]) <= done) {
        const uint32_t idx = c.head & (kDepth - 1);
        uint64_t gpuNs = 0;
        bool fromHw = false;
        if (c.fHasTs[idx] && c.tsOff) {
            const volatile uint32_t *tp = reinterpret_cast<const volatile uint32_t *>(aper->fb + c.tsOff + idx * 16u);
            const uint64_t tsStart = static_cast<uint64_t>(tp[0]) | (static_cast<uint64_t>(tp[1]) << 32);
            const uint64_t tsEnd = static_cast<uint64_t>(tp[2]) | (static_cast<uint64_t>(tp[3]) << 32);
            gpuNs = ticksToNs(tsStart, tsEnd);
            if (gpuNs > 0) fromHw = true;
        }
        if (gpuNs == 0 && c.fSubmitNs[idx] > 0) gpuNs = clampFallbackNs(c.fSubmitNs[idx], nowNs);
        if (gpuNs > 0 && ops.gpuTime) ops.gpuTime(ops.ctx, c.fpid[idx], gpuNs, fromHw);
        if (c.fctx[idx] != 0u) (void)phx_ctx_recovery_note_healthy(&recovery, c.fctx[idx], nowNs);
        c.doneEnd = c.fend[idx];
        // head moves: the slot it leaves may be reused by a submit. RELEASE so the reuse (a later store under
        // gpuLock) cannot be seen by a lock-free reader before the head that frees it.
        __atomic_store_n(&c.head, c.head + 1, __ATOMIC_RELEASE);
        advanced = true;
    }
    if (advanced) { __atomic_add_fetch(&progressEpoch, 1ull, __ATOMIC_ACQ_REL); phx_os_mutex_wake(gpuLock, this); }
}

bool Scheduler::hasActiveCompositorLocked() const {
    for (uint32_t i = 0; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
        if (recovery.entries[i].state != PHX_CTX_STATE_FREE &&
            recovery.entries[i].role == PHX_CTX_ROLE_COMPOSITOR) return true;
    }
    return false;
}

uint32_t Scheduler::ctxInFlightLocked(const Queue &c, uint32_t ctx) const {
    uint32_t count = 0;
    for (uint32_t i = c.head; i != c.tail; i++)
        if (c.fctx[i & (kDepth - 1u)] == ctx) count++;
    return count;
}

void Scheduler::fairnessStats(SchedFairnessStats *out) const {
    if (!out || !gpuLock) return;
    phx_os_mutex_lock(gpuLock);
    *out = fairness;
    phx_os_mutex_unlock(gpuLock);
}

} // namespace phx::sched
} // namespace phx
