// Host tests for the pure Item #81 multi-refresh model (phx_drr_refresh.h and the extended
// phx_hidpi_modes.h mode set). CPU only: fake register file, no IOKit, no MMIO writes.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "phx_drr_refresh.h"
#include "phx_hidpi_modes.h"

namespace {

constexpr uint64_t kPixelClock = 552921600ull;
constexpr uint32_t kHTotal = 2720;
constexpr uint32_t kVTot120 = 1694;
constexpr uint32_t kVTot60 = 3388;
constexpr uint32_t kVTot48 = 4235;
constexpr uint32_t kRasterW = 2560;
constexpr uint32_t kRasterH = 1600;

// Live OTG0 timing fixture (decoded from the read-only registers):
//   OTG_V_TOTAL = 1693 (vTotal 1694), V_BLANK_START_END = 0x005b069b
//   (blank start 1691, blank end 91, active 1600), VSync start 0 / end 6.
constexpr uint32_t kBlankStartEnd = 0x005b069bu;
constexpr uint32_t kVSyncA = 0x00060000u;
constexpr uint32_t kKeepout = 0x80000000u;
constexpr uint32_t kDoubleBuffer = 2u << 24;   // Linux optc1_set_timing_double_buffer(true)

struct FakeRegs {
    std::vector<uint32_t> regs;
    int writeCalls = 0;
    int readCalls = 0;
    int lockAcquireCalls = 0;
    int unlockCalls = 0;
    int delayCalls = 0;
    bool locked = false;
    uint32_t frameCount = 100;

    bool unreadable = false;
    uint32_t unreadableReg = UINT32_MAX;
    bool failLockAcquire = false;
    bool failUnlockOnce = false;
    int failSingleWriteCall = -1;
    int failWriteFromCall = -1;
    bool latchWrites = true;
    bool deferLatch = false;
    bool advanceFrames = true;
    uint32_t framesPerDelay = 4;
    bool tamperKeepout = false;
    bool tamperDoubleBuffer = false;
    std::vector<std::pair<uint32_t, uint32_t>> pending;
    std::vector<uint32_t> writtenRegs;

    FakeRegs() : regs(0x5200u, 0) {
        regs[phx::drr::kRegOtgVTotal] = phx::drr::encodeVTotal(kVTot120);
        regs[phx::drr::kRegOtgVTotalMin] = phx::drr::encodeVTotal(kVTot120);
        regs[phx::drr::kRegOtgVTotalMax] = phx::drr::encodeVTotal(kVTot120);
        regs[phx::drr::kRegOtgVTotalControl] = 0;
        regs[phx::drr::kRegOtgVBlankStartEnd] = kBlankStartEnd;
        regs[phx::drr::kRegOtgVSyncA] = kVSyncA;
        regs[phx::drr::kRegOtgVUpdateKeepout] = kKeepout;
        regs[phx::drr::kRegOtgDoubleBuffer] = kDoubleBuffer;
        regs[phx::drr::kRegOtgFrameCount] = frameCount;
    }

    void setActiveVTotals(uint32_t vTotal) {
        const uint32_t raw = phx::drr::encodeVTotal(vTotal);
        regs[phx::drr::kRegOtgVTotal] = raw;
        regs[phx::drr::kRegOtgVTotalMin] = raw;
        regs[phx::drr::kRegOtgVTotalMax] = raw;
        regs[phx::drr::kRegOtgVTotalControl] = 0x3u;
    }

