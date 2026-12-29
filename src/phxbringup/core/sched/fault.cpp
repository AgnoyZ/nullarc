// SPDX-License-Identifier: MIT
// sched/fault.cpp — the retained first-fault snapshot and the client budget-timeout record.
//
// Why here and not in a log: the evidence a post-mortem needs (which submission, whose process, which queue and
// VMID, which generation, what the fence and the ring said) is destroyed by the very recovery that follows a hang:
// stage 1 kills the waves, stage 2 kills every wave, stage 3 restarts the queue and zeroes its history. So the
// snapshot is taken at the FIRST confirmed fault point, under gpuLock before the kill/reset is issued, and never
// rewritten.
//
// A client wait that hits its own budget is NOT a confirmed GPU fault. It can be a short wait that merely lost a
// race, or the first symptom of a hang. This file therefore:
//   * locates the exact history entry for the waited sequence, in the queue that actually holds it;
//   * re-checks, under gpuLock, that the entry belongs to the waiting process, that its generation still matches
//     the queue, and that the queue's REAL fence is still below the sequence;
//   * records a matched timeout as a WaitTimeout observation (count + last exact ticket) and, while the watchdog
//     is armed, leaves the first-fault snapshot to the watchdog's stage 1 -- so a budget timeout can never mask
//     the first confirmed failure;
//   * only captures reason WaitTimeout as the retained fault when the watchdog is disabled (hangMs <= 0), where
//     there is no confirmation path at all.
// Without exact matching evidence the call records nothing; it never guesses another queue or another process.
//
// Cost discipline: capture runs only on a fault path (watchdog stage, matched client timeout, reset), never per
// submit; it allocates nothing, logs nothing, and takes no lock beyond the caller's gpuLock (the optional procName
// callback takes the shell's telemetry lock, which ranks above Gpu). Readers copy the struct under gpuLock too.
//
// Publication: `fault` (including its valid field) is written plainly ONLY under gpuLock and is only copied under
// gpuLock. The lock-free reader `faultValid()` loads the separate `faultPublished` word, which is release-stored
// after the copy, so no plain store races with a lock-free atomic load.
#include "phx_sched.h"

