// SPDX-License-Identifier: MIT
// sched/recovery.cpp — Scheduler wrappers around phx_ctx_recovery (Item 127 / Phase 2).
//
// All methods serialize via gpuLock (rank Gpu) and operate on static, bounded storage embedded inside
// Scheduler (zero heap allocation, zero large stack frames on watchdog/submit/reset paths).
#include "phx_sched.h"

namespace phx {
namespace sched {

// Linux AMDGPU_CTX_QUERY2_FLAGS_* bit definitions (amdgpu_drm.h, MIT):
//   bit 0: RESET             (a reset has occurred affecting this context)
//   bit 1: RESET_IN_PROGRESS (reset currently underway)
//   bit 2: VRAMLOST          (device soft-reset dropped context state)
//   bit 3: GUILTY            (this context was guilty of hanging/faulting the GPU)
//   bit 4: RAS_CE            (reserved)
//   bit 5: RAS_UE            (reserved)
static constexpr uint32_t kAmdgpuCtxFlagReset           = (1u << 0);
static constexpr uint32_t kAmdgpuCtxFlagVramLost        = (1u << 2);
static constexpr uint32_t kAmdgpuCtxFlagGuilty          = (1u << 3);

bool Scheduler::isCtxRegisteredLocked(uint32_t ctx) const {
    if (ctx == 0u) return false;
    for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
        if (recovery.entries[i].state != PHX_CTX_STATE_FREE &&
            recovery.entries[i].ctx_id == ctx) {
            return true;
        }
    }
    return false;
}

void Scheduler::classifyQueueLocked(const Queue &c, uint64_t done, bool creditInnocentDrop) {
    uint32_t n = 0u;
    const uint32_t tail = c.tail;
    for (uint32_t i = c.head; i != tail && n < kDepth; i++) {
        const uint32_t slot = i & (kDepth - 1u);
        recoveryBatch[n].seq    = histLoad(&c.fseq[slot]);
        recoveryBatch[n].ctx_id = c.fctx[slot];
        recoveryBatch[n].vmid   = c.fvmid[slot];
        recoveryBatch[n].pid    = c.fpid[slot];
        n++;
    }
    (void)phx_ctx_recovery_classify_batch(&recovery, recoveryBatch, n, done,
                                          creditInnocentDrop, &recoveryClass);
}

bool Scheduler::registerCtx(uint32_t ctx, int32_t pid, phx_ctx_role_t role, uint64_t nowNs) {
    if (!gpuLock || ctx == 0u) return false;
    phx_os_mutex_lock(gpuLock);
    if (role != PHX_CTX_ROLE_COMPOSITOR) {
        for (uint32_t i = 0; i < kPidQuarantine; i++)
            if (pid > 0 && pidQuarantine[i].pid == pid) { phx_os_mutex_unlock(gpuLock); return false; }
    }
    const phx_ctx_rec_status_t st = phx_ctx_recovery_register(&recovery, ctx, pid, role, nowNs);
    phx_os_mutex_unlock(gpuLock);
    return st == PHX_CTX_REC_OK || st == PHX_CTX_REC_ERR_EXISTS;
}

bool Scheduler::isPidQuarantined(int32_t pid, phx_ctx_role_t role) const {
    if (!gpuLock || pid <= 0 || role == PHX_CTX_ROLE_COMPOSITOR) return false;
    phx_os_mutex_lock(gpuLock);
    const bool found = isPidQuarantinedLocked(pid);
    phx_os_mutex_unlock(gpuLock); return found;
}

bool Scheduler::isPidQuarantinedLocked(int32_t pid) const {
    if (pid <= 0) return false;
    for (uint32_t i = 0; i < kPidQuarantine; i++) if (pidQuarantine[i].pid == pid) return true;
    return false;
}

bool Scheduler::isCtxCompositorLocked(uint32_t ctx) const {
    for (uint32_t i = 0; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++)
        if (recovery.entries[i].state != PHX_CTX_STATE_FREE && recovery.entries[i].ctx_id == ctx)
            return recovery.entries[i].role == PHX_CTX_ROLE_COMPOSITOR;
    return false;
}

void Scheduler::recordPidQuarantineLocked(int32_t pid, phx_ctx_role_t role, uint32_t reason, uint64_t nowNs) {
    if (!gpuLock || pid <= 0 || role == PHX_CTX_ROLE_COMPOSITOR) return;
    for (uint32_t i = 0; i < kPidQuarantine; i++) if (pidQuarantine[i].pid == pid) {
        if (pidQuarantine[i].faults != 0xffffffffu) pidQuarantine[i].faults++;
        pidQuarantine[i].reason = reason; pidQuarantine[i].lastNs = nowNs; return;
    }
    PidQuarantine &e = pidQuarantine[pidQuarantineClock++ % kPidQuarantine];
    e = PidQuarantine{pid, 1, reason, nowNs};
}

void Scheduler::recordPidQuarantine(int32_t pid, phx_ctx_role_t role, uint32_t reason, uint64_t nowNs) {
    if (!gpuLock) return;
    phx_os_mutex_lock(gpuLock);
    recordPidQuarantineLocked(pid, role, reason, nowNs);
    phx_os_mutex_unlock(gpuLock);
}

void Scheduler::unregisterCtx(uint32_t ctx) {
    if (!gpuLock || ctx == 0u) return;
    phx_os_mutex_lock(gpuLock);
    (void)phx_ctx_recovery_unregister(&recovery, ctx);
    phx_os_mutex_unlock(gpuLock);
}

uint32_t Scheduler::purgePid(int32_t pid) {
    if (!gpuLock || pid <= 0) return 0u;
    phx_os_mutex_lock(gpuLock);
    const uint32_t n = phx_ctx_recovery_purge_pid(&recovery, pid);
    phx_os_mutex_unlock(gpuLock);
    return n;
}

bool Scheduler::ctxRecoveryEntry(uint32_t ctx, phx_ctx_entry_t *out) const {
    if (!gpuLock || !out || ctx == 0u) return false;
    phx_os_mutex_lock(gpuLock);
    const phx_ctx_rec_status_t st = phx_ctx_recovery_get_entry(&recovery, ctx, out);
    phx_os_mutex_unlock(gpuLock);
    return st == PHX_CTX_REC_OK;
}

void Scheduler::ctxRecoveryStats(phx_ctx_recovery_stats_t *out) const {
    if (!gpuLock || !out) return;
    phx_os_mutex_lock(gpuLock);
    (void)phx_ctx_recovery_get_stats(&recovery, out);
    phx_os_mutex_unlock(gpuLock);
}

uint32_t Scheduler::ctxQueryState2Flags(uint32_t ctx) const {
    if (!gpuLock) return 0u;
    uint32_t flags = 0u;
    phx_os_mutex_lock(gpuLock);
    if (ctx != 0u) {
        for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
            const phx_ctx_entry_t &e = recovery.entries[i];
            if (e.state == PHX_CTX_STATE_FREE || e.ctx_id != ctx) continue;
            const bool guilty = (e.hang_count > 0u) || (e.page_fault_count > 0u) ||
                                (e.state == PHX_CTX_STATE_BANNED);
            const bool anyReset = guilty || (e.innocent_drops > 0u) || (e.soft_resets > 0u);
            if (anyReset) flags |= kAmdgpuCtxFlagReset;
            if (e.soft_resets > 0u || e.innocent_drops > 0u) flags |= kAmdgpuCtxFlagVramLost;
            if (guilty) flags |= kAmdgpuCtxFlagGuilty;
            break;
        }
    }
    if (recovery.fail_closed) {
        flags |= kAmdgpuCtxFlagReset | kAmdgpuCtxFlagVramLost;
    }
    phx_os_mutex_unlock(gpuLock);
    return flags;
}