    static uint32_t readThunk(void *ctx, uint32_t reg) {
        FakeRegs *self = static_cast<FakeRegs *>(ctx);
        ++self->readCalls;
        if (self->unreadable || reg == self->unreadableReg) return UINT32_MAX;
        if (reg == phx::drr::kRegOtgFrameCount) self->regs[reg] = self->frameCount;
        if (reg >= self->regs.size()) return UINT32_MAX;
        return self->regs[reg];
    }
    static bool writeThunk(void *ctx, uint32_t reg, uint32_t value) {
        FakeRegs *self = static_cast<FakeRegs *>(ctx);
        const int call = self->writeCalls++;
        if (call == self->failSingleWriteCall) return false;
        if (self->failWriteFromCall >= 0 && call >= self->failWriteFromCall) return false;
        self->writtenRegs.push_back(reg);
        if (!self->latchWrites) return true;
        if (self->deferLatch) {
            self->pending.emplace_back(reg, value);
        } else {
            self->regs[reg] = value;
        }
        return true;
    }
    static void delayThunk(void *ctx, uint32_t micros) {
        FakeRegs *self = static_cast<FakeRegs *>(ctx);
        (void)micros;
        ++self->delayCalls;
        if (self->deferLatch && !self->pending.empty()) {
            for (const auto &kv : self->pending) self->regs[kv.first] = kv.second;
            self->pending.clear();
        }
        if (self->advanceFrames) self->frameCount += self->framesPerDelay;
        if (self->tamperKeepout && self->delayCalls == 1)
            self->regs[phx::drr::kRegOtgVUpdateKeepout] ^= 1u;
        if (self->tamperDoubleBuffer && self->delayCalls == 1)
            self->regs[phx::drr::kRegOtgDoubleBuffer] ^= phx::drr::kDrrDbufUpdateModeMask;
    }
    static bool lockThunk(void *ctx, bool lock) {
        FakeRegs *self = static_cast<FakeRegs *>(ctx);
        if (lock) {
            ++self->lockAcquireCalls;
            if (self->failLockAcquire) return false;
            self->locked = true;
            return true;
        }
        ++self->unlockCalls;
        if (self->failUnlockOnce && self->unlockCalls == 1) return false;
        self->locked = false;
        return true;
    }

