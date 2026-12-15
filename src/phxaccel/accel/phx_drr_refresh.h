// phx_drr_refresh.h: pure DCN 3.1.4 OTG0 dynamic-refresh-rate (DRR) model and rollback
// state machine for switching the panel's vertical total while keeping pixel clock, hTotal,
// active raster, sync and blanking registers untouched.
//
// On the 16" 2560x1600 panel the firmware scans 552.9216 MHz, hTotal 2720, vTotal 1694
// (120 Hz). Extending vTotal to 3388 yields 60 Hz and 4235 yields 48 Hz at the same pixel
// clock. The OTG V_BLANK_START_END / V_SYNC_A registers are NOT rewritten: they keep the
// active region and synchronous pulse in place while the extra lines extend the vertical
// front porch (the region between the active end and the wrap to line 0), matching Linux's
// optc1_set_drr()/optc1_set_vtotal_min_max() DRR path. The V_TOTAL/V_TOTAL_MIN/MAX registers
// hold vTotal - 1 in a 15-bit field and are double-buffered to the next VUPDATE when the
// MIN_SEL/MAX_SEL bits are set.
//
// Authoritative offsets: AMD dcn_3_1_4_offset.h / dcn_3_1_4_sh_mask.h (OTG0, DMU segment 2,
// base 0x34c0). Note OTG_V_TOTAL_MIN is +0x1b30 (0x4ff0) and OTG_V_TOTAL_MAX is +0x1b31
// (0x4ff1); OTG_V_TOTAL_MID is +0x1b32 and OTG_V_TOTAL_CONTROL is +0x1b33 (0x4ff3).
//
// No IOKit, no allocation, no MMIO: callers supply read/write/delay and an OTG update-lock
// callback (PhxAMDFB uses zcRead/zcWrite/IODelay/zcLockOtg; tests use a fake register file).
#pragma once
#include <stdint.h>

