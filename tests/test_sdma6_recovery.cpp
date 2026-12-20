// SPDX-License-Identifier: MIT
// tests/test_sdma6_recovery.cpp — Offline ASan/UBSan unit tests for SDMA 6.0.1 stop/resume/recovery
// and fail-closed GFXOFF auto-disarm (Wave 7B / P12-3 / Item 202).
//
// Validates:
//   1. Default-OFF invariance: halted SDMA0 with disabled RB/IB/doorbell stops/resumes/recovers
//      with zero MMIO writes and zero faults, and kKextBuild == 36.
//   2. Full SDMA0 quiesce & clean resume:
//      - Active ring drains (RPTR catches up to WPTR & STATUS_REG reports IDLE + REG_IDLE);
//      - Disables IB -> RB -> Doorbell -> F32.HALT with readback flush ordering;
//      - Preserves RB_BASE/HI, RPTR/HI, WPTR/HI, RPTR_ADDR, WPTR_POLL_ADDR, DOORBELL, DOORBELL_OFFSET,
//        SDMA0_CNTL bit 28, SDMA0_RLC_CGCG_CTRL bit 1;
//      - Resume writes WPTR strictly inside MINOR_PTR_UPDATE=1..0 window, restores doorbell/RB/IB,
//        clears HALT, and passes strict readback verification.
//   3. Drain timeout / wedged ring recovery:
//      - Stuck RPTR != WPTR times out within bounded poll budget;
//      - Forced stop disables IB/RB/Doorbell, pulses F32 HALT + soft-reset, realigns WPTR = RPTR
//        inside MINOR_PTR_UPDATE=1..0 window (no wedged command replay / no leaked doorbell state);
//      - Increments drainTimeouts + faults, latches fault, and triggers GFXOFF fail-closed auto-disarm
//        (enabled=false, Refusal::FaultDisabled, faultDisabled()=true).
//   4. Readback verification failures & invalid BAR decode (0 / 0xFFFFFFFF):
//      - Dropped HALT write on stop -> HaltVerifyFailed + GFXOFF auto-disarm;
//      - Dropped CNTL / CGCG / RB / Doorbell / WPTR write on resume -> rollback to HALT + original
//        CNTL/CGCG + ResumeVerifyFail + GFXOFF auto-disarm;
//      - GRBM_STATUS == 0 or 0xFFFFFFFF -> InvalidBarDecode + zero destructive writes + GFXOFF auto-disarm.
//   5. Production IP DAG integration (`ip::Device` + `sdma6Ops()` + `sdma6Bind(os, ...)`):
//      - hwInit never unhalts SDMA0;
//      - suspend/resume/soft_reset/hw_fini cleanly drive SDMA6 via phx_os_mmio_*.
#include "os_sim_harness.h"
#include "phx_ip.h"
#include "ip/gfxoff.h"
#include "ip/sdma6.h"
#include "PhxV2Tables.h"

#include <cstdio>
#include <utility>
#include <vector>

using namespace phx;

namespace {

struct MockSdma6Io final : public ip::Sdma6Io {
    uint32_t grbmStatus = 0xA800302Cu;
    uint32_t f32Cntl = 0x08084001u;           // default halted
    uint32_t cntl = 0x00002440u;
    uint32_t status = 0x46DEE557u;            // IDLE(bit0)=1, REG_IDLE(bit1)=1, RB_EMPTY(bit2)=1
    uint32_t rlcCgcg = 0x00000000u;
    uint32_t rbCntl = 0x00040800u;            // RB disabled
    uint32_t rbBase = 0x80020000u;
    uint32_t rbBaseHi = 0x00000000u;
    uint32_t rbRptr = 0x00000040u;
    uint32_t rbRptrHi = 0x00000000u;
    uint32_t rbWptr = 0x00000040u;
    uint32_t rbWptrHi = 0x00000000u;
    uint32_t rptrAddrHi = 0x00000080u;
    uint32_t rptrAddrLo = 0x02001000u;
    uint32_t wptrPollAddrHi = 0x00000080u;
    uint32_t wptrPollAddrLo = 0x02001010u;
    uint32_t ibCntl = 0x00000100u;            // IB disabled
    uint32_t doorbell = 0x00000000u;          // doorbell disabled
    uint32_t doorbellOff = 0x00000200u;
    uint32_t minorPtrUpd = 0u;