    phx::drr::Ops ops() {
        return phx::drr::Ops{readThunk, writeThunk, delayThunk, lockThunk, this};
    }
};

void testRegistersAndRefreshMath() {
    static_assert(phx::drr::kRegOtgVTotal == 0x4fefu, "OTG_V_TOTAL offset");
    static_assert(phx::drr::kRegOtgVTotalMin == 0x4ff0u, "OTG_V_TOTAL_MIN offset");
    static_assert(phx::drr::kRegOtgVTotalMax == 0x4ff1u, "OTG_V_TOTAL_MAX offset");
    static_assert(phx::drr::kRegOtgVTotalMid == 0x4ff2u, "OTG_V_TOTAL_MID offset");
    static_assert(phx::drr::kRegOtgVTotalControl == 0x4ff3u, "OTG_V_TOTAL_CONTROL offset");
    static_assert(phx::drr::kRegOtgVBlankStartEnd == 0x4ff6u, "OTG_V_BLANK_START_END offset");
    static_assert(phx::drr::kRegOtgVSyncA == 0x4ff7u, "OTG_V_SYNC_A offset");
    static_assert(phx::drr::kRegOtgVUpdateKeepout == 0x504eu, "OTG_VUPDATE_KEEPOUT offset");
    static_assert(phx::drr::kRegOtgDoubleBuffer == 0x501bu, "OTG_DOUBLE_BUFFER_CONTROL offset");
    static_assert(phx::drr::kRegOtgMasterLock == 0x504au, "OTG_MASTER_UPDATE_LOCK offset");
    static_assert(phx::drr::kPrimaryRefreshMilliHz == 120000u, "primary rate");
    static_assert(phx::drr::kSecondaryRefreshMilliHz == 60000u, "secondary rate");
    static_assert(phx::drr::kAuditRefreshMilliHz == 48000u, "48 Hz audit rate");

    assert(phx::drr::encodeVTotal(1694) == 1693);
    assert(phx::drr::encodeVTotal(3388) == 3387);
    assert(phx::drr::decodeVTotal(0xffff8000u | 1693u) == 1694);
    assert(phx::drr::encodeVTotal(0x8000) == 0x7fff);

    uint32_t vTotal = 0;
    assert(phx::drr::vTotalForRefresh(kPixelClock, kHTotal, 120000, vTotal) && vTotal == kVTot120);
    assert(phx::drr::vTotalForRefresh(kPixelClock, kHTotal, 60000, vTotal) && vTotal == kVTot60);
    assert(phx::drr::vTotalForRefresh(kPixelClock, kHTotal, 48000, vTotal) && vTotal == kVTot48);
    // Refresh derived back from the exact totals.
    assert(kPixelClock * 1000ull / (static_cast<uint64_t>(kHTotal) * kVTot120) == 120000ull);
    assert(kPixelClock * 1000ull / (static_cast<uint64_t>(kHTotal) * kVTot60) == 60000ull);
    assert(kPixelClock * 1000ull / (static_cast<uint64_t>(kHTotal) * kVTot48) == 48000ull);
    // Non-exact refresh, zero arguments and out-of-range totals are refused.
    assert(!phx::drr::vTotalForRefresh(kPixelClock, kHTotal, 50000, vTotal));
    assert(!phx::drr::vTotalForRefresh(0, kHTotal, 60000, vTotal));
    assert(!phx::drr::vTotalForRefresh(kPixelClock, 0, 60000, vTotal));
    assert(!phx::drr::vTotalForRefresh(kPixelClock, kHTotal, 0, vTotal));
    assert(!phx::drr::vTotalForRefresh(kPixelClock, kHTotal, 1000, vTotal));   // 203281 > 0x8000

    assert(!phx::drr::vTotalValid(0, kRasterH));
    assert(!phx::drr::vTotalValid(kRasterH, kRasterH));
    assert(phx::drr::vTotalValid(kRasterH + 1, kRasterH));
    assert(phx::drr::vTotalValid(kVTot60, kRasterH));
    assert(phx::drr::vTotalValid(kVTot48, kRasterH));
    assert(phx::drr::vTotalValid(0x8000, kRasterH));
    assert(!phx::drr::vTotalValid(0x8001, kRasterH));
    assert(!phx::drr::vTotalValid(kVTot60, 0));

    // Linux optc1_set_drr(): select min/max, clear force-lock and min-mask, keep other bits.
    assert(phx::drr::drrControlValue(0) == 0x3u);
    // Bits 2 (MID_REPLACING_MAX) and 5 (DRR_EVENT_ACTIVE_PERIOD) are preserved; bits 0/1
    // are set, bits 4 (FORCE_LOCK) and 16..31 (SET_V_TOTAL_MIN_MASK) are cleared.
    assert(phx::drr::drrControlValue(0x0000ff14u) == 0x0000ff07u);
    assert(phx::drr::drrControlValue(0x00000030u) == 0x00000023u);
    assert(phx::drr::drrControlValue(0xffff0000u) == 0x3u);
}

phx::hidpi::PanelInfo nativePanel() {
    phx::hidpi::PanelInfo panel{};
    panel.rasterW = kRasterW;
    panel.rasterH = kRasterH;
    panel.rowBytes = kRasterW * 4u;
    panel.refreshMilliHz = 120000;
    panel.pixelClock = kPixelClock;
    panel.detailedTiming = true;
    panel.hTotal = kHTotal;
    panel.vTotal = kVTot120;
    panel.hSyncOffset = 48;
    panel.hSyncWidth = 32;
    panel.vSyncOffset = 3;
    panel.vSyncWidth = 6;
    panel.hPositive = false;
    panel.vPositive = false;
    return panel;
}

phx::hidpi::Limits testLimits() {
    phx::hidpi::Limits limits{};
    limits.maxDimension = phx::hidpi::kMaxDimension;
    limits.maxPitchBytes = phx::hidpi::kMaxDimension * 4u;
    limits.maxBackingBytes = 1024ull << 20;
    limits.scalerAvailable = true;
    limits.provenScaledW = 2880;
    limits.provenScaledH = 1800;
    return limits;
}

void testLegacyModeTableIsUnchanged() {
    const phx::hidpi::PanelInfo panel = nativePanel();
    const phx::hidpi::Limits limits = testLimits();
    phx::hidpi::ModeSet legacy{};
    assert(phx::hidpi::build(panel, limits, true, legacy));
    assert(legacy.count == 6);
    const int32_t expectIds[6] = { 1, 2, 0x100, 0x101, 0x102, 0x103 };
    for (uint32_t i = 0; i < legacy.count; ++i) {
        assert(legacy.mode[i].id == expectIds[i]);
        assert(legacy.mode[i].refreshMilliHz == 0);
        assert(legacy.mode[i].vTotal == 0);
        assert(legacy.mode[i].presentable);
    }
    // 4-arg wrapper is identical to the explicit multiRefreshRequested=false overload.
    phx::hidpi::ModeSet explicitFalse{};
    assert(phx::hidpi::build(panel, limits, true, false, explicitFalse));
    assert(explicitFalse.count == legacy.count);
    for (uint32_t i = 0; i < legacy.count; ++i) {
        const auto &a = legacy.mode[i];
        const auto &b = explicitFalse.mode[i];
        assert(a.id == b.id && a.backingW == b.backingW && a.backingH == b.backingH);
        assert(a.rasterW == b.rasterW && a.rasterH == b.rasterH && a.pitch == b.pitch);
        assert(a.hiRes == b.hiRes && a.scaled == b.scaled && a.native == b.native);
        assert(a.preferred == b.preferred && a.presentable == b.presentable);
        assert(a.refreshMilliHz == b.refreshMilliHz && a.vTotal == b.vTotal);
    }
    assert(legacy.current == 1 && legacy.startup == 1);
}

void testMultiRefreshModeTable() {
    phx::hidpi::PanelInfo panel = nativePanel();
    panel.refreshOptions[0] = { 60000, kVTot60 };
    panel.refreshOptionCount = 1;
    const phx::hidpi::Limits limits = testLimits();

    phx::hidpi::ModeSet legacy{};
    assert(phx::hidpi::build(panel, limits, true, false, legacy));
    assert(legacy.count == 6);

    phx::hidpi::ModeSet multi{};
    assert(phx::hidpi::build(panel, limits, true, true, multi));
    assert(multi.count == 12);
    assert(multi.current == 1 && multi.startup == 1);
    for (uint32_t i = 0; i < 6; ++i) {
        const auto &p = multi.mode[i];
        const auto &l = legacy.mode[i];
        assert(p.id == l.id);
        assert(p.backingW == l.backingW && p.backingH == l.backingH);
        assert(p.rasterW == l.rasterW && p.rasterH == l.rasterH && p.pitch == l.pitch);
        assert(p.hiRes == l.hiRes && p.scaled == l.scaled && p.native == l.native);
        assert(p.preferred == l.preferred && p.presentable == l.presentable);
        assert(p.refreshMilliHz == 120000 && p.vTotal == kVTot120);
    }
    const int32_t expectSecondary[6] = { 0x40000001, 0x40000002, 0x40000100,
                                         0x40000101, 0x40000102, 0x40000103 };
    for (uint32_t i = 0; i < 6; ++i) {
        const auto &p = multi.mode[i];
        const auto &s = multi.mode[6 + i];
        assert(s.id == expectSecondary[i]);
        assert((s.id & phx::hidpi::kSecondaryRefreshIdFlag) != 0);
        assert(s.backingW == p.backingW && s.backingH == p.backingH);
        assert(s.rasterW == p.rasterW && s.rasterH == p.rasterH && s.pitch == p.pitch);
        assert(s.hiRes == p.hiRes && s.scaled == p.scaled);
        assert(!s.native && !s.preferred && s.presentable);
        assert(s.refreshMilliHz == 60000 && s.vTotal == kVTot60);
    }

    // Without an explicit option the 60 Hz total is derived from pixel clock and hTotal.
    phx::hidpi::PanelInfo derived = nativePanel();
    phx::hidpi::ModeSet derivedSet{};
    assert(phx::hidpi::build(derived, limits, false, true, derivedSet));
    assert(derivedSet.count == 2);
    assert(derivedSet.mode[0].id == 1 && derivedSet.mode[0].refreshMilliHz == 120000 &&
           derivedSet.mode[0].vTotal == kVTot120);
    assert(derivedSet.mode[1].id == 0x40000001 && derivedSet.mode[1].refreshMilliHz == 60000 &&
           derivedSet.mode[1].vTotal == kVTot60);

    // An unsupported pixel clock leaves the legacy fields zero and adds no twins.
    phx::hidpi::PanelInfo unsupported = nativePanel();
    unsupported.pixelClock = 1000000000ull;
    phx::hidpi::ModeSet unsupportedSet{};
    assert(phx::hidpi::build(unsupported, limits, true, true, unsupportedSet));
    assert(unsupportedSet.count == 6);
    for (uint32_t i = 0; i < unsupportedSet.count; ++i) {
        assert(unsupportedSet.mode[i].refreshMilliHz == 0);
        assert(unsupportedSet.mode[i].vTotal == 0);
        assert((unsupportedSet.mode[i].id & phx::hidpi::kSecondaryRefreshIdFlag) == 0);
    }
}

phx::hidpi::TimingDescriptor nativeDescriptor(uint32_t vTotal, uint64_t pixelClock) {
    phx::hidpi::TimingDescriptor t{};
    t.hActive = kRasterW;
    t.vActive = kRasterH;
    t.hBlank = kHTotal - kRasterW;
    t.vBlank = vTotal - kRasterH;
    t.hSyncOffset = 48;
    t.hSyncWidth = 32;
    t.vSyncOffset = 3;
    t.vSyncWidth = 6;
    t.signalConfig = phx::hidpi::kDigitalSignal;
    t.hSyncConfig = 0;   // negative, matching the live panel timing
    t.vSyncConfig = 0;
    t.pixelClock = pixelClock;
    return t;
}

void testValidateTiming120And60() {
    const phx::hidpi::Limits limits = testLimits();
    phx::hidpi::PanelInfo legacyPanel = nativePanel();
    phx::hidpi::TimingDescriptor t120 = nativeDescriptor(kVTot120, kPixelClock);
    phx::hidpi::TimingDescriptor t60 = nativeDescriptor(kVTot60, kPixelClock);
    phx::hidpi::Refusal why = phx::hidpi::kNone;

    assert(phx::hidpi::validateTiming(t120, legacyPanel, limits, why) && why == phx::hidpi::kNone);
    // 60 Hz requires the DRR refresh option; with drr off it is a timing mismatch.
    assert(!phx::hidpi::validateTiming(t60, legacyPanel, limits, why));
    assert(why == phx::hidpi::kTimingMismatch);

    phx::hidpi::PanelInfo drrPanel = nativePanel();
    drrPanel.refreshOptions[0] = { 60000, kVTot60 };
    drrPanel.refreshOptionCount = 1;
    assert(phx::hidpi::validateTiming(t120, drrPanel, limits, why));
    assert(phx::hidpi::validateTiming(t60, drrPanel, limits, why));
    // refreshRate implied by each accepted timing.
    uint64_t milliHz = 0;
    assert(phx::hidpi::refreshFromClock(t120, milliHz) && milliHz == 120000);
    assert(phx::hidpi::refreshFromClock(t60, milliHz) && milliHz == 60000);

    // Wrong clock for vTotal 3388 is refused by the refresh check.
    phx::hidpi::TimingDescriptor slow60 = t60;
    slow60.pixelClock = 276460800ull;
    assert(!phx::hidpi::validateTiming(slow60, drrPanel, limits, why));
    assert(why == phx::hidpi::kRefreshMismatch);
    // An unregistered vertical total is refused even at a plausible rate.
    phx::hidpi::TimingDescriptor t48 = nativeDescriptor(kVTot48, kPixelClock);
    assert(!phx::hidpi::validateTiming(t48, drrPanel, limits, why));
    assert(why == phx::hidpi::kTimingMismatch);
    // The same 48 Hz timing validates when its audited option is present; it is not emitted in modes.
    phx::hidpi::PanelInfo auditPanel = drrPanel;
    auditPanel.refreshOptions[1] = { 48000, kVTot48 };
    auditPanel.refreshOptionCount = 2;
    assert(phx::hidpi::validateTiming(t48, auditPanel, limits, why));
    // Scaled 60 Hz timing (verified 2880x1800 backing) also validates.
    phx::hidpi::TimingDescriptor scaled60 = t60;
    scaled60.hScaled = 2880;
    scaled60.vScaled = 1800;
    scaled60.scalerFlags = phx::hidpi::kScaleStretchToFit;
    assert(phx::hidpi::validateTiming(scaled60, drrPanel, limits, why));
}

void testDrrApplySuccessAndDelayedLatch() {
    FakeRegs fake;
    fake.deferLatch = true;   // model double-buffered range timing latching on the next frame
    phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
    assert(r.status == phx::drr::kOk);
    assert(r.failure == phx::drr::kOk);
    assert(r.rollbackOk);
    assert(r.requestedVTotal == kVTot60);
    assert(r.appliedVTotal == kVTot60);
    assert(r.framesAdvanced >= 2);
    assert(r.readbackVTotal == kVTot60);
    assert(r.readbackVTotalMin == phx::drr::encodeVTotal(kVTot60));
    assert(r.readbackVTotalMax == phx::drr::encodeVTotal(kVTot60));
    assert((r.readbackVTotalControl & 0x3u) == 0x3u);
    assert((r.readbackVTotalControl & phx::drr::kForceLock) == 0);
    assert(fake.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot60));
    assert(fake.regs[phx::drr::kRegOtgVTotalMin] == phx::drr::encodeVTotal(kVTot60));
    assert(fake.regs[phx::drr::kRegOtgVTotalMax] == phx::drr::encodeVTotal(kVTot60));
    assert(fake.regs[phx::drr::kRegOtgVTotalControl] == 0x3u);
    // Blanking, sync, keepout and double-buffer mode are never written or altered.
    assert(fake.regs[phx::drr::kRegOtgVBlankStartEnd] == kBlankStartEnd);
    assert(fake.regs[phx::drr::kRegOtgVSyncA] == kVSyncA);
    assert(fake.regs[phx::drr::kRegOtgVUpdateKeepout] == kKeepout);
    assert(fake.regs[phx::drr::kRegOtgDoubleBuffer] == kDoubleBuffer);
    for (uint32_t reg : fake.writtenRegs) {
        assert(reg == phx::drr::kRegOtgVTotal || reg == phx::drr::kRegOtgVTotalMin ||
               reg == phx::drr::kRegOtgVTotalMax || reg == phx::drr::kRegOtgVTotalControl);
    }
    assert(fake.lockAcquireCalls == 1 && fake.unlockCalls == 1 && !fake.locked);
    assert(r.snapshot.valid && r.snapshot.decodedVTotal() == kVTot120);
    assert(r.snapshot.vBlankStartEnd == kBlankStartEnd && r.snapshot.vSyncA == kVSyncA);
    assert(r.snapshot.vUpdateKeepout == kKeepout && r.snapshot.drrDbufUpdateMode == 2);