namespace phx::drr {

// Absolute dword indices, matching the framebuffer's BAR5 register addressing (segment 2 base
// 0x34c0 + the segment-relative OTG0 offsets).
inline constexpr uint32_t kSeg2Base = 0x34c0u;
inline constexpr uint32_t kRegOtgVTotal = kSeg2Base + 0x1b2fu;        // 0x4fef
inline constexpr uint32_t kRegOtgVTotalMin = kSeg2Base + 0x1b30u;     // 0x4ff0
inline constexpr uint32_t kRegOtgVTotalMax = kSeg2Base + 0x1b31u;     // 0x4ff1
inline constexpr uint32_t kRegOtgVTotalMid = kSeg2Base + 0x1b32u;     // 0x4ff2
inline constexpr uint32_t kRegOtgVTotalControl = kSeg2Base + 0x1b33u; // 0x4ff3
inline constexpr uint32_t kRegOtgVBlankStartEnd = kSeg2Base + 0x1b36u;
inline constexpr uint32_t kRegOtgVSyncA = kSeg2Base + 0x1b37u;
inline constexpr uint32_t kRegOtgStatus = kSeg2Base + 0x1b49u;        // 0x5009
inline constexpr uint32_t kRegOtgFrameCount = kSeg2Base + 0x1b4cu;    // 0x500c (also OTG0 abs 0x0500c)
inline constexpr uint32_t kRegOtgDoubleBuffer = kSeg2Base + 0x1b5bu;  // 0x501b
inline constexpr uint32_t kRegOtgMasterLock = kSeg2Base + 0x1b8au;    // 0x504a (also 0x0504a)
inline constexpr uint32_t kRegOtgVUpdateKeepout = kSeg2Base + 0x1b8eu; // 0x504e (OTG_VUPDATE_KEEPOUT)
inline constexpr uint32_t kRegOtgGlobalCtl2 = kSeg2Base + 0x1b91u;    // 0x5051
inline constexpr uint32_t kRegHubpFlipCtl = 0x03adbu;

// Field masks from dcn_3_1_4_sh_mask.h.
inline constexpr uint32_t kVTotalMask = 0x00007fffu;
inline constexpr uint32_t kMinSel = 0x00000001u;
inline constexpr uint32_t kMaxSel = 0x00000002u;
inline constexpr uint32_t kMidReplacingMax = 0x00000004u;
inline constexpr uint32_t kMidReplacingMin = 0x00000008u;
inline constexpr uint32_t kForceLock = 0x00000010u;
inline constexpr uint32_t kDrrEventActivePeriod = 0x00000020u;
inline constexpr uint32_t kMidFrameNumMask = 0x0000ff00u;
inline constexpr uint32_t kSetMinMaskField = 0xffff0000u;
inline constexpr uint32_t kFrameCountMask = 0x00ffffffu;
inline constexpr uint32_t kDrrDbufUpdateModeShift = 24u;
inline constexpr uint32_t kDrrDbufUpdateModeMask = 0x03000000u;
inline constexpr uint32_t kMaxVTotal = 0x00008000u; // 15-bit total field stores vTotal - 1

// Linux optc1_program_timing()/optc1_set_drr() keep V_BLANK_START_END and V_SYNC_A unchanged
// when the vertical total changes through DRR; extending vTotal extends the vertical blanking
// at the end of the frame while the active raster and sync pulse stay fixed. The controller
// also verifies OTG_VUPDATE_KEEPOUT and the double-buffer DRR update mode are not altered by
// the switch (the framebuffer's zcLockOtg() serialises the OTG update lock with HUBP).
inline constexpr uint32_t kDrrDbufUpdateModeStartOfFrame = 2u;

// The panel rates audited for this item. 48 Hz is an audit value (exact vTotal 4235) and is
// not published as a mode; the mode catalogue adds the 60 Hz variant.
inline constexpr uint32_t kPrimaryRefreshMilliHz = 120000u;
inline constexpr uint32_t kSecondaryRefreshMilliHz = 60000u;
inline constexpr uint32_t kAuditRefreshMilliHz = 48000u;

struct RefreshOption {
    uint32_t refreshMilliHz = 0;
    uint32_t vTotal = 0;
};

inline uint32_t encodeVTotal(uint32_t vTotal) {
    return (vTotal - 1u) & kVTotalMask;
}

inline uint32_t decodeVTotal(uint32_t raw) {
    return (raw & kVTotalMask) + 1u;
}

// Derive vTotal for an exact refresh at a fixed pixel clock and hTotal:
//   refreshMilliHz = pixelClockHz * 1000 / (hTotal * vTotal)
// Only exact integer totals are accepted (no rounding to an approximation).
inline bool vTotalForRefresh(uint64_t pixelClockHz, uint32_t hTotal, uint32_t refreshMilliHz,
                             uint32_t &vTotalOut) {
    vTotalOut = 0;
    if (!pixelClockHz || !hTotal || !refreshMilliHz) return false;
    if (pixelClockHz > UINT64_MAX / 1000ull) return false;
    const uint64_t numerator = pixelClockHz * 1000ull;
    const uint64_t denominator = static_cast<uint64_t>(hTotal) * refreshMilliHz;
    if (!denominator) return false;
    if (numerator % denominator != 0) return false;
    const uint64_t v = numerator / denominator;
    if (v < 2 || v > kMaxVTotal) return false;
    vTotalOut = static_cast<uint32_t>(v);
    return true;
}

inline bool vTotalValid(uint32_t vTotal, uint32_t rasterH) {
    return rasterH != 0 && vTotal > rasterH && vTotal <= kMaxVTotal;
}

// Linux optc1_set_drr() sets MIN_SEL/MAX_SEL, clears FORCE_LOCK_ON_EVENT and the MIN_MASK
// field, and leaves the other MID/control bits untouched. Firmware boot state must already
// have bits 0x3f clear (decodePanelTiming() rejects DRR control at boot measurement).
inline uint32_t drrControlValue(uint32_t current) {
    uint32_t v = current & ~(kMinSel | kMaxSel | kForceLock | kSetMinMaskField);
    return v | kMinSel | kMaxSel;
}

struct Snapshot {
    bool valid = false;
    uint32_t vTotal = 0;
    uint32_t vTotalMin = 0;
    uint32_t vTotalMax = 0;
    uint32_t vTotalControl = 0;
    uint32_t vBlankStartEnd = 0;
    uint32_t vSyncA = 0;
    uint32_t vUpdateKeepout = 0;
    uint32_t drrDbufUpdateMode = 0;   // bits 25:24 of OTG_DOUBLE_BUFFER_CONTROL