void Scheduler::ctxTelemetrySummary(uint32_t ctx, uint32_t *guiltyHangs, uint32_t *innocentDrops,
                                    uint32_t *stateRoleFlags, uint32_t *globalBansAndTrips) const {
    uint32_t hangs = 0u, innocent = 0u, stateRole = 0u, globalPacked = 0u;
    if (gpuLock) {
        phx_os_mutex_lock(gpuLock);
        if (ctx != 0u) {
            for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
                const phx_ctx_entry_t &e = recovery.entries[i];
                if (e.state == PHX_CTX_STATE_FREE || e.ctx_id != ctx) continue;
                hangs = e.hang_count;
                innocent = e.innocent_drops;
                stateRole = (static_cast<uint32_t>(e.state) & 0xFu) |
                            ((static_cast<uint32_t>(e.role) & 0xFu) << 4) |
                            ((e.state == PHX_CTX_STATE_BANNED ? 1u : 0u) << 8) |
                            ((recovery.fail_closed ? 1u : 0u) << 9);
                break;
            }
        }
        const uint32_t bans = recovery.stats.ctx_bans > 0xFFFFu ? 0xFFFFu : recovery.stats.ctx_bans;
        const uint32_t trips = recovery.stats.fail_closed_trips > 0xFFFFu ? 0xFFFFu : recovery.stats.fail_closed_trips;
        globalPacked = bans | (trips << 16);
        phx_os_mutex_unlock(gpuLock);
    }
    if (guiltyHangs) *guiltyHangs = hangs;
    if (innocentDrops) *innocentDrops = innocent;
    if (stateRoleFlags) *stateRoleFlags = stateRole;
    if (globalBansAndTrips) *globalBansAndTrips = globalPacked;
}

