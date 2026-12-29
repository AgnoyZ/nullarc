// SPDX-License-Identifier: MIT
// sched/submit.cpp — submission: the live gpuSubmit's packets, dword for dword.
//
// One ring slot is one submission:
//   [compute queue only] the compute prefix (8 dwords)
//   [timestamps on]  RELEASE_MEM (CACHE_FLUSH_AND_INV_TS) -> the slot's start timestamp
//   INDIRECT_BUFFER x n (the canonical sign-extended address, the size | VMID, VALID on compute)
//   [timestamps on]  RELEASE_MEM -> the slot's end timestamp
//   RELEASE_MEM (fence): writes the sequence to the queue's fence
// Then: the history entry, a compiler barrier, tail++, the WC drain, the wptr writeback, the doorbell.
#include "phx_sched.h"

namespace phx {
namespace sched {

static uint64_t waitSlice(const Scheduler &s, uint64_t rem) {
    const uint64_t cap = s.submitWaitSliceNs ? s.submitWaitSliceNs : Scheduler::kWaitSliceNs;
    return rem > cap ? cap : rem;
}

static uint32_t waitStepUs(uint64_t slice) {
    return slice >= 1000ull ? static_cast<uint32_t>((slice > 1000000000ull ? 1000000000ull : slice) / 1000ull) : 1u;
}

// The packet constants are phx_sched.h's: the live ones, shared with the post-reset liveness probe (softreset.cpp)
// so the two emitters cannot drift.

// The live ringPut: dword `idx` of this submission, at (wptr + idx) mod ringDw.
static void ringPut(const Aperture *aper, const Queue &c, uint32_t idx, uint32_t value) {
    const uint64_t slot = (c.wptr + idx) & (c.ringDw - 1);
    *reinterpret_cast<volatile uint32_t *>(aper->fb + c.ringOff + slot * 4) = value;
}

static void emitTimestamp(const Aperture *aper, const Queue &c, uint32_t &k, uint64_t mc) {
    ringPut(aper, c, k++, kP3ReleaseMem);
    ringPut(aper, c, k++, kTsEvent);
    ringPut(aper, c, k++, kTsDataSel);
    ringPut(aper, c, k++, static_cast<uint32_t>(mc));
    ringPut(aper, c, k++, static_cast<uint32_t>(mc >> 32));
    ringPut(aper, c, k++, 0u);
    ringPut(aper, c, k++, 0u);
    ringPut(aper, c, k++, 0u);
}

static void emitFence(const Aperture *aper, const Queue &c, uint32_t &k, uint64_t fenceMc, uint64_t seq) {
    ringPut(aper, c, k++, kP3ReleaseMem);
    ringPut(aper, c, k++, kFenceGcr);
    ringPut(aper, c, k++, kFenceDataSel);
    ringPut(aper, c, k++, static_cast<uint32_t>(fenceMc));
    ringPut(aper, c, k++, static_cast<uint32_t>(fenceMc >> 32));
    ringPut(aper, c, k++, static_cast<uint32_t>(seq));
    ringPut(aper, c, k++, static_cast<uint32_t>(seq >> 32));
    ringPut(aper, c, k++, 0u);
}

Status Scheduler::submit(uint32_t ctx, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n,
                         Ticket *out, int32_t pid) {
    if (out) *out = Ticket{};
    if (n && (!ibVa || !ibDw)) return Status::BadArgument;
    if (!os || !aper || !lender) return Status::NotReady;
    const uint64_t start = phx_os_time_ns(os);
    Queue *qp = nullptr;
    bool emitTs = false;
    bool acceptedComp = false;
    uint32_t gen = 0;
    // Re-select and validate under the lock after every sleep: adoption, queue geometry, retirement and other
    // submitters may have changed. Nothing is reserved while waiting with gpuLock released.
    for (bool retried = false;; retried = true) {
        phx_os_mutex_lock(gpuLock);
        const bool ready0 = isReady(q[0]), ready1 = isReady(q[1]);
        const bool isComp = (ctx != 0u) && isCtxCompositorLocked(ctx);
        acceptedComp = isComp;
        const bool isRegisteredNormal = (ctx != 0u) && isCtxRegisteredLocked(ctx) && !isComp;
        if (!gfx && !ready0 && ready1 && !isComp && !allowNormalFallbackToGfx) {
            fairness.strictLaneRefusals++;
            phx_os_mutex_unlock(gpuLock);
            return Status::NotReady;
        }
        qp = gfx ? (ready1 ? &q[1] : &q[0]) : (ready0 ? &q[0] : &q[1]);
        if (!isReady(*qp) || !lender->lent(ctx)) {
            phx_os_mutex_unlock(gpuLock);
            return Status::NotReady;
        }
        // Item 265: a latched device-lost refuses every new submission; a reset whose liveness probe is still
        // running refuses too (retryable Busy: the probe is bounded). Neither can enqueue onto a dead ring.
        if (__atomic_load_n(&deviceLost, __ATOMIC_ACQUIRE) != 0) {
            phx_os_mutex_unlock(gpuLock);
            return Status::Faulted;
        }
        if (isPidQuarantinedLocked(pid) && ctx != 0u && !isCtxRegisteredLocked(ctx) && !isCtxCompositorLocked(ctx)) {
            phx_os_mutex_unlock(gpuLock);
            return Status::Faulted;
        }
        if (__atomic_load_n(&resetInProgress, __ATOMIC_RELAXED) != 0) {
            if (phx_os_time_ns(os) - start >= kRetryBudgetNs) {
                phx_os_mutex_unlock(gpuLock);
                return Status::Busy;
            }
            const uint64_t beforeNs = phx_os_time_ns(os);
            const uint64_t rem = kRetryBudgetNs - (beforeNs - start);
            const uint64_t slice = waitSlice(*this, rem);
            const int timed = phx_os_mutex_sleep(gpuLock, this, slice);
            if (timed == 0) fairness.spaceWaitWakeups++;
            phx_os_mutex_unlock(gpuLock);
            if (timed != 0 && phx_os_time_ns(os) == beforeNs) phx_os_sleep_us(os, waitStepUs(slice));
            continue;
        }
        const phx_submit_verdict_t verdict = phx_ctx_recovery_check_submit(&recovery, ctx, start);
        if (verdict == PHX_SUBMIT_REJECT_BANNED || verdict == PHX_SUBMIT_REJECT_FAIL_CLOSED) {
            phx_os_mutex_unlock(gpuLock);
            return Status::Faulted;
        }
        Queue &c = *qp;
        emitTs = (tsEnable != 0) && (c.tsOff != 0);
        gen = __atomic_load_n(&generation, __ATOMIC_RELAXED);   // under gpuLock: the reset cannot be running
        // the compute prefix is 8 dwords, each IB 4, the fence 8, and two timestamps 8 each
        const uint64_t needL = static_cast<uint64_t>(n) * 4 + 8 + (c.gfx ? 0u : 8u) + (emitTs ? 16u : 0u);
        if (needL + kRingKeepDw > c.ringDw) {
            phx_os_mutex_unlock(gpuLock);
            return Status::BadArgument;
        }
        const uint32_t need = static_cast<uint32_t>(needL);
        retireLocked(c);
        const uint32_t inFlight = c.tail - c.head;
        const uint64_t usedDw = c.wptr - c.doneEnd;
        const bool physSpace = inFlight < kMaxOutstanding && usedDw + need <= c.ringDw - kRingKeepDw;
        bool admitted = physSpace;
        if (admitted && !isComp) {
        }
        if (!isComp && __atomic_load_n(&compositorWaiting, __ATOMIC_ACQUIRE) != 0u) {
            fairness.compositorYieldBlocks++;
            admitted = false;
        }
        if (admitted && !isComp) {
            if (admitted && hasActiveCompositorLocked() && compositorReserveSlots > 0u) {
                const uint32_t normalSlotCap = compositorReserveSlots < kMaxOutstanding ?
                    kMaxOutstanding - compositorReserveSlots : 0u;
                const uint64_t ringCap = c.ringDw - kRingKeepDw;
                const uint64_t normalDwCap = compositorReserveDw < ringCap ? ringCap - compositorReserveDw : 0ull;
                if (inFlight >= normalSlotCap || usedDw + need > normalDwCap) {
                    fairness.compositorReserveBlocks++;
                    admitted = false;
                }
            }
            if (admitted && isRegisteredNormal && normalClientMaxInFlight > 0u &&
                ctxInFlightLocked(c, ctx) >= normalClientMaxInFlight) {
                fairness.normalQuotaBlocks++;
                admitted = false;
            }
        }
        if (!admitted) {
            if (phx_os_time_ns(os) - start >= kRetryBudgetNs) {
                phx_os_mutex_unlock(gpuLock);
                return Status::Busy;
            }
            if (isComp) __atomic_add_fetch(&compositorWaiting, 1u, __ATOMIC_ACQ_REL);
            const uint64_t beforeNs = phx_os_time_ns(os);
            const uint64_t elapsed = beforeNs - start;
            const uint64_t rem = kRetryBudgetNs - elapsed;
            const uint64_t slice = waitSlice(*this, rem);
            __atomic_add_fetch(&spaceWaiters, 1u, __ATOMIC_ACQ_REL);
            const int timed = phx_os_mutex_sleep(gpuLock, this, slice);
            if (timed == 0) fairness.spaceWaitWakeups++;
            __atomic_sub_fetch(&spaceWaiters, 1u, __ATOMIC_ACQ_REL);
            if (isComp && __atomic_sub_fetch(&compositorWaiting, 1u, __ATOMIC_ACQ_REL) == 0u)
                phx_os_mutex_wake(gpuLock, this);
            phx_os_mutex_unlock(gpuLock);
            if (timed != 0 && phx_os_time_ns(os) == beforeNs) phx_os_sleep_us(os, waitStepUs(slice));
            continue;
        }
        (void)retried;
        break;   // the lock is kept through VM binding, packet emission and the doorbell
    }
    Queue &c = *qp;
    Status bindSt = Status::Ok;
    const uint32_t vmid = lender->bind(ctx, start + kRetryBudgetNs, &bindSt);
    if (!vmid) {
        phx_os_mutex_unlock(gpuLock);
        return Status::Busy;
    }
    if (ctx != 0u) (void)phx_ctx_recovery_bind_vmid(&recovery, ctx, vmid);
    const uint32_t slot = c.tail & (kDepth - 1);
    const uint64_t tsStartMc = emitTs ? (mcBase + c.tsOff + slot * 16ull) : 0;
    const uint64_t tsEndMc = emitTs ? (tsStartMc + 8ull) : 0;
    if (emitTs) {
        volatile uint64_t *tp = reinterpret_cast<volatile uint64_t *>(aper->fb + c.tsOff + slot * 16u);
        tp[0] = 0;
        tp[1] = 0;
    }
    uint32_t k = 0;
    if (!c.gfx) {
        ringPut(aper, c, k++, 0xc0065800u);
        ringPut(aper, c, k++, 0x00000000u);
        ringPut(aper, c, k++, 0xffffffffu);
        ringPut(aper, c, k++, 0x00ffffffu);
        ringPut(aper, c, k++, 0x00000000u);
        ringPut(aper, c, k++, 0x00000000u);
        ringPut(aper, c, k++, 0x0000000au);
        ringPut(aper, c, k++, 0x0000c3b1u);
    }
    if (emitTs) emitTimestamp(aper, c, k, tsStartMc);
    for (uint32_t i = 0; i < n; i++) {
        ringPut(aper, c, k++, kP3IndirectBuf);
        // The CP wants the canonical (sign-extended) address: an upper-half IB (bit 47, where RADV puts them) with
        // a bare 16-bit high word silently wedges the queue.
        const uint64_t cva = (ibVa[i] & kUpperHalf) ? (ibVa[i] | kSignExtend) : ibVa[i];
        ringPut(aper, c, k++, static_cast<uint32_t>(cva) & ~3u);
        ringPut(aper, c, k++, static_cast<uint32_t>(cva >> 32));
        // size | VMID, plus VALID on compute (gfx_v11_0_ring_emit_ib_compute; the gfx variant has no VALID bit)
        ringPut(aper, c, k++, ibDw[i] | (c.gfx ? 0u : kIbValid) | (vmid << 24));
    }
    if (emitTs) emitTimestamp(aper, c, k, tsEndMc);
    const uint64_t seq = __atomic_add_fetch(&gNext, 1ull, __ATOMIC_ACQ_REL);   // allocated: sequences start at 1
    lender->noteSeq(vmid, seq);
    const uint64_t fenceMc = mcBase + c.fenceOff;
    emitFence(aper, c, k, fenceMc, seq);
    c.wptr += k;
    const uint64_t submitNs = phx_os_time_ns(os);
    histStore(&c.fseq[slot], seq);   // read without the lock by retired()
    c.fend[slot] = c.wptr;
    c.fvmid[slot] = vmid;
    c.fctx[slot] = ctx;
    c.fgen[slot] = gen;                // the exact generation the Ticket carries; noteWaitTimeout re-checks it
    c.fpid[slot] = pid;
    // Item 265: the first IB's GPU VA and length ride with the history entry so the retained first-fault snapshot
    // can name the offending submission without any allocation or extra bookkeeping later.
    c.fibVa[slot] = n ? ibVa[0] : 0;
    c.fibDw[slot] = n ? ibDw[0] : 0;
    c.fSubmitNs[slot] = submitNs;
    c.fHasTs[slot] = emitTs ? 1u : 0u;
    // published: a lock-free reader (retired()) may now see this entry. The history fields are plain writes under
    // gpuLock; the RELEASE store of tail orders them for a reader that loads tail with ACQUIRE.
    __atomic_store_n(&c.tail, c.tail + 1, __ATOMIC_RELEASE);
    // ... and only NOW is `seq` published: retired() starts from gSeq, so it must never name an entry that is not
    // in any queue's history yet. Monotonic: two submitters may publish out of order (seq 24 before 23).
    {
        uint64_t pub = __atomic_load_n(&gSeq, __ATOMIC_RELAXED);
        while (pub < seq && !__atomic_compare_exchange_n(&gSeq, &pub, seq, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {}
    }
    if (ops.noteSubmit) ops.noteSubmit(ops.ctx, pid, submitNs);
    // BAR0 is write-combined: drain the WC buffers so the packets are in VRAM before the CP is told about them
    atomic_sfence();
    (void)*ringBase(c);
    hdpFlush(os);
    volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(aper->fb + c.wbOff + kWbWptrOff);
    wb[0] = static_cast<uint32_t>(c.wptr);
    wb[1] = static_cast<uint32_t>(c.wptr >> 32);
    atomic_sfence();
    (void)wb[0];
    hdpFlush(os);
    atomic_mfence();
    __atomic_store_n(reinterpret_cast<volatile uint64_t *>(aper->doorbell + c.dbByte), c.wptr, __ATOMIC_RELEASE);
    if (acceptedComp) fairness.compositorSubmits++;
    else fairness.normalSubmits++;
    phx_os_mutex_unlock(gpuLock);
    if (out) *out = Ticket{seq, gen};   // gen was read under gpuLock, with the history write
    return Status::Ok;
}

} // namespace phx::sched
} // namespace phx