    uint32_t decodedVTotal() const { return decodeVTotal(vTotal); }
};

enum Status : int {
    kOk = 0,
    kInvalidTarget,
    kUnreadable,
    kLockFailed,
    kWriteFailed,
    kUnlockFailed,
    kLatchMismatch,
    kFrameStalled,
    kRollbackFailed,
};

inline const char *statusName(Status status) {
    switch (status) {
    case kOk: return "ok";
    case kInvalidTarget: return "invalid-target";
    case kUnreadable: return "unreadable";
    case kLockFailed: return "lock-failed";
    case kWriteFailed: return "write-failed";
    case kUnlockFailed: return "unlock-failed";
    case kLatchMismatch: return "latch-mismatch";
    case kFrameStalled: return "frame-stalled";
    case kRollbackFailed: return "rollback-failed";
    }
    return "unknown";
}

struct Ops {
    uint32_t (*read)(void *ctx, uint32_t reg) = nullptr;
    bool (*write)(void *ctx, uint32_t reg, uint32_t value) = nullptr;
    void (*delayUs)(void *ctx, uint32_t micros) = nullptr;
    bool (*lock)(void *ctx, bool lock) = nullptr;
    void *ctx = nullptr;
};

struct Config {
    uint32_t pollCount = 128;
    uint32_t pollDelayUs = 500;   // 64 ms ceiling; a 60 Hz frame is 16.7 ms
    uint32_t minFrames = 2;       // require at least two frame-counter advances after unlock
};

struct Result {
    Status status = kOk;
    Status failure = kOk;
    bool rollbackOk = true;
    uint32_t requestedVTotal = 0;
    uint32_t appliedVTotal = 0;
    uint32_t framesAdvanced = 0;
    uint32_t readbackVTotal = 0;
    uint32_t readbackVTotalMin = 0;
    uint32_t readbackVTotalMax = 0;
    uint32_t readbackVTotalControl = 0;
    Snapshot snapshot{};
};

inline bool readSnapshot(const Ops &ops, Snapshot &snap) {
    snap = Snapshot{};
    if (!ops.read) return false;
    const uint32_t vt = ops.read(ops.ctx, kRegOtgVTotal);
    const uint32_t mn = ops.read(ops.ctx, kRegOtgVTotalMin);
    const uint32_t mx = ops.read(ops.ctx, kRegOtgVTotalMax);
    const uint32_t ctl = ops.read(ops.ctx, kRegOtgVTotalControl);
    const uint32_t vbe = ops.read(ops.ctx, kRegOtgVBlankStartEnd);
    const uint32_t vsync = ops.read(ops.ctx, kRegOtgVSyncA);
    const uint32_t keepout = ops.read(ops.ctx, kRegOtgVUpdateKeepout);
    const uint32_t dbuf = ops.read(ops.ctx, kRegOtgDoubleBuffer);
    if (vt == UINT32_MAX || mn == UINT32_MAX || mx == UINT32_MAX || ctl == UINT32_MAX ||
        vbe == UINT32_MAX || vsync == UINT32_MAX || keepout == UINT32_MAX || dbuf == UINT32_MAX)
        return false;
    snap.vTotal = vt;
    snap.vTotalMin = mn;
    snap.vTotalMax = mx;
    snap.vTotalControl = ctl;
    snap.vBlankStartEnd = vbe;
    snap.vSyncA = vsync;
    snap.vUpdateKeepout = keepout;
    snap.drrDbufUpdateMode = (dbuf & kDrrDbufUpdateModeMask) >> kDrrDbufUpdateModeShift;
    snap.valid = true;
    return true;
}

inline bool writeSnapshot(const Ops &ops, const Snapshot &snap) {
    if (!ops.write) return false;
    return ops.write(ops.ctx, kRegOtgVTotal, snap.vTotal) &&
           ops.write(ops.ctx, kRegOtgVTotalMax, snap.vTotalMax) &&
           ops.write(ops.ctx, kRegOtgVTotalMin, snap.vTotalMin) &&
           ops.write(ops.ctx, kRegOtgVTotalControl, snap.vTotalControl);
}

// Restore the exact pre-attempt register words under the OTG master update lock, then
// verify the readback. Used both internally on a failed switch and by the framebuffer when
// a later modeset step fails after the DRR change succeeded.
inline bool restoreSnapshot(const Ops &ops, const Snapshot &snap) {
    if (!snap.valid || !ops.lock || !ops.write || !ops.read) return false;
    if (!ops.lock(ops.ctx, true)) return false;
    const bool wrote = writeSnapshot(ops, snap);
    const bool unlocked = ops.lock(ops.ctx, false);
    if (!wrote || !unlocked) return false;
    Snapshot after{};
    if (!readSnapshot(ops, after)) return false;
    return after.vTotal == snap.vTotal && after.vTotalMin == snap.vTotalMin &&
           after.vTotalMax == snap.vTotalMax && after.vTotalControl == snap.vTotalControl &&
           after.vBlankStartEnd == snap.vBlankStartEnd && after.vSyncA == snap.vSyncA &&
           after.vUpdateKeepout == snap.vUpdateKeepout &&
           after.drrDbufUpdateMode == snap.drrDbufUpdateMode;
}

// Program OTG0's fixed vertical total. On any lock, write, latch or frame-advance failure
// the saved register words are restored immediately; the caller must only commit its
// software state when status == kOk.
inline Result apply(const Ops &ops, uint32_t targetVTotal, uint32_t rasterH,
                    const Config &cfg = Config{}) {
    Result r{};
    r.requestedVTotal = targetVTotal;
    if (!vTotalValid(targetVTotal, rasterH)) {
        r.status = r.failure = kInvalidTarget;
        r.rollbackOk = true;
        return r;
    }
    if (!ops.read || !ops.write || !ops.lock || !ops.delayUs) {
        r.status = r.failure = kUnreadable;
        r.rollbackOk = true;
        return r;
    }
    Snapshot snap{};
    if (!readSnapshot(ops, snap)) {
        r.status = r.failure = kUnreadable;
        r.rollbackOk = true;
        return r;
    }
    r.snapshot = snap;
    const uint32_t frameStart = ops.read(ops.ctx, kRegOtgFrameCount);
    if (frameStart == UINT32_MAX) {
        r.status = r.failure = kUnreadable;
        r.rollbackOk = true;
        return r;
    }
    if (!ops.lock(ops.ctx, true)) {
        r.status = r.failure = kLockFailed;
        r.rollbackOk = true;
        return r;
    }
    const uint32_t targetRaw = encodeVTotal(targetVTotal);
    const uint32_t newVTotal = (snap.vTotal & ~kVTotalMask) | targetRaw;
    const uint32_t newMax = (snap.vTotalMax & ~kVTotalMask) | targetRaw;
    const uint32_t newMin = (snap.vTotalMin & ~kVTotalMask) | targetRaw;
    const uint32_t newControl = drrControlValue(snap.vTotalControl);
    bool wrote = ops.write(ops.ctx, kRegOtgVTotal, newVTotal) &&
                 ops.write(ops.ctx, kRegOtgVTotalMax, newMax) &&
                 ops.write(ops.ctx, kRegOtgVTotalMin, newMin) &&
                 ops.write(ops.ctx, kRegOtgVTotalControl, newControl);
    if (!wrote) {
        // Still under the lock: put the saved words back before releasing it.
        const bool restored = writeSnapshot(ops, snap);
        const bool unlocked = ops.lock(ops.ctx, false);
        r.status = r.failure = kWriteFailed;
        r.rollbackOk = restored && unlocked;
        if (!r.rollbackOk) r.status = kRollbackFailed;
        return r;
    }
    if (!ops.lock(ops.ctx, false)) {
        r.status = r.failure = kUnlockFailed;
        const bool rolled = restoreSnapshot(ops, snap);
        r.rollbackOk = rolled;
        if (!rolled) r.status = kRollbackFailed;
        return r;
    }
    Status fail = kFrameStalled;
    for (uint32_t poll = 0; poll < cfg.pollCount; ++poll) {
        if (cfg.pollDelayUs) ops.delayUs(ops.ctx, cfg.pollDelayUs);
        const uint32_t frameNow = ops.read(ops.ctx, kRegOtgFrameCount);
        const uint32_t vt = ops.read(ops.ctx, kRegOtgVTotal);
        const uint32_t mn = ops.read(ops.ctx, kRegOtgVTotalMin);
        const uint32_t mx = ops.read(ops.ctx, kRegOtgVTotalMax);
        const uint32_t ctl = ops.read(ops.ctx, kRegOtgVTotalControl);
        const uint32_t vbe = ops.read(ops.ctx, kRegOtgVBlankStartEnd);
        const uint32_t vsync = ops.read(ops.ctx, kRegOtgVSyncA);
        const uint32_t keepout = ops.read(ops.ctx, kRegOtgVUpdateKeepout);
        const uint32_t dbuf = ops.read(ops.ctx, kRegOtgDoubleBuffer);
        if (frameNow == UINT32_MAX || vt == UINT32_MAX || mn == UINT32_MAX || mx == UINT32_MAX ||
            ctl == UINT32_MAX || vbe == UINT32_MAX || vsync == UINT32_MAX ||
            keepout == UINT32_MAX || dbuf == UINT32_MAX) {
            fail = kUnreadable;
            break;
        }
        r.framesAdvanced = (frameNow - frameStart) & kFrameCountMask;
        r.readbackVTotal = decodeVTotal(vt);
        r.readbackVTotalMin = mn & kVTotalMask;
        r.readbackVTotalMax = mx & kVTotalMask;
        r.readbackVTotalControl = ctl;
        const bool regsMatch = r.readbackVTotal == targetVTotal &&
                               r.readbackVTotalMin == targetRaw &&
                               r.readbackVTotalMax == targetRaw &&
                               (ctl & (kMinSel | kMaxSel)) == (kMinSel | kMaxSel) &&
                               (ctl & kForceLock) == 0;
        const uint32_t dbufMode = (dbuf & kDrrDbufUpdateModeMask) >> kDrrDbufUpdateModeShift;
        const bool untouched = vbe == snap.vBlankStartEnd && vsync == snap.vSyncA &&
                               keepout == snap.vUpdateKeepout &&
                               dbufMode == snap.drrDbufUpdateMode;
        if (r.framesAdvanced >= cfg.minFrames && regsMatch && untouched) {
            r.status = kOk;
            r.failure = kOk;
            r.rollbackOk = true;
            r.appliedVTotal = r.readbackVTotal;
            return r;
        }
        fail = r.framesAdvanced < cfg.minFrames ? kFrameStalled : kLatchMismatch;
    }
    r.failure = fail;
    const bool rolled = restoreSnapshot(ops, snap);
    r.rollbackOk = rolled;
    r.status = rolled ? fail : kRollbackFailed;
    return r;
}

} // namespace phx::drr
