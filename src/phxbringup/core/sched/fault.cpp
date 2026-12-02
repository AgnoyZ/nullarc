// SPDX-License-Identifier: MIT
// sched/fault.cpp — the retained first-fault snapshot.
//
// Why here and not in a log: the evidence a post-mortem needs (which submission, whose process, which queue and
// VMID, which generation, what the fence and the ring said) is destroyed by the very recovery that follows a hang:
// stage 1 kills the waves, stage 2 kills every wave, stage 3 restarts the queue and zeroes its history. So the
// snapshot is taken at the FIRST of those points, under gpuLock, before the kill is issued, and never rewritten.
//
// Cost discipline: capture runs only on a fault path (watchdog stage, client wait timeout, reset), never per
// submit; it allocates nothing, logs nothing, and takes no lock beyond the caller's gpuLock (the optional procName
// callback takes the shell's telemetry lock, which ranks above Gpu). Readers copy the struct under gpuLock too, so
// no seqlock or torn read is possible.
#include "phx_sched.h"

namespace phx {
namespace sched {

uint32_t Scheduler::queueHoldingLocked(uint64_t seq) const {
    if (!seq) return 0xFFFFFFFFu;
    for (uint32_t k = 0; k < kQueues; k++) {
        const Queue &c = q[k];
        if (!isReady(c)) continue;
        for (uint32_t i = c.head; i != c.tail; i++)
            if (histLoad(&c.fseq[i & (kDepth - 1)]) == seq) return k;
    }
    return 0xFFFFFFFFu;
}

void Scheduler::captureFaultLocked(FaultReason reason, uint32_t qi, uint64_t seq, int32_t pid, uint32_t stage) {
    if (!os) return;
    if (__atomic_load_n(&fault.valid, __ATOMIC_ACQUIRE) != 0) {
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
        } else {
            f.seq = seq;
        }
    } else {
        f.queue = 0xFFFFFFFFu;
        f.seq = seq;
    }
    // GPUVM's last transition for that VMID: the lender's binding is written under gpuLock (bind / noteSeq), so
    // reading it here is the same critical section universe the submissions use.
    if (lender && f.vmid && lender->valid(f.vmid)) {
        const vm::VmidLender::Hw &hw = lender->hw[f.vmid - vm::kFirstHwVmid];
        f.vmCtx = hw.ctx;
        f.vmLastSeq = hw.lastSeq;
    }
    if (ops.procName && f.pid > 0)
        (void)ops.procName(ops.ctx, f.pid, f.name, sizeof(f.name));
    // The copy carries valid == 0; the release store below is the ONLY write a lock-free reader (faultValid)
    // can observe, so fields are visible before valid != 0 and no plain store races with that load.
    fault = f;
    __atomic_store_n(&fault.valid, 1u, __ATOMIC_RELEASE);
}

void Scheduler::noteWaitTimeout(uint64_t seq, int32_t pid) {
    if (!os || !gpuLock || !seq) return;
    phx_os_mutex_lock(gpuLock);
    uint32_t qi = queueHoldingLocked(seq);
    // A sequence that is no longer in any history usually retired between the caller's last poll and this call
    // (retired() is the permanent "everything at or below this finished" answer): not a fault. Only when it did
    // not retire -- a reset erased the history under a still-waiting client -- and a queue still has unfinished
    // work with a fence below it is there a fault to capture. An idle queue's stale fence is not evidence.
    if (qi == 0xFFFFFFFFu) {
        if (retired() >= seq) { phx_os_mutex_unlock(gpuLock); return; }
        for (uint32_t k = 0; k < kQueues; k++)
            if (isReady(q[k]) && q[k].head != q[k].tail && queueFence(q[k]) < seq) { qi = k; break; }
    }
    if (qi != 0xFFFFFFFFu) captureFaultLocked(FaultReason::WaitTimeout, qi, seq, pid, 0);
    phx_os_mutex_unlock(gpuLock);
}

bool Scheduler::faultSnapshot(Fault *out) {
    if (!out) return false;
    if (!os || !gpuLock) return false;
    phx_os_mutex_lock(gpuLock);
    const bool valid = __atomic_load_n(&fault.valid, __ATOMIC_ACQUIRE) != 0;
    if (valid) *out = fault;
    phx_os_mutex_unlock(gpuLock);
    return valid;
}

} // namespace phx::sched
} // namespace phx