bool Scheduler::isCtxBanned(uint32_t ctx) const {
    if (!gpuLock) return false;
    bool banned = false;
    phx_os_mutex_lock(gpuLock);
    if (recovery.fail_closed) {
        banned = true;
        if (ctx != 0u) {
            for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
                const phx_ctx_entry_t &e = recovery.entries[i];
                if (e.state != PHX_CTX_STATE_FREE && e.ctx_id == ctx) {
                    if (e.role == PHX_CTX_ROLE_COMPOSITOR) banned = false;
                    break;
                }
            }
        }
    } else if (ctx != 0u) {
        for (uint32_t i = 0u; i < PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
            const phx_ctx_entry_t &e = recovery.entries[i];
            if (e.state != PHX_CTX_STATE_FREE && e.ctx_id == ctx) {
                banned = (e.role != PHX_CTX_ROLE_COMPOSITOR && e.state == PHX_CTX_STATE_BANNED);
                break;
            }
        }
    }
    phx_os_mutex_unlock(gpuLock);
    return banned;
}

void Scheduler::notePageFault(uint32_t ctx, uint32_t vmid, uint64_t nowNs) {
    if (!gpuLock || ctx == 0u) return;
    phx_os_mutex_lock(gpuLock);
    if (isCtxRegisteredLocked(ctx)) {
        phx_recovery_decision_t dec{};
        (void)phx_ctx_recovery_on_event(&recovery, ctx, vmid, PHX_HANG_EVENT_PAGE_FAULT, nowNs, &dec);
        __atomic_store_n(&recoveryFailClosed, recovery.fail_closed ? 1u : 0u, __ATOMIC_RELEASE);
    }
    phx_os_mutex_unlock(gpuLock);
}

void Scheduler::clearCtxFailClosed() {
    if (!gpuLock) return;
    phx_os_mutex_lock(gpuLock);
    (void)phx_ctx_recovery_clear_fail_closed(&recovery);
    __atomic_store_n(&recoveryFailClosed, 0u, __ATOMIC_RELEASE);
    phx_os_mutex_unlock(gpuLock);
}

} // namespace phx::sched
} // namespace phx