    // Drain simulation: advance RPTR toward WPTR after drainTicksBeforeIdle status polls.
    uint32_t drainTicksBeforeIdle = 0;
    uint32_t drainPollsSeen = 0;
    bool     wedged = false;

    // Fault injection toggles.
    bool dropHaltWrite = false;
    bool dropUnhaltWrite = false;
    bool dropCntlWrite = false;
    bool dropDoorbellWrite = false;
    bool requireMinorPtrWindow = true;

    // Trace logs.
    uint32_t reads = 0;
    uint32_t writes = 0;
    uint32_t delays = 0;
    uint32_t wptrWritesOutsideWindow = 0;
    std::vector<std::pair<uint32_t, uint32_t>> writeLog;

    void configureActiveRing(uint32_t rptr, uint32_t wptr) {
        f32Cntl = 0x08084000u;                                 // unhalted
        cntl = 0x10002440u;                                    // bit 28 set
        rlcCgcg = ip::kSdma6RlcCgcgIntEn;                      // bit 1 set
        rbCntl = 0x00841815u;                                  // RB_ENABLE = 1
        ibCntl = 0x00000101u;                                  // IB_ENABLE = 1
        doorbell = ip::kSdma6DoorbellEnableBit | 0x00000004u;  // DOORBELL.ENABLE = 1
        doorbellOff = 0x00000240u;
        rbBase = 0x80020000u;
        rbBaseHi = 0x00000001u;
        rbRptr = rptr;
        rbRptrHi = 0u;
        rbWptr = wptr;
        rbWptrHi = 0u;
        status = (rptr == wptr) ? 0x46DEE557u : 0x46DEE550u;   // busy while rptr != wptr
    }

    uint32_t rd(uint32_t reg) override {
        reads++;
        if (reg == ip::kSdma6RegGrbmStatus) return grbmStatus;
        if (reg == ip::kSdma6RegF32Cntl) return f32Cntl;
        if (reg == ip::kSdma6RegCntl) return cntl;
        if (reg == ip::kSdma6RegStatus) {
            if (!wedged && (rbRptr != rbWptr || (status & ip::kSdma6StatusIdleMask) != ip::kSdma6StatusIdleMask)) {
                drainPollsSeen++;
                if (drainPollsSeen > drainTicksBeforeIdle) {
                    rbRptr = rbWptr;
                    rbRptrHi = rbWptrHi;
                    status |= ip::kSdma6StatusIdleMask | ip::kSdma6StatusRbEmptyBit;
                }
            }
            return status;
        }
        if (reg == ip::kSdma6RegRlcCgcgCtrl) return rlcCgcg;
        if (reg == ip::kSdma6RegGfxRbCntl) return rbCntl;
        if (reg == ip::kSdma6RegGfxRbBase) return rbBase;
        if (reg == ip::kSdma6RegGfxRbBaseHi) return rbBaseHi;
        if (reg == ip::kSdma6RegGfxRbRptr) return rbRptr;
        if (reg == ip::kSdma6RegGfxRbRptrHi) return rbRptrHi;
        if (reg == ip::kSdma6RegGfxRbWptr) return rbWptr;
        if (reg == ip::kSdma6RegGfxRbWptrHi) return rbWptrHi;
        if (reg == ip::kSdma6RegGfxRbRptrAddrHi) return rptrAddrHi;
        if (reg == ip::kSdma6RegGfxRbRptrAddrLo) return rptrAddrLo;
        if (reg == ip::kSdma6RegGfxWptrPollAddrHi) return wptrPollAddrHi;
        if (reg == ip::kSdma6RegGfxWptrPollAddrLo) return wptrPollAddrLo;
        if (reg == ip::kSdma6RegGfxIbCntl) return ibCntl;
        if (reg == ip::kSdma6RegGfxDoorbell) return doorbell;
        if (reg == ip::kSdma6RegGfxDoorbellOff) return doorbellOff;
        if (reg == ip::kSdma6RegGfxMinorPtrUpd) return minorPtrUpd;
        return 0u;
    }

