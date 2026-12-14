// SPDX-License-Identifier: MIT
// ip/gfxoff.cpp — the opt-in idle GFXOFF controller (see gfxoff.h for the register/message facts and the safety
// contract). Default OFF and fail closed: with debug.phx_gfxoff = 0 this file performs no MMIO and no SMU write.
#include "phx_ip.h"
#include "ip/gfxoff.h"

namespace phx {
namespace ip {

static int32_t stateValue(Gfxoff::State s) { return static_cast<int32_t>(s); }

Status Gfxoff::init(phx_os_ctx *os, GfxoffIo *io, bool enabled, uint32_t idleMs) {
    os_ = os;
    io_ = io;
    idleMs_ = idleMs;
    enabled_ = enabled ? 1 : 0;
    state_ = enabled ? stateValue(State::Armed) : stateValue(State::Disabled);
    lastUseNs_ = os ? phx_os_time_ns(os) : 0;
    // Rank Client: the SMU leaf (rank Smu) may legally be taken beneath it, and no caller ever holds this lock
    // across gpuLock (the shell takes holds at the selector / scheduler boundary).
    lock_ = phx_os_mutex_alloc(os, "phx-gfxoff", PHX_OS_RANK_CLIENT);
    return lock_ ? Status::Ok : Status::NoMemory;
}

void Gfxoff::destroy() {
    if (lock_) {
        phx_os_mutex_free(lock_);
        lock_ = nullptr;
    }
    io_ = nullptr;
    os_ = nullptr;
}

// DisallowGfxOff, then wait for GFX to answer on the bus again. lock_ held. On a refusal the hold stands (GFX may
// still be parked): allowed_ stays true so the next hold or shutdown retries, and the state reports Refused.
Status Gfxoff::powerUpLocked() {
    if (!io_) return Status::NotReady;
    if (!io_->smu(kGfxoffMsgDisallowGfxOff, 0)) {
        if (errors_ != UINT32_MAX) errors_++;
        state_ = stateValue(State::Refused);
        return Status::Faulted;
    }
    if (wakes_ != UINT32_MAX) wakes_++;
    bool up = io_->rd(kGfxoffRegGrbmStatus) != 0;
    for (uint32_t i = 0; !up && i < kGfxoffGrbmPolls; i++) {
        io_->delayUs(kGfxoffGrbmDelayUs);
        up = io_->rd(kGfxoffRegGrbmStatus) != 0;
    }
    if (!up) {
        if (errors_ != UINT32_MAX) errors_++;
        state_ = stateValue(State::Refused);
        return Status::Timeout;
    }
    allowed_ = false;
    state_ = stateValue(State::Armed);
    return Status::Ok;
}

// Arm the RLC's power gating (only when enabling) and send AllowGfxOff. lock_ held.
Status Gfxoff::armAndAllowLocked(uint64_t nowNs) {
    (void)nowNs;
    if (!io_) return Status::NotReady;
    // The gate the RLC uses is what makes the SMU's AllowGfxOff effective; both registers are lost with every
    // bring-up, so they are checked (not assumed) each time GFXOFF is armed. Inside RLC safe mode, as the live v1
    // gfxOffCheck did.
    if (io_->rd(kGfxoffRegRlcPgCntl) != kGfxoffRlcPgCntlGfxOn) {
        io_->wr(kGfxoffRegRlcSafeMode, kGfxoffRlcSafeModeEnter);
        for (uint32_t i = 0; i < kGfxoffSafeModePolls && (io_->rd(kGfxoffRegRlcSafeMode) & 1u); i++)
            io_->delayUs(1);
        io_->wr(kGfxoffRegRlcPgCntl, kGfxoffRlcPgCntlGfxOn);
        io_->wr(kGfxoffRegRlcPgDelay3, kGfxoffRlcPgDelay3Gc1101);
        io_->wr(kGfxoffRegRlcSafeMode, kGfxoffRlcSafeModeExit);
    }
    if (!io_->smu(kGfxoffMsgAllowGfxOff, 0)) {
        if (errors_ != UINT32_MAX) errors_++;
        state_ = stateValue(State::Refused);
        return Status::Faulted;
    }
    allowed_ = true;
    if (entries_ != UINT32_MAX) entries_++;
    state_ = stateValue(State::Allowed);
    return Status::Ok;
}

void Gfxoff::setEnabled(bool on) {
    if (!lock_) return;
    phx_os_mutex_lock(lock_);
    const bool now = __atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) != 0;
    if (on == now) {
        phx_os_mutex_unlock(lock_);
        return;
    }
    __atomic_store_n(&enabled_, on ? 1 : 0, __ATOMIC_RELEASE);
    if (on) {
        state_ = stateValue(State::Armed);
        if (os_) lastUseNs_ = phx_os_time_ns(os_);
    } else {
        // Turning the gate off must restore the safe non-GFXOFF state BEFORE the write returns: a parked GFX
        // with a register write behind it is exactly the fault class PR #25 documents.
        if (allowed_) (void)powerUpLocked();
        if (!allowed_) state_ = stateValue(State::Disabled);
    }
    phx_os_mutex_unlock(lock_);
}

void Gfxoff::shutdown() {
    if (!lock_) return;
    phx_os_mutex_lock(lock_);
    __atomic_store_n(&enabled_, 0, __ATOMIC_RELEASE);
    if (allowed_) (void)powerUpLocked();
    if (!allowed_) state_ = stateValue(State::Disabled);
    phx_os_mutex_unlock(lock_);
}

Gfxoff::Hold Gfxoff::disallow() {
    if (!lock_) return Hold::Failed;
    // Default-off fast path: no lock, no MMIO, no SMU. This is the invariant that keeps debug.phx_gfxoff=0
    // byte-identical to the v0.4.0 boot/runtime register traffic.
    if (!__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) return Hold::NotNeeded;
    phx_os_mutex_lock(lock_);
    if (os_) lastUseNs_ = phx_os_time_ns(os_);
    if (refcount_ != INT64_MAX) refcount_++;
    Hold h = Hold::Held;
    if (allowed_) {
        const Status r = powerUpLocked();   // the caller is about to touch GC registers/a ring
        h = r == Status::Ok ? Hold::Held : Hold::Failed;
    }
    phx_os_mutex_unlock(lock_);
    return h;
}

void Gfxoff::allow() {
    if (!lock_) return;
    phx_os_mutex_lock(lock_);
    if (refcount_ > 0) refcount_--;
    if (os_) lastUseNs_ = phx_os_time_ns(os_);
    if (refcount_ == 0 && state_ == stateValue(State::Allowed) && !allowed_)
        state_ = stateValue(State::Armed);
    phx_os_mutex_unlock(lock_);
}

Status Gfxoff::tick(uint64_t nowNs, bool queuesIdle, bool vcnActive, bool resetting) {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);