    // Switching back to the native 120 Hz total from a 60 Hz state.
    FakeRegs back;
    back.setActiveVTotals(kVTot60);
    phx::drr::Result rb = phx::drr::apply(back.ops(), kVTot120, kRasterH);
    assert(rb.status == phx::drr::kOk);
    assert(rb.appliedVTotal == kVTot120 && rb.snapshot.decodedVTotal() == kVTot60);
    assert(back.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot120));
    assert(back.regs[phx::drr::kRegOtgVTotalMin] == phx::drr::encodeVTotal(kVTot120));
    assert(back.regs[phx::drr::kRegOtgVTotalMax] == phx::drr::encodeVTotal(kVTot120));
    assert(back.regs[phx::drr::kRegOtgVTotalControl] == 0x3u);
}

void testDrrApplyFailuresAndRollback() {
    // Invalid target: refused before any MMIO access.
    {
        FakeRegs fake;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kRasterH, kRasterH);
        assert(r.status == phx::drr::kInvalidTarget);
        assert(r.requestedVTotal == kRasterH);
        assert(fake.readCalls == 0 && fake.writeCalls == 0 && fake.lockAcquireCalls == 0);
    }
    // Unreadable snapshot.
    {
        FakeRegs fake;
        fake.unreadableReg = phx::drr::kRegOtgVTotalMin;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kUnreadable);
        assert(fake.writeCalls == 0 && fake.lockAcquireCalls == 0);
    }
    // OTG update lock refusal.
    {
        FakeRegs fake;
        fake.failLockAcquire = true;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kLockFailed);
        assert(fake.writeCalls == 0);
        assert(fake.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot120));
    }
    // Mid-programming write failure restores the saved words under the same lock.
    {
        FakeRegs fake;
        fake.failSingleWriteCall = 1;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kWriteFailed);
        assert(r.failure == phx::drr::kWriteFailed);
        assert(r.rollbackOk);
        assert(fake.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot120));
        assert(fake.regs[phx::drr::kRegOtgVTotalMin] == phx::drr::encodeVTotal(kVTot120));
        assert(fake.regs[phx::drr::kRegOtgVTotalMax] == phx::drr::encodeVTotal(kVTot120));
        assert(fake.regs[phx::drr::kRegOtgVTotalControl] == 0);
        assert(!fake.locked);
    }
    // Unlock failure triggers restoreSnapshot and reports kUnlockFailed when it succeeds.
    {
        FakeRegs fake;
        fake.failUnlockOnce = true;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kUnlockFailed);
        assert(r.rollbackOk);
        assert(fake.unlockCalls >= 2);
        assert(fake.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot120));
        assert(fake.regs[phx::drr::kRegOtgVTotalControl] == 0);
        assert(!fake.locked);
    }
    // Hardware ignores the new total while frames keep advancing: latch mismatch + rollback.
    {
        FakeRegs fake;
        fake.latchWrites = false;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kLatchMismatch);
        assert(r.rollbackOk);
        assert(r.framesAdvanced >= 2);
        assert(fake.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot120));
        assert(!fake.locked);
    }
    // Target latches correctly but the frame counter never advances: frame stall + rollback.
    {
        FakeRegs fake;
        fake.advanceFrames = false;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kFrameStalled);
        assert(r.rollbackOk);
        assert(r.framesAdvanced == 0);
        assert(fake.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot120));
        assert(fake.regs[phx::drr::kRegOtgVTotalMin] == phx::drr::encodeVTotal(kVTot120));
        assert(fake.regs[phx::drr::kRegOtgVTotalMax] == phx::drr::encodeVTotal(kVTot120));
        assert(fake.regs[phx::drr::kRegOtgVTotalControl] == 0);
        assert(!fake.locked);
    }
    // Rollback itself failing surfaces kRollbackFailed instead of hiding the failure.
    {
        FakeRegs fake;
        fake.advanceFrames = false;
        fake.failWriteFromCall = 4;   // the four apply writes succeed; restoreSnapshot's writes fail
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kRollbackFailed);
        assert(r.failure == phx::drr::kFrameStalled);
        assert(!r.rollbackOk);
        assert(fake.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot60));
    }
    // Poll samples outside the writable registers (keepout / double-buffer mode) are rejected.
    {
        FakeRegs fake;
        fake.tamperKeepout = true;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kRollbackFailed);
        assert(r.failure == phx::drr::kLatchMismatch);
    }
    {
        FakeRegs fake;
        fake.tamperDoubleBuffer = true;
        const phx::drr::Result r = phx::drr::apply(fake.ops(), kVTot60, kRasterH);
        assert(r.status == phx::drr::kRollbackFailed);
        assert(r.failure == phx::drr::kLatchMismatch);
    }
}