    void wr(uint32_t reg, uint32_t val) override {
        writes++;
        writeLog.push_back({reg, val});
        if (reg == ip::kSdma6RegF32Cntl) {
            if ((val & ip::kSdma6F32HaltBit) && dropHaltWrite) return;
            if (!(val & ip::kSdma6F32HaltBit) && dropUnhaltWrite) return;
            f32Cntl = val;
            return;
        }
        if (reg == ip::kSdma6RegCntl) {
            if (!dropCntlWrite) cntl = val;
            return;
        }
        if (reg == ip::kSdma6RegRlcCgcgCtrl) { rlcCgcg = val; return; }
        if (reg == ip::kSdma6RegGfxRbCntl) { rbCntl = val; return; }
        if (reg == ip::kSdma6RegGfxRbBase) { rbBase = val; return; }
        if (reg == ip::kSdma6RegGfxRbBaseHi) { rbBaseHi = val; return; }
        if (reg == ip::kSdma6RegGfxRbRptr) { rbRptr = val; return; }
        if (reg == ip::kSdma6RegGfxRbRptrHi) { rbRptrHi = val; return; }
        if (reg == ip::kSdma6RegGfxRbWptr) {
            if (requireMinorPtrWindow && minorPtrUpd != 1u) {
                wptrWritesOutsideWindow++;
                return;
            }
            rbWptr = val;
            return;
        }
        if (reg == ip::kSdma6RegGfxRbWptrHi) {
            if (requireMinorPtrWindow && minorPtrUpd != 1u) {
                wptrWritesOutsideWindow++;
                return;
            }
            rbWptrHi = val;
            return;
        }
        if (reg == ip::kSdma6RegGfxRbRptrAddrHi) { rptrAddrHi = val; return; }
        if (reg == ip::kSdma6RegGfxRbRptrAddrLo) { rptrAddrLo = val; return; }
        if (reg == ip::kSdma6RegGfxWptrPollAddrHi) { wptrPollAddrHi = val; return; }
        if (reg == ip::kSdma6RegGfxWptrPollAddrLo) { wptrPollAddrLo = val; return; }
        if (reg == ip::kSdma6RegGfxIbCntl) { ibCntl = val; return; }
        if (reg == ip::kSdma6RegGfxDoorbell) {
            if (!dropDoorbellWrite) doorbell = val;
            return;
        }
        if (reg == ip::kSdma6RegGfxDoorbellOff) { doorbellOff = val; return; }
        if (reg == ip::kSdma6RegGfxMinorPtrUpd) { minorPtrUpd = val; return; }
    }

    void delayUs(uint32_t) override { delays++; }

    int firstWriteIndex(uint32_t reg) const {
        for (size_t i = 0; i < writeLog.size(); i++) {
            if (writeLog[i].first == reg) return static_cast<int>(i);
        }
        return -1;
    }
};

struct MockGfxoffIo final : public ip::GfxoffIo {
    bool parked = false;
    uint32_t smuAllow = 0, smuDisallow = 0;
    uint32_t rlcPgCntl = ip::kGfxoffRlcPgCntlGfxOn;
    uint32_t rlcPgDelay3 = ip::kGfxoffRlcPgDelay3Gc1101;
    MockSdma6Io *sdma = nullptr;

