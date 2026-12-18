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
    refcount_ = 0;
    sdmaOk_ = -1;
    refusal_ = static_cast<int32_t>(Refusal::None);
    __atomic_store_n(&faultDisabled_, 0, __ATOMIC_RELEASE);
    entryUs_ = 0;
    sdma_ = SdmaDiag{};
    entries_ = errors_ = wakes_ = 0;
    __atomic_store_n(&allowed_, 0, __ATOMIC_RELEASE);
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

void Gfxoff::noteRefusalLocked(Refusal r, bool count) {
    refusal_ = static_cast<int32_t>(r);
    if (count && errors_ != UINT32_MAX) errors_++;
}

void Gfxoff::sampleSdmaLocked() {
    sdma_.f32 = io_->rd(kGfxoffRegSdma0F32Cntl);
    sdma_.cntl = io_->rd(kGfxoffRegSdma0Cntl);
    sdma_.cgcg = io_->rd(kGfxoffRegSdma0RlcCgcg);
    sdma_.status = io_->rd(kGfxoffRegSdma0Status);
    sdma_.rbCntl = io_->rd(kGfxoffRegSdma0RbCntl);
    sdma_.sampled = true;
}

// DisallowGfxOff, then wait for GFX to answer on the bus again. lock_ held. On a refusal the hold stands (GFX may
// still be parked): allowed_ stays true so the next hold or shutdown retries, and the state reports Refused.
// GRBM_STATUS (0x2004) reads 0 while GC is powered down; 0xFFFFFFFF is an unreachable/invalid decode, not proof
// that GFX came up.
Status Gfxoff::powerUpLocked() {
    if (!io_) return Status::NotReady;
    if (!io_->smu(kGfxoffMsgDisallowGfxOff, 0)) {
        noteRefusalLocked(Refusal::SmuDisallowFailed, true);
        state_ = stateValue(State::Refused);
        return Status::Faulted;
    }
    if (wakes_ != UINT32_MAX) wakes_++;
    const uint32_t first = io_->rd(kGfxoffRegGrbmStatus);
    bool up = first != 0 && first != 0xFFFFFFFFu;
    for (uint32_t i = 0; !up && i < kGfxoffGrbmPolls; i++) {
        io_->delayUs(kGfxoffGrbmDelayUs);
        const uint32_t v = io_->rd(kGfxoffRegGrbmStatus);
        up = v != 0 && v != 0xFFFFFFFFu;
    }
    if (!up) {
        noteRefusalLocked(Refusal::GfxWakeTimeout, true);
        state_ = stateValue(State::Refused);
        return Status::Timeout;
    }
    __atomic_store_n(&allowed_, 0, __ATOMIC_RELEASE);
    refusal_ = static_cast<int32_t>(Refusal::None);
    state_ = stateValue(State::Armed);
    return Status::Ok;
}

