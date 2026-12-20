// SPDX-License-Identifier: MIT
// ip/sdma6.cpp — SDMA 6.0.1 (gfx1103 / Phoenix) stop, resume, quiesce, and timeout recovery block.
//
// Pure phx_core implementation (no OS headers, no STL, no RTTI/exceptions).
// Aligned with AMD Linux sdma_v6_0.c stop/resume/soft-reset sequencing and the NullArc GFXOFF
// fail-closed contract:
//   * Default-OFF at boot: earlyInit / hwInit NEVER unhalt SDMA0 automatically, preserving
//     v0.4.0/build-36 boot parity and avoiding unrequested SDMA state changes when GFXOFF is off.
//   * When SDMA0 IS running (e.g. opt-in unhalt via boot --sdma or debug.phx_gfxoff_sdma_unhalt=1):
//     - suspend / hwFini quiesce any active ring (drain RPTR == WPTR & STATUS_REG idle), disable
//       IB/RB/doorbell with MMIO readback flush, and cleanly halt F32 while snapshotting ring,
//       doorbell, RPTR/WPTR, CNTL, and CGCG state;
//     - resume restores the saved geometry (WPTR inside MINOR_PTR_UPDATE 1->0 window), CNTL bit 28,
//       RLC_CGCG_CTRL bit 1, doorbell/ring enables (only if previously enabled), and clears F32.HALT
//       with strict readback verification;
//     - soft_reset / recover performs bounded drain -> forced IB/RB/doorbell disable -> F32 halt &
//       reset pulse -> safe WPTR/RPTR realignment -> verified clean restart (or fail-closed halt).
//   * Any recovery/stop/resume fault fails closed (SDMA0 forced halted, fault counter incremented,
//     and GFXOFF auto-disarmed via the registered fault hook).
#include "phx_ip.h"
#include "ip/sdma6.h"

namespace phx {
namespace ip {

namespace {

// Adapts phx_os_ctx MMIO/delay primitives to Sdma6Io for the production IP DAG block.
class OsSdma6Io final : public Sdma6Io {
public:
    void bind(phx_os_ctx *os) { os_ = os; }
    phx_os_ctx *os() const { return os_; }