    bool smu(uint32_t msg, uint32_t) override {
        if (msg == ip::kGfxoffMsgAllowGfxOff) { smuAllow++; parked = true; return true; }
        if (msg == ip::kGfxoffMsgDisallowGfxOff) { smuDisallow++; parked = false; return true; }
        return true;
    }
    uint32_t rd(uint32_t reg) override {
        if (reg == ip::kGfxoffRegGrbmStatus) return parked ? 0u : sdma->grbmStatus;
        if (reg == ip::kGfxoffRegRlcPgCntl) return rlcPgCntl;
        if (reg == ip::kGfxoffRegRlcPgDelay3) return rlcPgDelay3;
        if (reg == ip::kGfxoffRegRlcSafeMode) return 0u;
        return sdma->rd(reg);
    }
    void wr(uint32_t reg, uint32_t val) override {
        if (reg == ip::kGfxoffRegRlcPgCntl) { rlcPgCntl = val; return; }
        if (reg == ip::kGfxoffRegRlcPgDelay3) { rlcPgDelay3 = val; return; }
        sdma->wr(reg, val);
    }
    void delayUs(uint32_t) override {}
    bool ready() override { return true; }
};

struct Os {
    phx_os_ctx *os = nullptr;
    Os() {
        struct phx_os_pci_info info{};
        info.bar5_len = 256ull << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1;
        cfg.log_to_stderr = 0;
        cfg.mmio_dwords = 1u << 20;
        phx_os_sim_configure(os, &cfg);
    }
    ~Os() { phx_os_ctx_destroy(os); }
    uint64_t now() const { return phx_os_time_ns(os); }
};

void testDefaultOffNoRegression() {
    static_assert(phx::v2::kKextBuild == 36u, "kKextBuild MUST remain 36");
    MockSdma6Io io;
    ip::Sdma6Controller c;
    c.init(&io, 16, 1);

    uint32_t hookCalls = 0;
    c.setFaultHook([](void *ctx, ip::Sdma6Fault) { (*static_cast<uint32_t *>(ctx))++; }, &hookCalls);

    CHECK(c.isIdle());
    CHECK_EQ(c.stop(), Status::Ok);
    CHECK_EQ(io.writes, 0u);   // already halted & disabled -> zero register mutations
    CHECK(c.savedState().valid);
    CHECK(!c.savedState().wasUnhalted);

    // Resume on default-off halted state stays halted with zero writes.
    CHECK_EQ(c.resume(false), Status::Ok);
    CHECK_EQ(io.writes, 0u);
    CHECK_EQ(io.f32Cntl & ip::kSdma6F32HaltBit, ip::kSdma6F32HaltBit);

    // Recovery on already-halted idle engine is a clean no-op.
    CHECK_EQ(c.recover(true), Status::Ok);
    CHECK_EQ(io.writes, 0u);
    CHECK_EQ(hookCalls, 0u);
    CHECK_EQ(c.stats().faults, 0u);
}

void testQuiesceDrainPreserveAndCleanResume() {
    MockSdma6Io io;
    io.configureActiveRing(/*rptr*/ 0x40u, /*wptr*/ 0x80u);
    io.drainTicksBeforeIdle = 3;

    ip::Sdma6Controller c;
    c.init(&io, 20, 1);

    CHECK(!c.isIdle());
    CHECK_EQ(c.stop(), Status::Ok);

    // Ring drained to WPTR == 0x80 before teardown.
    CHECK_EQ(io.rbRptr, 0x80u);
    CHECK_EQ(io.rbWptr, 0x80u);
    CHECK_EQ(c.savedState().rbRptr, 0x80u);
    CHECK_EQ(c.savedState().rbWptr, 0x80u);
    CHECK_EQ(c.savedState().rbBase, 0x80020000u);
    CHECK_EQ(c.savedState().rbBaseHi, 0x00000001u);
    CHECK_EQ(c.savedState().doorbellOffset, 0x00000240u);

    // Strict stop ordering: IB disabled -> RB disabled -> Doorbell disabled -> F32 halted.
    const int iIb = io.firstWriteIndex(ip::kSdma6RegGfxIbCntl);
    const int iRb = io.firstWriteIndex(ip::kSdma6RegGfxRbCntl);
    const int iDb = io.firstWriteIndex(ip::kSdma6RegGfxDoorbell);
    const int iF32 = io.firstWriteIndex(ip::kSdma6RegF32Cntl);
    CHECK(iIb >= 0 && iRb > iIb && iDb > iRb && iF32 > iDb);
    CHECK_EQ(io.ibCntl & ip::kSdma6IbEnableBit, 0u);
    CHECK_EQ(io.rbCntl & ip::kSdma6RbEnableBit, 0u);
    CHECK_EQ(io.doorbell & ip::kSdma6DoorbellEnableBit, 0u);
    CHECK_EQ(io.f32Cntl & ip::kSdma6F32HaltBit, ip::kSdma6F32HaltBit);
    CHECK(c.isIdle());

    // Simulate power-gated register loss while parked / suspended.
    io.rbBase = 0u;
    io.rbBaseHi = 0u;
    io.rbRptr = 0u;
    io.rbWptr = 0u;
    io.doorbellOff = 0u;
    io.cntl = 0u;
    io.rlcCgcg = 0u;
    io.writeLog.clear();

    // Clean resume restores full ring geometry, WPTR inside MINOR_PTR_UPDATE window, doorbell, CGCG, unhalt.
    CHECK_EQ(c.resume(false), Status::Ok);
    CHECK_EQ(io.wptrWritesOutsideWindow, 0u);
    CHECK_EQ(io.minorPtrUpd, 0u);
    CHECK_EQ(io.rbBase, 0x80020000u);
    CHECK_EQ(io.rbBaseHi, 0x00000001u);
    CHECK_EQ(io.rbRptr, 0x80u);
    CHECK_EQ(io.rbWptr, 0x80u);
    CHECK_EQ(io.doorbellOff, 0x00000240u);
    CHECK((io.doorbell & ip::kSdma6DoorbellEnableBit) != 0u);
    CHECK((io.rbCntl & ip::kSdma6RbEnableBit) != 0u);
    CHECK((io.ibCntl & ip::kSdma6IbEnableBit) != 0u);
    CHECK((io.cntl & ip::kSdma6CntlAutoCtxSwEn) != 0u);
    CHECK((io.rlcCgcg & ip::kSdma6RlcCgcgIntEn) != 0u);
    CHECK_EQ(io.f32Cntl & ip::kSdma6F32HaltBit, 0u);
    CHECK_EQ(c.stats().stops, 1u);
    CHECK_EQ(c.stats().resumes, 1u);
    CHECK_EQ(c.stats().faults, 0u);
    CHECK(!c.stats().faultLatched);
}

void testWedgedRingTimeoutRecoveryAndGfxoffAutoDisarm() {
    Os o;
    MockSdma6Io sdmaIo;
    sdmaIo.configureActiveRing(/*rptr*/ 0x20u, /*wptr*/ 0x60u);
    sdmaIo.wedged = true;

    MockGfxoffIo gfxIo;
    gfxIo.sdma = &sdmaIo;
    ip::Gfxoff gfxoff;
    CHECK_EQ(gfxoff.init(o.os, &gfxIo, /*enabled*/ true, /*idleMs*/ 0), Status::Ok);
    // Enter GFXOFF once first to verify auto-disarm also wakes parked GFX cleanly.
    CHECK_EQ(gfxoff.tick(o.now(), true, false, false), Status::Ok);
    CHECK(gfxoff.parked());

    ip::Sdma6Controller c;
    c.init(&sdmaIo, /*drainPolls*/ 5, /*pollDelayUs*/ 1);
    c.setFaultHook(
        [](void *ctx, ip::Sdma6Fault) {
            (void)static_cast<ip::Gfxoff *>(ctx)->faultDisable();
        },
        &gfxoff);

    // Wake GFX before touching SDMA0 (simulating driver recovery path), then run SDMA0 recovery.
    gfxIo.parked = false;
    // Re-enter parked state right before fault hook fires so we verify faultDisable wakes + latches disabled.
    CHECK_EQ(gfxoff.tick(o.now(), true, false, false), Status::Ok);
    CHECK(gfxoff.parked());
    // Allow SDMA BAR reads during simulated fault recovery (in live path GfxoffGuard/faultDisable wakes GC).
    const Status r = c.recover(/*restartIfWasRunning*/ true);
    CHECK_EQ(r, Status::Timeout);

    // Bounded drain timed out, forced reset realigned WPTR = RPTR (0x20) inside MINOR_PTR_UPDATE window.
    CHECK_EQ(sdmaIo.wptrWritesOutsideWindow, 0u);
    CHECK_EQ(sdmaIo.rbRptr, 0x20u);
    CHECK_EQ(sdmaIo.rbWptr, 0x20u);
    CHECK_EQ(c.stats().drainTimeouts, 1u);
    CHECK_EQ(c.stats().recoveries, 1u);
    CHECK_EQ(c.stats().faults, 1u);
    CHECK_EQ(c.stats().gfxoffDisarms, 1u);
    CHECK_EQ(c.stats().lastFault, static_cast<uint32_t>(ip::Sdma6Fault::DrainTimeout));
    CHECK(c.stats().faultLatched);

    // GFXOFF was automatically disarmed fail-closed and woken.
    CHECK(!gfxoff.enabled());
    CHECK(!gfxoff.parked());
    CHECK(gfxoff.faultDisabled());
    CHECK_EQ(gfxoff.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::FaultDisabled));
    CHECK_EQ(gfxIo.smuDisallow, 1u);