// Arm the RLC's power gating (only when enabling) and send AllowGfxOff. lock_ held.
Status Gfxoff::armAndAllowLocked(uint64_t nowNs) {
    if (!io_) return Status::NotReady;
    const uint64_t t0 = nowNs ? nowNs : (os_ ? phx_os_time_ns(os_) : 0);
    // The gate the RLC uses is what makes the SMU's AllowGfxOff effective; both registers are lost with every
    // bring-up, so they are checked (not assumed) each time GFXOFF is armed. Inside RLC safe mode, as the live v1
    // gfxOffCheck did. A safe-mode poll that never clears, or a read-back mismatch, fails closed before Allow.
    const uint32_t pgCntl = io_->rd(kGfxoffRegRlcPgCntl);
    const uint32_t pgDelay3 = io_->rd(kGfxoffRegRlcPgDelay3);
    if (pgCntl != kGfxoffRlcPgCntlGfxOn || pgDelay3 != kGfxoffRlcPgDelay3Gc1101) {
        io_->wr(kGfxoffRegRlcSafeMode, kGfxoffRlcSafeModeEnter);
        bool entered = (io_->rd(kGfxoffRegRlcSafeMode) & 1u) == 0;
        for (uint32_t i = 0; !entered && i < kGfxoffSafeModePolls; i++) {
            io_->delayUs(1);
            entered = (io_->rd(kGfxoffRegRlcSafeMode) & 1u) == 0;
        }
        if (!entered) {
            noteRefusalLocked(Refusal::RlcArmUnverified, true);
            state_ = stateValue(State::Refused);
            return Status::Timeout;
        }
        io_->wr(kGfxoffRegRlcPgCntl, kGfxoffRlcPgCntlGfxOn);
        io_->wr(kGfxoffRegRlcPgDelay3, kGfxoffRlcPgDelay3Gc1101);
        io_->wr(kGfxoffRegRlcSafeMode, kGfxoffRlcSafeModeExit);
        if (io_->rd(kGfxoffRegRlcPgCntl) != kGfxoffRlcPgCntlGfxOn ||
            io_->rd(kGfxoffRegRlcPgDelay3) != kGfxoffRlcPgDelay3Gc1101) {
            noteRefusalLocked(Refusal::RlcArmUnverified, true);
            state_ = stateValue(State::Refused);
            return Status::Faulted;
        }
    }
    if (!io_->smu(kGfxoffMsgAllowGfxOff, 0)) {
        noteRefusalLocked(Refusal::SmuAllowFailed, true);
        state_ = stateValue(State::Refused);
        return Status::Faulted;
    }
    const uint64_t t1 = os_ ? phx_os_time_ns(os_) : t0;
    if (t1 >= t0) {
        const uint64_t us = (t1 - t0) / 1000ull;
        entryUs_ = us > 0x7FFFFFFFull ? 0x7FFFFFFF : static_cast<int32_t>(us);
    }
    __atomic_store_n(&allowed_, 1, __ATOMIC_RELEASE);
    if (entries_ != UINT32_MAX) entries_++;
    refusal_ = static_cast<int32_t>(Refusal::None);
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
        __atomic_store_n(&faultDisabled_, 0, __ATOMIC_RELEASE);
        state_ = stateValue(State::Armed);
        if (os_) lastUseNs_ = phx_os_time_ns(os_);
    } else {
        // Turning the gate off must restore the safe non-GFXOFF state BEFORE the write returns: a parked GFX
        // with a register write behind it is exactly the fault class PR #25 documents.
        if (__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) (void)powerUpLocked();
        if (!__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) state_ = stateValue(State::Disabled);
    }
    phx_os_mutex_unlock(lock_);
}

void Gfxoff::shutdown() {
    if (!lock_) return;
    phx_os_mutex_lock(lock_);
    __atomic_store_n(&enabled_, 0, __ATOMIC_RELEASE);
    if (__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) (void)powerUpLocked();
    if (!__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) state_ = stateValue(State::Disabled);
    phx_os_mutex_unlock(lock_);
}

Status Gfxoff::faultDisable() {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    const bool wasEnabled = __atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) != 0;
    const bool wasParked = __atomic_load_n(&allowed_, __ATOMIC_ACQUIRE) != 0;
    __atomic_store_n(&enabled_, 0, __ATOMIC_RELEASE);
    Status r = Status::Ok;
    if (wasParked) r = powerUpLocked();
    if (wasEnabled || wasParked) {
        if (!__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) {
            state_ = stateValue(State::Disabled);
            refusal_ = static_cast<int32_t>(Refusal::FaultDisabled);
            __atomic_store_n(&faultDisabled_, 1, __ATOMIC_RELEASE);
        }
    }
    phx_os_mutex_unlock(lock_);
    return r;
}