    if (!__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) {
        const bool parked = allowed_;
        if (parked) (void)powerUpLocked();
        if (!allowed_) state_ = stateValue(State::Disabled);
        phx_os_mutex_unlock(lock_);
        return Status::Ok;
    }
    if (allowed_) {   // already parked; nothing to do until a hold takes it back
        state_ = stateValue(State::Allowed);
        phx_os_mutex_unlock(lock_);
        return Status::Ok;
    }
    // Everything that must keep GFX powered (a hold, VCN, an in-flight queue, a fault/reset) restarts the idle
    // window, so GFXOFF is only ever armed on a genuinely quiet device.
    if (refcount_ > 0 || vcnActive || resetting || !queuesIdle) {
        lastUseNs_ = nowNs;
        state_ = stateValue(State::Armed);
        phx_os_mutex_unlock(lock_);
        return Status::NotReady;
    }
    if (!io_ || !io_->ready()) {   // SMU/GFX/MES not proven up: wait without counting an error
        state_ = stateValue(State::Armed);
        phx_os_mutex_unlock(lock_);
        return Status::NotReady;
    }
    const uint64_t idleNs = static_cast<uint64_t>(idleMs_) * 1000000ull;
    if (idleNs && (nowNs < lastUseNs_ || nowNs - lastUseNs_ < idleNs)) {
        state_ = stateValue(State::Armed);
        phx_os_mutex_unlock(lock_);
        return Status::NotReady;
    }
    // The RLC's CGCG gate asks every engine; a halted SDMA0 never answers, so GFXOFF must be refused outright
    // (EBUSY, no retry) rather than armed into a state the RLC cannot enter.
    const uint32_t f32 = io_->rd(kGfxoffRegSdma0F32Cntl);
    sdmaOk_ = (f32 & kGfxoffSdmaHaltBit) ? 0 : 1;
    if (!sdmaOk_) {
        if (errors_ != UINT32_MAX) errors_++;
        state_ = stateValue(State::Refused);
        phx_os_mutex_unlock(lock_);
        return Status::Busy;
    }
    Status r = armAndAllowLocked(nowNs);
    if (r != Status::Ok) {
        state_ = stateValue(State::Refused);
        phx_os_mutex_unlock(lock_);
        return Status::Busy;
    }
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

bool Gfxoff::enabled() { return __atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) != 0; }
bool Gfxoff::allowed() {
    if (!lock_) return false;
    phx_os_mutex_lock(lock_);
    const bool a = allowed_;
    phx_os_mutex_unlock(lock_);
    return a;
}
int32_t Gfxoff::state() {
    if (!lock_) return 0;
    phx_os_mutex_lock(lock_);
    const int32_t s = state_;
    phx_os_mutex_unlock(lock_);
    return s;
}
int32_t Gfxoff::refcount() {
    if (!lock_) return 0;
    phx_os_mutex_lock(lock_);
    const int32_t n = static_cast<int32_t>(refcount_);
    phx_os_mutex_unlock(lock_);
    return n;
}
uint32_t Gfxoff::entries() {
    if (!lock_) return 0;
    phx_os_mutex_lock(lock_);
    const uint32_t n = entries_;
    phx_os_mutex_unlock(lock_);
    return n;
}
uint32_t Gfxoff::errors() {
    if (!lock_) return 0;
    phx_os_mutex_lock(lock_);
    const uint32_t n = errors_;
    phx_os_mutex_unlock(lock_);
    return n;
}
uint32_t Gfxoff::wakes() {
    if (!lock_) return 0;
    phx_os_mutex_lock(lock_);
    const uint32_t n = wakes_;
    phx_os_mutex_unlock(lock_);
    return n;
}
int32_t Gfxoff::sdmaOk() {
    if (!lock_) return -1;
    phx_os_mutex_lock(lock_);
    const int32_t v = sdmaOk_;
    phx_os_mutex_unlock(lock_);
    return v;
}

} // namespace phx::ip
} // namespace phx