    uint32_t rd(uint32_t reg) override {
        return os_ ? phx_os_mmio_read(os_, reg) : 0xFFFFFFFFu;
    }
    void wr(uint32_t reg, uint32_t val) override {
        if (os_) phx_os_mmio_write(os_, reg, val);
    }
    void delayUs(uint32_t us) override {
        if (os_ && us > 0) phx_os_delay_us(os_, us);
    }

private:
    phx_os_ctx *os_ = nullptr;
};

struct Sdma6BlockCtx {
    OsSdma6Io       osIo;
    Sdma6Controller ctrl;
    bool            boundOs = false;
};

static Sdma6BlockCtx gSdmaCtx;

static bool isInvalidReg(uint32_t v) { return v == 0xFFFFFFFFu; }

} // namespace

// ---- Sdma6Controller -------------------------------------------------------------------------------------

void Sdma6Controller::init(Sdma6Io *io, uint32_t drainPolls, uint32_t pollDelayUs) {
    io_ = io;
    drainPolls_ = drainPolls ? drainPolls : kSdma6DefaultDrainPolls;
    pollDelayUs_ = pollDelayUs ? pollDelayUs : kSdma6DefaultPollDelayUs;
    saved_ = Sdma6SavedState{};
    stats_ = Sdma6Stats{};
    stats_.halted = true;
}

void Sdma6Controller::setFaultHook(Sdma6FaultHook hook, void *ctx) {
    faultHook_ = hook;
    faultHookCtx_ = ctx;
}

void Sdma6Controller::clearFaultLatch() {
    stats_.faultLatched = false;
    stats_.lastFault = static_cast<uint32_t>(Sdma6Fault::None);
}

Sdma6Stats Sdma6Controller::stats() const { return stats_; }

bool Sdma6Controller::barAlive() const {
    if (!io_) return false;
    const uint32_t grbm = io_->rd(kSdma6RegGrbmStatus);
    return grbm != 0u && !isInvalidReg(grbm);
}

void Sdma6Controller::writeFlush(uint32_t reg, uint32_t val) {
    io_->wr(reg, val);
    // Readback flush enforces PCIe/MMIO write ordering before proceeding to the next control step.
    (void)io_->rd(reg);
}

void Sdma6Controller::writeWptrWindow(uint32_t lo, uint32_t hi) {
    // SDMA 6.0.1 requires WPTR updates inside MINOR_PTR_UPDATE = 1 .. 0 (Linux sdma_v6_0_gfx_resume_instance).
    writeFlush(kSdma6RegGfxMinorPtrUpd, 1u);
    io_->wr(kSdma6RegGfxRbWptr, lo);
    io_->wr(kSdma6RegGfxRbWptrHi, hi);
    writeFlush(kSdma6RegGfxMinorPtrUpd, 0u);
}

void Sdma6Controller::forceHaltFailClosed() {
    if (!io_) return;
    // Best-effort disable of IB/RB/doorbell and assert F32 HALT so a faulted engine never runs wild.
    const uint32_t ib = io_->rd(kSdma6RegGfxIbCntl);
    if (!isInvalidReg(ib) && (ib & kSdma6IbEnableBit)) {
        writeFlush(kSdma6RegGfxIbCntl, ib & ~kSdma6IbEnableBit);
    }
    const uint32_t rb = io_->rd(kSdma6RegGfxRbCntl);
    if (!isInvalidReg(rb) && (rb & kSdma6RbEnableBit)) {
        writeFlush(kSdma6RegGfxRbCntl, rb & ~kSdma6RbEnableBit);
    }
    const uint32_t db = io_->rd(kSdma6RegGfxDoorbell);
    if (!isInvalidReg(db) && (db & kSdma6DoorbellEnableBit)) {
        writeFlush(kSdma6RegGfxDoorbell, db & ~kSdma6DoorbellEnableBit);
    }
    const uint32_t f32 = io_->rd(kSdma6RegF32Cntl);
    if (!isInvalidReg(f32)) {
        writeFlush(kSdma6RegF32Cntl, f32 | kSdma6F32HaltBit);
    } else if (saved_.valid && !isInvalidReg(saved_.f32Cntl)) {
        writeFlush(kSdma6RegF32Cntl, saved_.f32Cntl | kSdma6F32HaltBit);
    }
    stats_.halted = true;
}

Status Sdma6Controller::recordFault(Sdma6Fault f, Status st, bool disarmGfxoff) {
    if (stats_.faults != UINT32_MAX) stats_.faults++;
    stats_.lastFault = static_cast<uint32_t>(f);
    stats_.faultLatched = true;
    if (disarmGfxoff && faultHook_) {
        if (stats_.gfxoffDisarms != UINT32_MAX) stats_.gfxoffDisarms++;
        faultHook_(faultHookCtx_, f);
    }
    return st;
}

bool Sdma6Controller::isIdle() const {
    if (!io_) return true;
    const uint32_t grbm = io_->rd(kSdma6RegGrbmStatus);
    if (grbm == 0u || isInvalidReg(grbm)) {
        // GC unpowered or BAR unreadable: cannot prove active work; treat halted/unpowered consistently
        // with legacy stub (never block caller teardown), while explicit stop/resume check barAlive().
        return true;
    }
    const uint32_t f32 = io_->rd(kSdma6RegF32Cntl);
    if (isInvalidReg(f32)) return false;
    if ((f32 & kSdma6F32HaltBit) != 0u) return true;

    const uint32_t status = io_->rd(kSdma6RegStatus);
    if (isInvalidReg(status)) return false;
    if ((status & kSdma6StatusIdleMask) != kSdma6StatusIdleMask) return false;

    const uint32_t rb = io_->rd(kSdma6RegGfxRbCntl);
    if (isInvalidReg(rb)) return false;
    if ((rb & kSdma6RbEnableBit) != 0u) {
        const uint32_t rLo = io_->rd(kSdma6RegGfxRbRptr);
        const uint32_t rHi = io_->rd(kSdma6RegGfxRbRptrHi);
        const uint32_t wLo = io_->rd(kSdma6RegGfxRbWptr);
        const uint32_t wHi = io_->rd(kSdma6RegGfxRbWptrHi);
        if (rLo != wLo || rHi != wHi) return false;
    }
    return true;
}

Status Sdma6Controller::drainAndWaitIdle() {
    if (!io_) return Status::NotReady;
    if (!barAlive()) return Status::NotReady;

    for (uint32_t i = 0; i <= drainPolls_; i++) {
        const uint32_t status = io_->rd(kSdma6RegStatus);
        const uint32_t rb = io_->rd(kSdma6RegGfxRbCntl);
        if (isInvalidReg(status) || isInvalidReg(rb)) {
            return Status::Faulted;
        }
        bool ringEmpty = true;
        if ((rb & kSdma6RbEnableBit) != 0u) {
            const uint32_t rLo = io_->rd(kSdma6RegGfxRbRptr);
            const uint32_t rHi = io_->rd(kSdma6RegGfxRbRptrHi);
            const uint32_t wLo = io_->rd(kSdma6RegGfxRbWptr);
            const uint32_t wHi = io_->rd(kSdma6RegGfxRbWptrHi);
            ringEmpty = (rLo == wLo) && (rHi == wHi);
        }
        const bool engineIdle = (status & kSdma6StatusIdleMask) == kSdma6StatusIdleMask;
        if (ringEmpty && engineIdle) {
            return Status::Ok;
        }
        if (i < drainPolls_) io_->delayUs(pollDelayUs_);
    }
    if (stats_.drainTimeouts != UINT32_MAX) stats_.drainTimeouts++;
    return Status::Timeout;
}

Status Sdma6Controller::stop() {
    if (!io_) return Status::Ok;
    if (!barAlive()) {
        return recordFault(Sdma6Fault::InvalidBarDecode, Status::NotReady, true);
    }

    const uint32_t f32 = io_->rd(kSdma6RegF32Cntl);
    const uint32_t cntl = io_->rd(kSdma6RegCntl);
    const uint32_t cgcg = io_->rd(kSdma6RegRlcCgcgCtrl);
    const uint32_t rbCntl = io_->rd(kSdma6RegGfxRbCntl);
    const uint32_t ibCntl = io_->rd(kSdma6RegGfxIbCntl);
    const uint32_t db = io_->rd(kSdma6RegGfxDoorbell);
    if (isInvalidReg(f32) || isInvalidReg(cntl) || isInvalidReg(cgcg) ||
        isInvalidReg(rbCntl) || isInvalidReg(ibCntl) || isInvalidReg(db)) {
        return recordFault(Sdma6Fault::InvalidBarDecode, Status::Faulted, true);
    }

    // Snapshot full engine + ring + doorbell state before mutating anything.
    saved_.f32Cntl = f32;
    saved_.cntl = cntl;
    saved_.rlcCgcg = cgcg;
    saved_.rbCntl = rbCntl;
    saved_.rbBase = io_->rd(kSdma6RegGfxRbBase);
    saved_.rbBaseHi = io_->rd(kSdma6RegGfxRbBaseHi);
    saved_.rbRptr = io_->rd(kSdma6RegGfxRbRptr);
    saved_.rbRptrHi = io_->rd(kSdma6RegGfxRbRptrHi);
    saved_.rbWptr = io_->rd(kSdma6RegGfxRbWptr);
    saved_.rbWptrHi = io_->rd(kSdma6RegGfxRbWptrHi);
    saved_.rptrAddrHi = io_->rd(kSdma6RegGfxRbRptrAddrHi);
    saved_.rptrAddrLo = io_->rd(kSdma6RegGfxRbRptrAddrLo);
    saved_.wptrPollAddrHi = io_->rd(kSdma6RegGfxWptrPollAddrHi);
    saved_.wptrPollAddrLo = io_->rd(kSdma6RegGfxWptrPollAddrLo);
    saved_.ibCntl = ibCntl;
    saved_.doorbell = db;
    saved_.doorbellOffset = io_->rd(kSdma6RegGfxDoorbellOff);
    saved_.wasUnhalted = (f32 & kSdma6F32HaltBit) == 0u;
    saved_.rbWasEnabled = (rbCntl & kSdma6RbEnableBit) != 0u;
    saved_.ibWasEnabled = (ibCntl & kSdma6IbEnableBit) != 0u;
    saved_.doorbellWasEnabled = (db & kSdma6DoorbellEnableBit) != 0u;
    saved_.valid = true;

    // Fast path when SDMA0 is already halted and ring/IB/doorbell are disabled (default-off baseline).
    if (!saved_.wasUnhalted && !saved_.rbWasEnabled && !saved_.ibWasEnabled && !saved_.doorbellWasEnabled) {
        stats_.halted = true;
        stats_.quiesced = true;
        if (stats_.stops != UINT32_MAX) stats_.stops++;
        return Status::Ok;
    }

    // Step 1: Drain active ring & wait for engine idle before tearing down queue enables.
    if (saved_.wasUnhalted) {
        const Status drain = drainAndWaitIdle();
        if (drain != Status::Ok) {
            forceHaltFailClosed();
            const Sdma6Fault fault = (drain == Status::Timeout)
                                         ? Sdma6Fault::DrainTimeout
                                         : Sdma6Fault::InvalidBarDecode;
            return recordFault(fault, drain, true);
        }
        // Re-capture RPTR/WPTR after drain so saved pointers reflect the drained ring watermark.
        saved_.rbRptr = io_->rd(kSdma6RegGfxRbRptr);
        saved_.rbRptrHi = io_->rd(kSdma6RegGfxRbRptrHi);
        saved_.rbWptr = io_->rd(kSdma6RegGfxRbWptr);
        saved_.rbWptrHi = io_->rd(kSdma6RegGfxRbWptrHi);
    }

    // Step 2: Quiesce IB -> RB -> Doorbell in strict order with readback flush after each control write.
    if (saved_.ibWasEnabled) {
        writeFlush(kSdma6RegGfxIbCntl, ibCntl & ~kSdma6IbEnableBit);
    }
    if (saved_.rbWasEnabled) {
        writeFlush(kSdma6RegGfxRbCntl, rbCntl & ~kSdma6RbEnableBit);
    }
    if (saved_.doorbellWasEnabled) {
        writeFlush(kSdma6RegGfxDoorbell, db & ~kSdma6DoorbellEnableBit);
    }

    // Step 3: Assert F32 HALT and verify readback.
    writeFlush(kSdma6RegF32Cntl, f32 | kSdma6F32HaltBit);
    const uint32_t f32After = io_->rd(kSdma6RegF32Cntl);
    if (isInvalidReg(f32After) || (f32After & kSdma6F32HaltBit) == 0u) {
        return recordFault(Sdma6Fault::HaltVerifyFailed, Status::Faulted, true);
    }

    stats_.halted = true;
    stats_.quiesced = true;
    if (stats_.stops != UINT32_MAX) stats_.stops++;
    return Status::Ok;
}

Status Sdma6Controller::resume(bool forceUnhalt) {
    if (!io_) return Status::Ok;

    // Default-OFF parity: if SDMA0 was halted when stopped and the caller did not explicitly request
    // unhalt, leave it halted without touching hardware registers.
    if (!forceUnhalt && (!saved_.valid || !saved_.wasUnhalted)) {
        stats_.quiesced = false;
        return Status::Ok;
    }

    if (!barAlive()) {
        return recordFault(Sdma6Fault::InvalidBarDecode, Status::NotReady, true);
    }

    const uint32_t curF32 = io_->rd(kSdma6RegF32Cntl);
    const uint32_t curCntl = io_->rd(kSdma6RegCntl);
    const uint32_t curCgcg = io_->rd(kSdma6RegRlcCgcgCtrl);
    if (isInvalidReg(curF32) || isInvalidReg(curCntl) || isInvalidReg(curCgcg)) {
        return recordFault(Sdma6Fault::InvalidBarDecode, Status::Faulted, true);
    }

    // Ensure F32 is halted while reprogramming ring/doorbell/pointer state (Linux sdma_v6_0_gfx_resume).
    const uint32_t baseF32 = saved_.valid ? saved_.f32Cntl : curF32;
    if ((curF32 & kSdma6F32HaltBit) == 0u) {
        writeFlush(kSdma6RegF32Cntl, curF32 | kSdma6F32HaltBit);
    }

    // Restore ring geometry, RPTR/WPTR, writeback/poll addresses, and doorbell if a ring was configured.
    if (saved_.valid && (saved_.rbWasEnabled || saved_.doorbellWasEnabled || saved_.ibWasEnabled)) {
        // Disable RB while programming base/pointers so the engine cannot fetch partial addresses.
        writeFlush(kSdma6RegGfxRbCntl, saved_.rbCntl & ~kSdma6RbEnableBit);

        io_->wr(kSdma6RegGfxRbBase, saved_.rbBase);
        io_->wr(kSdma6RegGfxRbBaseHi, saved_.rbBaseHi);
        io_->wr(kSdma6RegGfxRbRptr, saved_.rbRptr);
        io_->wr(kSdma6RegGfxRbRptrHi, saved_.rbRptrHi);
        io_->wr(kSdma6RegGfxRbRptrAddrHi, saved_.rptrAddrHi);
        io_->wr(kSdma6RegGfxRbRptrAddrLo, saved_.rptrAddrLo);
        io_->wr(kSdma6RegGfxWptrPollAddrHi, saved_.wptrPollAddrHi);
        io_->wr(kSdma6RegGfxWptrPollAddrLo, saved_.wptrPollAddrLo);
        writeWptrWindow(saved_.rbWptr, saved_.rbWptrHi);

        io_->wr(kSdma6RegGfxDoorbellOff, saved_.doorbellOffset);
        writeFlush(kSdma6RegGfxDoorbell, saved_.doorbell);
    }

    // Restore engine control + CGCG interrupt enable (required for RLC GFXOFF handshake).
    const uint32_t wantCntl = (saved_.valid ? saved_.cntl : curCntl) | kSdma6CntlAutoCtxSwEn;
    const uint32_t wantCgcg = (saved_.valid ? saved_.rlcCgcg : curCgcg) | kSdma6RlcCgcgIntEn;
    writeFlush(kSdma6RegCntl, wantCntl);
    writeFlush(kSdma6RegRlcCgcgCtrl, wantCgcg);

    // Clear F32.HALT (and soft-reset bit if set) with readback flush.
    const uint32_t wantF32 = baseF32 & ~(kSdma6F32HaltBit | kSdma6F32SoftResetBit);
    writeFlush(kSdma6RegF32Cntl, wantF32);

    // Re-enable RB and IB only if they were enabled prior to stop.
    if (saved_.valid && saved_.rbWasEnabled) {
        writeFlush(kSdma6RegGfxRbCntl, saved_.rbCntl | kSdma6RbEnableBit);
    }
    if (saved_.valid && saved_.ibWasEnabled) {
        writeFlush(kSdma6RegGfxIbCntl, saved_.ibCntl | kSdma6IbEnableBit);
    }

    // Strict readback verification of every critical control register.
    const uint32_t rbF32 = io_->rd(kSdma6RegF32Cntl);
    const uint32_t rbCntl = io_->rd(kSdma6RegCntl);
    const uint32_t rbCgcg = io_->rd(kSdma6RegRlcCgcgCtrl);
    bool ok = !isInvalidReg(rbF32) && !isInvalidReg(rbCntl) && !isInvalidReg(rbCgcg) &&
              (rbF32 & kSdma6F32HaltBit) == 0u &&
              (rbCntl & kSdma6CntlAutoCtxSwEn) != 0u &&
              (rbCgcg & kSdma6RlcCgcgIntEn) != 0u;

    if (ok && saved_.valid && saved_.rbWasEnabled) {
        const uint32_t gotRb = io_->rd(kSdma6RegGfxRbCntl);
        const uint32_t gotWLo = io_->rd(kSdma6RegGfxRbWptr);
        const uint32_t gotWHi = io_->rd(kSdma6RegGfxRbWptrHi);
        if (isInvalidReg(gotRb) || (gotRb & kSdma6RbEnableBit) == 0u ||
            gotWLo != saved_.rbWptr || gotWHi != saved_.rbWptrHi) {
            ok = false;
        }
    }
    if (ok && saved_.valid && saved_.doorbellWasEnabled) {
        const uint32_t gotDb = io_->rd(kSdma6RegGfxDoorbell);
        if (isInvalidReg(gotDb) || (gotDb & kSdma6DoorbellEnableBit) == 0u) {
            ok = false;
        }
    }
    if (ok && saved_.valid && saved_.ibWasEnabled) {
        const uint32_t gotIb = io_->rd(kSdma6RegGfxIbCntl);
        if (isInvalidReg(gotIb) || (gotIb & kSdma6IbEnableBit) == 0u) {
            ok = false;
        }
    }

    if (!ok) {
        forceHaltFailClosed();
        // Restore original CNTL/CGCG on failed unhalt so we never leave half-armed CGCG bits.
        if (!isInvalidReg(curCntl)) writeFlush(kSdma6RegCntl, curCntl);
        if (!isInvalidReg(curCgcg)) writeFlush(kSdma6RegRlcCgcgCtrl, curCgcg);
        return recordFault(Sdma6Fault::ResumeVerifyFail, Status::Faulted, true);
    }

    stats_.halted = false;
    stats_.quiesced = false;
    if (stats_.resumes != UINT32_MAX) stats_.resumes++;
    return Status::Ok;
}

Status Sdma6Controller::recover(bool restartIfWasRunning) {
    if (!io_) return Status::Ok;
    if (!barAlive()) {
        return recordFault(Sdma6Fault::InvalidBarDecode, Status::NotReady, true);
    }

    const uint32_t f32 = io_->rd(kSdma6RegF32Cntl);
    const uint32_t cntl = io_->rd(kSdma6RegCntl);
    const uint32_t cgcg = io_->rd(kSdma6RegRlcCgcgCtrl);
    const uint32_t rbCntl = io_->rd(kSdma6RegGfxRbCntl);
    const uint32_t ibCntl = io_->rd(kSdma6RegGfxIbCntl);
    const uint32_t db = io_->rd(kSdma6RegGfxDoorbell);
    if (isInvalidReg(f32) || isInvalidReg(cntl) || isInvalidReg(cgcg) ||
        isInvalidReg(rbCntl) || isInvalidReg(ibCntl) || isInvalidReg(db)) {
        return recordFault(Sdma6Fault::InvalidBarDecode, Status::Faulted, true);
    }

    const bool wasRunning = (f32 & kSdma6F32HaltBit) == 0u;
    const bool rbWasEn = (rbCntl & kSdma6RbEnableBit) != 0u;
    const bool ibWasEn = (ibCntl & kSdma6IbEnableBit) != 0u;
    const bool dbWasEn = (db & kSdma6DoorbellEnableBit) != 0u;

    // Default-OFF no-op: if SDMA0 is already halted with nothing enabled, recovery touches nothing.
    if (!wasRunning && !rbWasEn && !ibWasEn && !dbWasEn) {
        stats_.halted = true;
        return Status::Ok;
    }

    // Snapshot geometry before forced reset.
    saved_.f32Cntl = f32;
    saved_.cntl = cntl;
    saved_.rlcCgcg = cgcg;
    saved_.rbCntl = rbCntl;
    saved_.rbBase = io_->rd(kSdma6RegGfxRbBase);
    saved_.rbBaseHi = io_->rd(kSdma6RegGfxRbBaseHi);
    saved_.rbRptr = io_->rd(kSdma6RegGfxRbRptr);
    saved_.rbRptrHi = io_->rd(kSdma6RegGfxRbRptrHi);
    saved_.rbWptr = io_->rd(kSdma6RegGfxRbWptr);
    saved_.rbWptrHi = io_->rd(kSdma6RegGfxRbWptrHi);
    saved_.rptrAddrHi = io_->rd(kSdma6RegGfxRbRptrAddrHi);
    saved_.rptrAddrLo = io_->rd(kSdma6RegGfxRbRptrAddrLo);
    saved_.wptrPollAddrHi = io_->rd(kSdma6RegGfxWptrPollAddrHi);
    saved_.wptrPollAddrLo = io_->rd(kSdma6RegGfxWptrPollAddrLo);
    saved_.ibCntl = ibCntl;
    saved_.doorbell = db;
    saved_.doorbellOffset = io_->rd(kSdma6RegGfxDoorbellOff);
    saved_.wasUnhalted = wasRunning;
    saved_.rbWasEnabled = rbWasEn;
    saved_.ibWasEnabled = ibWasEn;
    saved_.doorbellWasEnabled = dbWasEn;
    saved_.valid = true;

    // Step 1: Bounded drain attempt; a drain timeout triggers recovery escalation + GFXOFF disarm.
    bool timedOut = false;
    if (wasRunning) {
        const Status drain = drainAndWaitIdle();
        if (drain == Status::Timeout) {
            timedOut = true;
        } else if (drain != Status::Ok) {
            forceHaltFailClosed();
            return recordFault(Sdma6Fault::InvalidBarDecode, drain, true);
        }
    }

    // Step 2: Quiesce IB -> RB -> Doorbell with readback flush so no new submissions enter during reset.
    if (ibWasEn) writeFlush(kSdma6RegGfxIbCntl, ibCntl & ~kSdma6IbEnableBit);
    if (rbWasEn) writeFlush(kSdma6RegGfxRbCntl, rbCntl & ~kSdma6RbEnableBit);
    if (dbWasEn) writeFlush(kSdma6RegGfxDoorbell, db & ~kSdma6DoorbellEnableBit);

    // Step 3: Assert F32 HALT + soft-reset pulse, wait settle window, release reset bit while still halted.
    writeFlush(kSdma6RegF32Cntl, f32 | kSdma6F32HaltBit | kSdma6F32SoftResetBit);
    io_->delayUs(kSdma6DefaultResetDelayUs);
    writeFlush(kSdma6RegF32Cntl, (f32 | kSdma6F32HaltBit) & ~kSdma6F32SoftResetBit);

    const uint32_t f32Halted = io_->rd(kSdma6RegF32Cntl);
    if (isInvalidReg(f32Halted) || (f32Halted & kSdma6F32HaltBit) == 0u) {
        return recordFault(Sdma6Fault::ResetTimeout, Status::Faulted, true);
    }

    // Step 4: Drop wedged ring backlog cleanly by aligning WPTR = RPTR (and re-capturing RPTR) so a
    // restarted engine never replays the hung command stream or leaks stale doorbell/VMID work.
    if (rbWasEn) {
        const uint32_t rLo = io_->rd(kSdma6RegGfxRbRptr);
        const uint32_t rHi = io_->rd(kSdma6RegGfxRbRptrHi);
        if (isInvalidReg(rLo) || isInvalidReg(rHi)) {
            return recordFault(Sdma6Fault::InvalidBarDecode, Status::Faulted, true);
        }
        saved_.rbRptr = rLo;
        saved_.rbRptrHi = rHi;
        saved_.rbWptr = rLo;
        saved_.rbWptrHi = rHi;
        writeWptrWindow(rLo, rHi);
    }

    stats_.halted = true;
    stats_.quiesced = true;
    if (stats_.recoveries != UINT32_MAX) stats_.recoveries++;

    // Always disarm GFXOFF on a timeout-triggered recovery so the GPU stays powered until operator review.
    if (timedOut) {
        (void)recordFault(Sdma6Fault::DrainTimeout, Status::Timeout, true);
    }

    if (!restartIfWasRunning || !wasRunning) {
        return timedOut ? Status::Timeout : Status::Ok;
    }

    // Step 5: Re-arm engine cleanly from the aligned snapshot (verifies all readbacks; fails closed on error).
    const Status r = resume(/*forceUnhalt*/ false);
    if (r != Status::Ok) return r;
    return timedOut ? Status::Timeout : Status::Ok;
}

// ---- IP DAG block glue (ip_table.cpp / phx_ip.h) ---------------------------------------------------------

// Resolve a block ctx pointer safely: only dereference when it points at our bound Sdma6BlockCtx
// (tests that bypass sdma6Bind() and pass a dummy pointer stay safe no-ops without UB).
static Sdma6BlockCtx *sdma6CtxOf(void *ctx) {
    return (ctx == &gSdmaCtx) ? &gSdmaCtx : nullptr;
}

static Status earlyInit(void *) { return Status::Ok; }

// Default-OFF at boot: hwInit MUST NOT unhalt SDMA0 automatically (preserves build-36 boot parity and
// ensures opt-in GFXOFF remains gated on explicit SDMA0 unhalt).
static Status hwInit(void *) { return Status::Ok; }

static Status suspend(void *ctx) {
    Sdma6BlockCtx *s = sdma6CtxOf(ctx);
    if (!s || !s->boundOs) return Status::Ok;
    // In simulator tests where BAR0 GRBM_STATUS is unpopulated (0), leave default-off tests undisturbed
    // unless SDMA0 was actually unhalted. Check F32/GRBM non-destructively first.
    const uint32_t grbm = s->osIo.rd(kSdma6RegGrbmStatus);
    if (grbm == 0u || grbm == 0xFFFFFFFFu) return Status::Ok;
    return s->ctrl.stop();
}

static Status resumeOp(void *ctx) {
    Sdma6BlockCtx *s = sdma6CtxOf(ctx);
    if (!s || !s->boundOs) return Status::Ok;
    if (!s->ctrl.savedState().valid || !s->ctrl.savedState().wasUnhalted) return Status::Ok;
    return s->ctrl.resume(false);
}

static bool isIdleOp(void *ctx) {
    Sdma6BlockCtx *s = sdma6CtxOf(ctx);
    if (!s || !s->boundOs) return true;
    return s->ctrl.isIdle();
}

static Status softResetOp(void *ctx) {
    Sdma6BlockCtx *s = sdma6CtxOf(ctx);
    if (!s || !s->boundOs) return Status::Ok;
    const uint32_t grbm = s->osIo.rd(kSdma6RegGrbmStatus);
    if (grbm == 0u || grbm == 0xFFFFFFFFu) return Status::Ok;
    // On a GPU soft-reset, quiesce & halt any active SDMA0 cleanly (do NOT auto-restart into GFXOFF:
    // schedSoftReset already disarms GFXOFF fail-closed).
    const Status r = s->ctrl.recover(/*restartIfWasRunning*/ false);
    // Timeout recovery halted SDMA0 safely and disarmed GFXOFF; return Ok so remaining IP blocks can
    // complete Device::softReset() cleanly, while retaining the fault counter and latch in sdma6Stats().
    return (r == Status::Timeout) ? Status::Ok : r;
}

static Status hwFini(void *ctx) {
    Sdma6BlockCtx *s = sdma6CtxOf(ctx);
    if (!s || !s->boundOs) return Status::Ok;
    const uint32_t grbm = s->osIo.rd(kSdma6RegGrbmStatus);
    if (grbm == 0u || grbm == 0xFFFFFFFFu) return Status::Ok;
    const uint32_t f32 = s->osIo.rd(kSdma6RegF32Cntl);
    if (f32 == 0xFFFFFFFFu || (f32 & kSdma6F32HaltBit) != 0u) return Status::Ok;
    (void)s->ctrl.stop();
    return Status::Ok;
}

void sdma6Bind(phx_os_ctx *os, void **ctxOut) {
    gSdmaCtx.osIo.bind(os);
    gSdmaCtx.boundOs = (os != nullptr);
    gSdmaCtx.ctrl.init(os ? static_cast<Sdma6Io *>(&gSdmaCtx.osIo) : nullptr);
    if (ctxOut) *ctxOut = &gSdmaCtx;
}

void sdma6Bind(void **ctxOut) {
    sdma6Bind(nullptr, ctxOut);
}

void sdma6SetFaultHook(Sdma6FaultHook hook, void *ctx) {
    gSdmaCtx.ctrl.setFaultHook(hook, ctx);
}

Sdma6Stats sdma6Stats() {
    return gSdmaCtx.ctrl.stats();
}

Ops sdma6Ops() {
    Ops o{};
    o.early_init = earlyInit;
    o.hw_init = hwInit;
    o.suspend = suspend;
    o.resume = resumeOp;
    o.is_idle = isIdleOp;
    o.soft_reset = softResetOp;
    o.hw_fini = hwFini;
    return o;
}

} // namespace phx::ip
} // namespace phx