Status Gfxoff::unhaltSdma() {
    if (!lock_ || !io_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    if (!io_->ready()) {
        phx_os_mutex_unlock(lock_);
        return Status::NotReady;
    }
    // Never touch SDMA0 GC registers while GFXOFF is parked: wake GFX first, fail closed on timeout.
    if (__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) {
        const Status wake = powerUpLocked();
        if (wake != Status::Ok) {
            phx_os_mutex_unlock(lock_);
            return wake;
        }
    }
    // Verify GFX decode is live before writing SDMA0 registers (0 or 0xFFFFFFFF = unpowered / invalid BAR decode).
    const uint32_t grbm = io_->rd(kGfxoffRegGrbmStatus);
    if (grbm == 0 || grbm == 0xFFFFFFFFu) {
        noteRefusalLocked(Refusal::GfxWakeTimeout, true);
        state_ = stateValue(State::Refused);
        phx_os_mutex_unlock(lock_);
        return Status::NotReady;
    }
    const uint32_t f32Orig = io_->rd(kGfxoffRegSdma0F32Cntl);
    const uint32_t cntlOrig = io_->rd(kGfxoffRegSdma0Cntl);
    const uint32_t cgcgOrig = io_->rd(kGfxoffRegSdma0RlcCgcg);
    if (f32Orig == 0xFFFFFFFFu || cntlOrig == 0xFFFFFFFFu || cgcgOrig == 0xFFFFFFFFu) {
        noteRefusalLocked(Refusal::SdmaHalted, true);
        sdmaOk_ = 0;
        phx_os_mutex_unlock(lock_);
        return Status::Faulted;
    }
    const bool alreadyReady = (f32Orig & kGfxoffSdmaHaltBit) == 0 &&
                              (cntlOrig & kGfxoffSdmaCntlCgcg) != 0 &&
                              (cgcgOrig & kGfxoffSdmaCgcgIntEn) != 0;
    if (!alreadyReady) {
        // Same minimal, verified sequence as Linux sdma_v6_0_gfx_resume / mes11_bootstrap::sdmaUnhalt:
        // clear F32 HALT, set SDMA0_CNTL bit 28, set SDMA0_RLC_CGCG_CTRL.CGCG_INT_ENABLE, then read back.
        io_->wr(kGfxoffRegSdma0F32Cntl, f32Orig & ~kGfxoffSdmaHaltBit);
        io_->wr(kGfxoffRegSdma0Cntl, cntlOrig | kGfxoffSdmaCntlCgcg);
        io_->wr(kGfxoffRegSdma0RlcCgcg, cgcgOrig | kGfxoffSdmaCgcgIntEn);
    }
    sampleSdmaLocked();
    const bool halted = (sdma_.f32 & kGfxoffSdmaHaltBit) != 0;
    const bool cgcgReady = (sdma_.cntl & kGfxoffSdmaCntlCgcg) != 0 &&
                           (sdma_.cgcg & kGfxoffSdmaCgcgIntEn) != 0;
    if (halted || !cgcgReady) {
        // Fail closed: restore HALT (and control registers if we modified them) so SDMA0 is never left half-armed.
        if (!alreadyReady) {
            io_->wr(kGfxoffRegSdma0F32Cntl, f32Orig | kGfxoffSdmaHaltBit);
            io_->wr(kGfxoffRegSdma0Cntl, cntlOrig);
            io_->wr(kGfxoffRegSdma0RlcCgcg, cgcgOrig);
            sampleSdmaLocked();
        }
        sdmaOk_ = (sdma_.f32 & kGfxoffSdmaHaltBit) ? 0 : 1;
        noteRefusalLocked(halted ? Refusal::SdmaHalted : Refusal::SdmaCgcgNotReady, true);
        phx_os_mutex_unlock(lock_);
        return Status::Faulted;
    }
    sdmaOk_ = 1;
    if (refusal_ == static_cast<int32_t>(Refusal::SdmaHalted) ||
        refusal_ == static_cast<int32_t>(Refusal::SdmaCgcgNotReady) ||
        refusal_ == static_cast<int32_t>(Refusal::GfxWakeTimeout)) {
        refusal_ = static_cast<int32_t>(Refusal::None);
    }
    if (os_) lastUseNs_ = phx_os_time_ns(os_);
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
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
    if (__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) {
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
    if (refcount_ == 0 && state_ == stateValue(State::Allowed) && !__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE))
        state_ = stateValue(State::Armed);
    phx_os_mutex_unlock(lock_);
}

Status Gfxoff::tick(uint64_t nowNs, bool queuesIdle, bool vcnActive, bool resetting) {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);

    if (!__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) {
        const bool wasParked = __atomic_load_n(&allowed_, __ATOMIC_ACQUIRE) != 0;
        if (wasParked) (void)powerUpLocked();
        if (!__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) state_ = stateValue(State::Disabled);
        phx_os_mutex_unlock(lock_);
        return Status::Ok;
    }
    if (__atomic_load_n(&allowed_, __ATOMIC_ACQUIRE)) {
        // Already parked. If a previous DisallowGfxOff/power-up failed, state_ is Refused while allowed_ stays
        // true: retry the wake here and fail closed rather than masking the refusal as Allowed.
        if (state_ == stateValue(State::Refused)) {
            const Status r = powerUpLocked();
            if (r != Status::Ok) {
                phx_os_mutex_unlock(lock_);
                return Status::Busy;
            }
            lastUseNs_ = nowNs;   // GFX just came back: restart the idle window before re-arming
            phx_os_mutex_unlock(lock_);
            return Status::NotReady;
        }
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
    // (EBUSY, no retry) rather than armed into a state the RLC cannot enter. With HALT clear, the two control
    // bits Linux programs in sdma_v6_0_gfx_resume (SDMA0_CNTL bit 28, SDMA0_RLC_CGCG_CTRL bit 1) must also be
    // present: without them the CGCG handshake is not armed even if the engine is running.
    sampleSdmaLocked();
    const bool halted = (sdma_.f32 & kGfxoffSdmaHaltBit) != 0;
    sdmaOk_ = halted ? 0 : 1;
    if (halted) {
        const bool first = refusal_ != static_cast<int32_t>(Refusal::SdmaHalted);
        noteRefusalLocked(Refusal::SdmaHalted, first);
        state_ = stateValue(State::Refused);
        phx_os_mutex_unlock(lock_);
        return Status::Busy;
    }
    if ((sdma_.cntl & kGfxoffSdmaCntlCgcg) == 0 || (sdma_.cgcg & kGfxoffSdmaCgcgIntEn) == 0) {
        const bool first = refusal_ != static_cast<int32_t>(Refusal::SdmaCgcgNotReady);
        noteRefusalLocked(Refusal::SdmaCgcgNotReady, first);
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
    const bool a = __atomic_load_n(&allowed_, __ATOMIC_ACQUIRE) != 0;
    phx_os_mutex_unlock(lock_);
    return a;
}
bool Gfxoff::parked() {
    return __atomic_load_n(&allowed_, __ATOMIC_ACQUIRE) != 0;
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
int32_t Gfxoff::refusalReason() {
    if (!lock_) return 0;
    phx_os_mutex_lock(lock_);
    const int32_t v = refusal_;
    phx_os_mutex_unlock(lock_);
    return v;
}
bool Gfxoff::faultDisabled() {
    return __atomic_load_n(&faultDisabled_, __ATOMIC_ACQUIRE) != 0;
}
int32_t Gfxoff::lastEntryUs() {
    if (!lock_) return 0;
    phx_os_mutex_lock(lock_);
    const int32_t v = entryUs_;
    phx_os_mutex_unlock(lock_);
    return v;
}
Gfxoff::SdmaDiag Gfxoff::sdmaDiag() {
    SdmaDiag d{};
    if (!lock_) return d;
    phx_os_mutex_lock(lock_);
    d = sdma_;
    phx_os_mutex_unlock(lock_);
    return d;
}

} // namespace phx::ip
} // namespace phx