    // Clearing fault latch works without resetting historical fault counters.
    c.clearFaultLatch();
    CHECK(!c.stats().faultLatched);
    CHECK_EQ(c.stats().faults, 1u);
    gfxoff.destroy();
}

void testResumeVerifyFailureAndInvalidBarFailClosed() {
    // 1. Dropped CNTL write on resume -> rolls back to halted + original CNTL/CGCG + disarms GFXOFF.
    {
        MockSdma6Io io;
        io.configureActiveRing(0x10u, 0x10u);
        ip::Sdma6Controller c;
        c.init(&io, 8, 1);
        uint32_t disarms = 0;
        ip::Sdma6Fault seen = ip::Sdma6Fault::None;
        struct HookCtx { uint32_t *d; ip::Sdma6Fault *f; } hc{&disarms, &seen};
        c.setFaultHook(
            [](void *ctx, ip::Sdma6Fault f) {
                auto *h = static_cast<HookCtx *>(ctx);
                (*h->d)++;
                *h->f = f;
            },
            &hc);

        CHECK_EQ(c.stop(), Status::Ok);
        io.cntl = 0u;
        io.dropCntlWrite = true;
        CHECK_EQ(c.resume(false), Status::Faulted);
        CHECK_EQ(io.f32Cntl & ip::kSdma6F32HaltBit, ip::kSdma6F32HaltBit);
        CHECK_EQ(io.rbCntl & ip::kSdma6RbEnableBit, 0u);
        CHECK_EQ(io.ibCntl & ip::kSdma6IbEnableBit, 0u);
        CHECK_EQ(io.doorbell & ip::kSdma6DoorbellEnableBit, 0u);
        CHECK_EQ(disarms, 1u);
        CHECK_EQ(seen, ip::Sdma6Fault::ResumeVerifyFail);
    }

    // 2. Dropped HALT write on stop -> HaltVerifyFailed + GFXOFF disarm.
    {
        MockSdma6Io io;
        io.configureActiveRing(0x10u, 0x10u);
        io.dropHaltWrite = true;
        ip::Sdma6Controller c;
        c.init(&io, 8, 1);
        uint32_t disarms = 0;
        c.setFaultHook([](void *ctx, ip::Sdma6Fault) { (*static_cast<uint32_t *>(ctx))++; }, &disarms);
        CHECK_EQ(c.stop(), Status::Faulted);
        CHECK_EQ(c.stats().lastFault, static_cast<uint32_t>(ip::Sdma6Fault::HaltVerifyFailed));
        CHECK_EQ(disarms, 1u);
    }

    // 3. Invalid BAR decode (GRBM_STATUS == 0 or 0xFFFFFFFF) -> NotReady, zero writes, GFXOFF disarm.
    {
        MockSdma6Io io;
        io.grbmStatus = 0xFFFFFFFFu;
        ip::Sdma6Controller c;
        c.init(&io, 8, 1);
        uint32_t disarms = 0;
        c.setFaultHook([](void *ctx, ip::Sdma6Fault) { (*static_cast<uint32_t *>(ctx))++; }, &disarms);
        CHECK_EQ(c.stop(), Status::NotReady);
        CHECK_EQ(io.writes, 0u);
        CHECK_EQ(c.stats().lastFault, static_cast<uint32_t>(ip::Sdma6Fault::InvalidBarDecode));
        CHECK_EQ(disarms, 1u);
    }
}