void testRestoreSnapshotDirect() {
    FakeRegs fake;
    phx::drr::Snapshot snap{};
    assert(phx::drr::readSnapshot(fake.ops(), snap));
    assert(snap.valid && snap.decodedVTotal() == kVTot120);
    fake.setActiveVTotals(kVTot60);
    fake.regs[phx::drr::kRegOtgVTotalControl] = 0x3u;
    assert(phx::drr::restoreSnapshot(fake.ops(), snap));
    assert(fake.regs[phx::drr::kRegOtgVTotal] == phx::drr::encodeVTotal(kVTot120));
    assert(fake.regs[phx::drr::kRegOtgVTotalMin] == phx::drr::encodeVTotal(kVTot120));
    assert(fake.regs[phx::drr::kRegOtgVTotalMax] == phx::drr::encodeVTotal(kVTot120));
    assert(fake.regs[phx::drr::kRegOtgVTotalControl] == 0);
    assert(!fake.locked);

    FakeRegs lockedOut;
    lockedOut.failLockAcquire = true;
    assert(!phx::drr::restoreSnapshot(lockedOut.ops(), snap));
    phx::drr::Snapshot invalid{};
    assert(!phx::drr::restoreSnapshot(fake.ops(), invalid));
}

}  // namespace

int main() {
    testRegistersAndRefreshMath();
    testLegacyModeTableIsUnchanged();
    testMultiRefreshModeTable();
    testValidateTiming120And60();
    testDrrApplySuccessAndDelayedLatch();
    testDrrApplyFailuresAndRollback();
    testRestoreSnapshotDirect();
    std::printf("test_phx_drr_refresh: PASS\n");
    return 0;
}
