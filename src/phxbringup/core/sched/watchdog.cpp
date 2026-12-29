// SPDX-License-Identifier: MIT
// sched/watchdog.cpp — the hang watchdog: the live hangCheck's two stages, then a third.
//
// Stage 1  the fence has not moved for hangMs: kill the waves of the oldest unfinished submission's VMID.
// Stage 2  a full hangMs later, still stuck: kill every wave. (The pinned hangCheck fires it a full limit after
//          stage 1, not half -- its outer gate runs first, and stage 1 moved lastProgress.)
// Stage 3  a full hangMs after the kill-all, still stuck: softReset() -- the work is not coming back, so the
//          queue is restarted instead of being left wedged. This is the stage the pinned driver lacks; the
//          kill-all is given a full limit to free the queue before the reset takes it away.
//
// killWaves runs with gpuLock NOT held (it takes the RLC lock, a leaf): as the pinned code does, the history is
// inspected under the lock and copied out, and the kill / reset happen after the unlock.
#include "phx_sched.h"

namespace phx {
namespace sched {

void Scheduler::tick(uint64_t nowNs) {
    if (!os || !aper || !gpuLock) return;
    // Item 265: a latched device-lost is terminal. The watchdog stops escalating (no kill/reset loop against dead
    // hardware); submits are refused and unfinished tickets report Faulted, so the clients learn the device is gone.
    if (__atomic_load_n(&deviceLost, __ATOMIC_ACQUIRE) != 0) return;
    // A soft reset's liveness probe owns the ring while it runs: the timer tick must not race it.
    if (__atomic_load_n(&resetInProgress, __ATOMIC_ACQUIRE) != 0) return;
    // What the kills will name, decided under the lock.
    struct Action {
        Queue  *queue;
        uint32_t vmid;
        uint64_t seq;
        // 0: nothing, 1: kill one VMID's waves, 2: kill every wave, 3: soft reset, 4: latch deviceLost (retry cap)
        uint32_t stage;
    } act[kQueues]{};
    bool retireFirst = false;
    for (uint32_t k = 0; k < kQueues; k++) act[k].queue = &q[k];

    phx_os_mutex_lock(gpuLock);
    (void)phx_ctx_recovery_tick(&recovery, nowNs);
    if (__atomic_load_n(&deviceLost, __ATOMIC_ACQUIRE) != 0) { phx_os_mutex_unlock(gpuLock); return; }
    for (uint32_t k = 0; k < kQueues; k++)
        if (isReady(q[k])) { retireLocked(q[k]); retireFirst = true; }
    const int limitMs = hangMs;
    const uint64_t limit = static_cast<uint64_t>(limitMs > 0 ? limitMs : 0) * 1000000ull;
    if (limitMs > 0 && retireFirst) {
        for (uint32_t k = 0; k < kQueues; k++) {
            Queue &c = q[k];
            if (!isReady(c)) continue;
            const uint64_t done = queueFence(c);
            const uint32_t tail = c.tail;
            uint32_t oldest = 0;
            bool found = false;
            for (uint32_t i = c.head; i != tail && !found; i++) {
                if (histLoad(&c.fseq[i & (kDepth - 1)]) > done) {
                    oldest = i & (kDepth - 1);
                    found = true;
                }
            }
            if (!found || done != c.lastDone) {   // idle, or moving: the clock and escalation restart
                if (c.killedSeq != 0 && c.killedCtx != 0 && isCtxRegisteredLocked(c.killedCtx)) {
                    phx_recovery_decision_t dec{};
                    (void)phx_ctx_recovery_on_event(&recovery, c.killedCtx, 0u,
                                                    PHX_HANG_EVENT_QUEUE_RESET_OK, nowNs, &dec);
                }
                c.lastDone = done;
                c.lastProgress = nowNs;
                // A fence that moved has made progress: forget the previous kill stage. Keeping killedSeq or
                // killedAll would make the NEXT stall skip stage 1 (or jump straight to reset) for a submission
                // that was never given the single-VMID kill.
                c.killedSeq = 0;
                c.killedCtx = 0;
                c.killedAll = false;
                continue;
            }
            if (nowNs - c.lastProgress < limit) continue;
            if (c.killedSeq != histLoad(&c.fseq[oldest])) {
                act[k].stage = 1;
                act[k].vmid = c.fvmid[oldest];
                act[k].seq = histLoad(&c.fseq[oldest]);
                // FIRST evidence, before killWaves runs: the history, the fence and the VMID binding are intact.
                captureFaultLocked(FaultReason::HangStage1, k, act[k].seq, 0, 1);
                classifyQueueLocked(c, done, false);
                uint32_t guiltyCtx = recoveryClass.found_guilty ? recoveryClass.guilty_ctx_id : c.fctx[oldest];
                if (guiltyCtx == 0u || isCtxCompositorLocked(guiltyCtx)) {
                    guiltyCtx = 0u;
                    for (uint32_t i = c.head; i != c.tail; i++) {
                        const uint32_t s = i & (kDepth - 1);
                        const uint32_t candidate = c.fctx[s];
                        if (candidate != 0u && !isCtxCompositorLocked(candidate)) { guiltyCtx = candidate; break; }
                    }
                }
                c.killedCtx = guiltyCtx;
                if (guiltyCtx != 0u && isCtxRegisteredLocked(guiltyCtx)) {
                    phx_recovery_decision_t dec{};
                    (void)phx_ctx_recovery_on_event(&recovery, guiltyCtx, act[k].vmid,
                                                    PHX_HANG_EVENT_TIMEOUT, nowNs, &dec);
                    if (dec.context_banned) recordPidQuarantineLocked(dec.guilty_pid, PHX_CTX_ROLE_APP, static_cast<uint32_t>(FaultReason::HangStage1), nowNs);
                    __atomic_store_n(&recoveryFailClosed, recovery.fail_closed ? 1u : 0u, __ATOMIC_RELEASE);
                }
                c.killedSeq = histLoad(&c.fseq[oldest]);
                c.killedAll = false;
                c.lastProgress = nowNs;
            } else if (!c.killedAll) {
                // the live rule: a full limit after the first kill did not free the queue (the outer gate above
                // is what enforces the full limit; the pinned branch's `>= limit / 2` is subsumed by it)
                act[k].stage = 2;
                act[k].seq = histLoad(&c.fseq[oldest]);
                captureFaultLocked(FaultReason::HangStage2, k, act[k].seq, 0, 2);
                c.killedAll = true;
                // The kill-all gets its own full limit before the queue is taken away: without this the reset
                // fires on the very next tick (dt == 0) and the kill is never given a chance to work.
                c.lastProgress = nowNs;
            } else {
                // stage 3: every wave was killed a full limit ago and the fence still has not moved. Bounded
                // retries (Item 265): once the reset streak has used resetRetryMax resets inside the retry window,
                // the "recovery" is plainly not recovering. Latch deviceLost instead of resetting forever.
                act[k].seq = histLoad(&c.fseq[oldest]);
                const uint64_t winNs = static_cast<uint64_t>(resetRetryWindowMs) * 1000000ull;
                const bool windowLive = resetsInWindow != 0 && nowNs >= resetWindowStartNs &&
                                        nowNs - resetWindowStartNs < winNs;
                if (windowLive && resetsInWindow >= resetRetryMax) {
                    act[k].stage = 4;
                    captureFaultLocked(FaultReason::ResetRetryCap, k, act[k].seq, 0, 4);
                    if (__atomic_load_n(&deviceLost, __ATOMIC_RELAXED) == 0) {
                        latchDeviceLostLocked(DeviceLostReason::ResetRetryCap);
                        atomic_add_i32(&resetRetryCapHits, 1);
                    }
                } else {
                    // The clock is NOT restarted here: if the reset does not free the queue, the next tick applies
                    // the retry cap / resets again, bounded by the window above.
                    act[k].stage = 3;
                    captureFaultLocked(FaultReason::HangStage3, k, act[k].seq, 0, 3);
                }
            }
        }
    }
    phx_os_mutex_unlock(gpuLock);

    for (uint32_t k = 0; k < kQueues; k++) {
        const Action &a = act[k];
        if (a.stage == 1) {
            ops.killWaves(ops.ctx, a.vmid, false);
            phx_os_log(os, PHX_OS_LOG_INFO, "%s queue stuck %d ms at seq %llu: killed the waves of VMID %u",
                       a.queue->gfx ? "gfx" : "compute", limitMs, (unsigned long long)a.seq, a.vmid);
        } else if (a.stage == 2) {
            ops.killWaves(ops.ctx, 0, true);
            phx_os_log(os, PHX_OS_LOG_INFO, "%s queue still stuck at seq %llu: killed every wave",
                       a.queue->gfx ? "gfx" : "compute", (unsigned long long)a.seq);
        } else if (a.stage == 3) {
            phx_os_log(os, PHX_OS_LOG_INFO, "%s queue dead at seq %llu after two kills: soft reset",
                       a.queue->gfx ? "gfx" : "compute", (unsigned long long)a.seq);
            const Status r = softReset();
            if (r != Status::Ok)
                phx_os_log(os, PHX_OS_LOG_ERROR,
                           "sched: soft reset from watchdog stage 3 failed (%d); device lost latched", (int)r);
            break;   // the reset restarted every queue: nothing is left to act on
        } else if (a.stage == 4) {
            phx_os_log(os, PHX_OS_LOG_ERROR,
                       "%s queue dead at seq %llu: reset retry cap (%u in %u ms) reached; latching device lost",
                       a.queue->gfx ? "gfx" : "compute", (unsigned long long)a.seq, resetRetryMax,
                       resetRetryWindowMs);
            break;
        }
    }
}

} // namespace phx::sched
} // namespace phx