namespace phx {
namespace sched {

uint32_t Scheduler::queueHoldingLocked(uint64_t seq, uint32_t *slotOut) const {
    if (slotOut) *slotOut = 0;
    if (!seq) return 0xFFFFFFFFu;
    for (uint32_t k = 0; k < kQueues; k++) {
        const Queue &c = q[k];
        if (!isReady(c)) continue;
        for (uint32_t i = c.head; i != c.tail; i++) {
            const uint32_t slot = i & (kDepth - 1);
            if (histLoad(&c.fseq[slot]) == seq) {
                if (slotOut) *slotOut = slot;
                return k;
            }
        }
    }
    return 0xFFFFFFFFu;
}

void Scheduler::captureFaultLocked(FaultReason reason, uint32_t qi, uint64_t seq, int32_t pid, uint32_t stage) {
    if (!os) return;
    FaultEvent ev{};
    ev.reason = static_cast<uint32_t>(reason); ev.queue = qi; ev.stage = stage;
    ev.generation = __atomic_load_n(&generation, __ATOMIC_RELAXED); ev.seq = seq;
    ev.nowNs = phx_os_time_ns(os); ev.pid = pid;
    if (qi < kQueues && isReady(q[qi])) {
        ev.fence = queueFence(q[qi]);
        uint32_t s = 0; bool found = false;
        for (uint32_t i = q[qi].head; i != q[qi].tail; i++) {
            const uint32_t x = i & (kDepth - 1);
            if (!seq || histLoad(&q[qi].fseq[x]) == seq) { s = x; found = true; break; }
        }
        if (found) { ev.vmid = q[qi].fvmid[s]; ev.ctx = q[qi].fctx[s];
            if (ev.pid <= 0) ev.pid = q[qi].fpid[s]; }
    }
    faultHistory[faultHistoryHead] = ev;
    faultHistoryHead = (faultHistoryHead + 1) % kFaultHistory;
    if (faultHistoryCount < kFaultHistory) faultHistoryCount++; else faultHistoryDropped++;
    if (faultHistoryTotal != 0xffffffffu) faultHistoryTotal++;
    if (__atomic_load_n(&faultPublished, __ATOMIC_ACQUIRE) != 0) {
        if (fault.laterEvents != 0xFFFFFFFFu) fault.laterEvents++;   // under gpuLock
        return;
    }
    Fault f{};
    f.reason = static_cast<uint32_t>(reason);
    f.queue = qi;
    f.stage = stage;
    f.generation = __atomic_load_n(&generation, __ATOMIC_RELAXED);   // under gpuLock: no reset is running
    f.nowNs = phx_os_time_ns(os);
    f.pid = pid;
    if (qi < kQueues && isReady(q[qi])) {
        Queue &c = q[qi];
        const uint64_t fence = queueFence(c);
        f.fence = fence;
        f.resets = c.resets;
        f.head = c.head;
        f.tail = c.tail;
        f.wptr = static_cast<uint32_t>(c.wptr);
        f.doneEnd = static_cast<uint32_t>(c.doneEnd);
        // The named sequence if it is still in the history, else the oldest unfinished one (what the kill will
        // name). Entries at or below the fence are done even when retirement has not popped them yet.
        uint32_t slot = 0;
        bool found = false;
        if (seq) {
            for (uint32_t i = c.head; i != c.tail; i++)
                if (histLoad(&c.fseq[i & (kDepth - 1)]) == seq) { slot = i & (kDepth - 1); found = true; break; }
        }
        if (!found) {
            for (uint32_t i = c.head; i != c.tail; i++) {
                const uint32_t idx = i & (kDepth - 1);
                if (histLoad(&c.fseq[idx]) > fence) { slot = idx; seq = histLoad(&c.fseq[idx]); found = true; break; }
            }
        }
        if (found) {
            f.seq = histLoad(&c.fseq[slot]);
            f.vmid = c.fvmid[slot];
            if (f.pid <= 0) f.pid = c.fpid[slot];
            f.submitNs = c.fSubmitNs[slot];
            // Item 265: the offending submission itself (first IB VA/length and GPUVM context handle).
            f.ctx = c.fctx[slot];
            f.ibVa = c.fibVa[slot];
            f.ibDw = c.fibDw[slot];
        } else {
            f.seq = seq;
        }
    } else {
        f.queue = 0xFFFFFFFFu;
        f.seq = seq;
    }
    // Item 265: the hardware state at capture. Verified BAR5 dword indexes (phx_sched.h kFaultReg*): GRBM_STATUS,
    // GRBM_STATUS2, CP_STAT, RLC_STAT and the GCVM L2 protection-fault status/address. These are plain reads (no
    // blocking, no lock), so taking them under gpuLock is legal and keeps them consistent with the history entry.
    f.grbmStatus     = phx_os_mmio_read(os, kFaultRegGrbmStatus);
    f.grbmStatus2    = phx_os_mmio_read(os, kFaultRegGrbmStatus2);
    f.cpStat         = phx_os_mmio_read(os, kFaultRegCpStat);
    f.rlcStat        = phx_os_mmio_read(os, kFaultRegRlcStat);
    f.vmFaultStatus  = phx_os_mmio_read(os, kFaultRegVmFaultStatus);
    f.vmFaultAddr    = static_cast<uint64_t>(phx_os_mmio_read(os, kFaultRegVmFaultAddrLo)) |
                       (static_cast<uint64_t>(phx_os_mmio_read(os, kFaultRegVmFaultAddrHi)) << 32);
    // GPUVM's last transition for that VMID: the lender's binding is written under gpuLock (bind / noteSeq), so
    // reading it here is the same critical section universe the submissions use.
    if (lender && f.vmid && lender->valid(f.vmid)) {
        const vm::VmidLender::Hw &hw = lender->hw[f.vmid - vm::kFirstHwVmid];
        f.vmCtx = hw.ctx;
        f.vmLastSeq = hw.lastSeq;
    }
    if (ops.procName && f.pid > 0)
        (void)ops.procName(ops.ctx, f.pid, f.name, sizeof(f.name));
    // valid is part of the plain copy, written under gpuLock; the lock-free publication is the release store of
    // the separate flag below, the ONLY word faultValid() reads without the lock.
    f.valid = 1;
    fault = f;
    __atomic_store_n(&faultPublished, 1u, __ATOMIC_RELEASE);
}

uint32_t Scheduler::faultHistorySnapshot(FaultEvent *out, uint32_t cap, uint32_t *total, uint32_t *dropped) const {
    if (!gpuLock) return 0;
    phx_os_mutex_lock(gpuLock);
    if (total) *total = faultHistoryTotal; if (dropped) *dropped = faultHistoryDropped;
    const uint32_t n = out && cap < faultHistoryCount ? cap : (out ? faultHistoryCount : 0);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t oldest = (faultHistoryHead + kFaultHistory - faultHistoryCount) % kFaultHistory;
        out[i] = faultHistory[(oldest + i) % kFaultHistory];
    }
    phx_os_mutex_unlock(gpuLock); return n;
}

void Scheduler::noteWaitTimeout(uint64_t seq, int32_t pid) {
    if (!os || !gpuLock || !seq) return;
    phx_os_mutex_lock(gpuLock);
    uint32_t slot = 0;
    const uint32_t qi = queueHoldingLocked(seq, &slot);
    // No history entry for this sequence: it retired between the client's last poll and this call, or a reset
    // erased it (the reset path has its own snapshot). Either way there is no exact ticket to attribute, and this
    // call must not guess one from another queue's unfinished work.
    if (qi == 0xFFFFFFFFu) { phx_os_mutex_unlock(gpuLock); return; }
    Queue &c = q[qi];
    // The entry must be the waiting process's own submission, in the generation its Ticket was issued in. A
    // mismatch means the sequence belongs to someone else (or a reset reused the history): drop the record.
    if (c.fpid[slot] != pid || c.fgen[slot] != c.generation) {
        phx_os_mutex_unlock(gpuLock);
        return;
    }
    // The REAL fence, re-checked under the lock that serializes retirement: at or above the target means the
    // submission finished (retirement may not have popped it yet), so this is a healthy short wait, not a fault.
    const uint64_t fence = queueFence(c);
    if (fence >= seq) { phx_os_mutex_unlock(gpuLock); return; }
    // Exact evidence of a still-unfinished submission whose client budget expired. Record it as its own event;
    // only a configuration with no watchdog (no confirmation path) lets it occupy the first-fault snapshot.
    const int32_t n = __atomic_add_fetch(&clientWaitTimeouts, 1, __ATOMIC_RELAXED);   // under gpuLock
    WaitTimeout w{};
    w.seq = seq;
    w.fence = fence;
    w.nowNs = phx_os_time_ns(os);
    w.submitNs = c.fSubmitNs[slot];
    w.queue = qi;
    w.generation = c.fgen[slot];
    w.pid = pid;
    w.count = n > 0 ? static_cast<uint32_t>(n) : 0u;
    lastWaitTimeout = w;
    if (hangMs <= 0) captureFaultLocked(FaultReason::WaitTimeout, qi, seq, pid, 0);
    phx_os_mutex_unlock(gpuLock);
}

bool Scheduler::faultSnapshot(Fault *out) {
    if (!out) return false;
    if (!os || !gpuLock) return false;
    phx_os_mutex_lock(gpuLock);
    const bool valid = __atomic_load_n(&faultPublished, __ATOMIC_ACQUIRE) != 0;
    if (valid) *out = fault;
    phx_os_mutex_unlock(gpuLock);
    return valid;
}

bool Scheduler::waitTimeoutSnapshot(WaitTimeout *out) {
    if (!out) return false;
    if (!os || !gpuLock) return false;
    phx_os_mutex_lock(gpuLock);
    const bool any = __atomic_load_n(&clientWaitTimeouts, __ATOMIC_ACQUIRE) > 0;
    if (any) *out = lastWaitTimeout;
    phx_os_mutex_unlock(gpuLock);
    return any;
}

} // namespace phx::sched
} // namespace phx