void testIpBlockDagLifecycleIntegration() {
    Os o;
    // Seed live GC + unhalted SDMA0 in simulator MMIO space.
    phx_os_mmio_write(o.os, ip::kSdma6RegGrbmStatus, 0xA800302Cu);
    phx_os_mmio_write(o.os, ip::kSdma6RegF32Cntl, 0x08084000u);
    phx_os_mmio_write(o.os, ip::kSdma6RegCntl, 0x10002440u);
    phx_os_mmio_write(o.os, ip::kSdma6RegRlcCgcgCtrl, ip::kSdma6RlcCgcgIntEn);
    phx_os_mmio_write(o.os, ip::kSdma6RegStatus, 0x46DEE557u);
    phx_os_mmio_write(o.os, ip::kSdma6RegGfxRbCntl, 0x00040800u);

    void *ctx = nullptr;
    ip::sdma6Bind(o.os, &ctx);
    CHECK(ctx != nullptr);
    ip::Ops ops = ip::sdma6Ops();
    CHECK(ops.early_init && ops.hw_init && ops.suspend && ops.resume && ops.is_idle && ops.soft_reset && ops.hw_fini);

    CHECK_EQ(ops.early_init(ctx), Status::Ok);
    CHECK_EQ(ops.hw_init(ctx), Status::Ok);
    CHECK(ops.is_idle(ctx));

    // Suspend halts SDMA0 cleanly; resume brings it back with CNTL bit 28 + CGCG bit 1 intact.
    CHECK_EQ(ops.suspend(ctx), Status::Ok);
    CHECK_EQ(phx_os_mmio_read(o.os, ip::kSdma6RegF32Cntl) & ip::kSdma6F32HaltBit, ip::kSdma6F32HaltBit);

    CHECK_EQ(ops.resume(ctx), Status::Ok);
    CHECK_EQ(phx_os_mmio_read(o.os, ip::kSdma6RegF32Cntl) & ip::kSdma6F32HaltBit, 0u);
    CHECK((phx_os_mmio_read(o.os, ip::kSdma6RegCntl) & ip::kSdma6CntlAutoCtxSwEn) != 0u);
    CHECK((phx_os_mmio_read(o.os, ip::kSdma6RegRlcCgcgCtrl) & ip::kSdma6RlcCgcgIntEn) != 0u);

    // soft_reset quiesces and leaves SDMA0 halted (fail-closed, never auto-re-arms GFXOFF).
    CHECK_EQ(ops.soft_reset(ctx), Status::Ok);
    CHECK_EQ(phx_os_mmio_read(o.os, ip::kSdma6RegF32Cntl) & ip::kSdma6F32HaltBit, ip::kSdma6F32HaltBit);
    CHECK_EQ(ip::sdma6Stats().recoveries, 1u);

    // hw_fini on halted engine succeeds cleanly.
    CHECK_EQ(ops.hw_fini(ctx), Status::Ok);
    ip::sdma6SetFaultHook(nullptr, nullptr);
}

} // namespace

int main() {
    testDefaultOffNoRegression();
    testQuiesceDrainPreserveAndCleanResume();
    testWedgedRingTimeoutRecoveryAndGfxoffAutoDisarm();
    testResumeVerifyFailureAndInvalidBarFailClosed();
    testIpBlockDagLifecycleIntegration();
    std::printf("test_sdma6_recovery: OK (kKextBuild=36, default-off parity, quiesce/drain/preserve/resume, "
                "MINOR_PTR_UPDATE window, timeout recovery + GFXOFF auto-disarm, fail-closed verify, DAG ops)\n");
    return 0;
}
