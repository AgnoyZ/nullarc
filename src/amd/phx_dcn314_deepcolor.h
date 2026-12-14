// phx_dcn314_deepcolor.h — DCN 3.1.4 deep-color (10-bit SDR / ARGB2101010) encodings,
// the 8b/10b link-bandwidth guard, and an exact-state snapshot/restore machine.
//
// Pure C++ (stdint only, no IOKit, no MMIO, no allocation): the kext and the host
// ASan/UBSan tests compile the same code. Register offsets and field positions come from
// the authoritative Linux DCN 3.1.4 headers in
// /Users/zhazhatao/Documents/780M硬件加速修复-20261107/desktop-performance/timing-reference/
// (dcn_3_1_4_offset.h / dcn_3_1_4_sh_mask.h); absolute addresses include the segment bases
// (DP/ENC/DIG 0x34c0, DCCG/PHYPLL 0x00c0, FMT 0x34c0, HUBP/CNVC 0x34c0).
//
// What this models (and why each field is needed):
//   * DP_PIXEL_FORMAT.DP_COMPONENT_DEPTH — the stream encoder's pixel-component depth:
//     0 = 6bpc, 1 = 8bpc, 2 = 10bpc, 3 = 12bpc (AMD convention).
//   * DP_MSA_COLORIMETRY.DP_MSA_MISC0 bits [7:5] — the Main Stream Attribute color depth:
//     000 = 6bpc, 001 = 8bpc, 010 = 10bpc, 011 = 12bpc. This is what the sink reads.
//   * FMT_BIT_DEPTH_CONTROL — truncation/spatial-dither/temporal-dither enables. For a
//     10bpc surface scanned out as 10bpc they must all be off (no narrowing, no dither).
//   * PHYPLLA_PIXCLK_RESYNC_CNTL.DCCG_DEEP_COLOR_CNTL [5:4] — the DCCG deep-color ratio
//     (0 = 8bpc, 1 = 10bpc). It is a subfield of a block the live GOP leaves disabled, so
//     writing it is functionally inert here; it is still snapshotted and restored exactly.
//   * HUBP_DCSURF_SURFACE_CONFIG.SURFACE_FORMAT / CNVC_SURFACE_PIXEL_FORMAT.FORMAT —
//     the surface format (8 = ARGB8888, 10 = ARGB2101010).
//
// The DP stream registers are VERIFIED, never rewritten while the stream is enabled: the
// Live-Verified Baseline Rule forbids rebuilding a live link, and on this panel the GOP
// already trained it at 10bpc. If the live stream is not already 10bpc RGB with the stream
// enabled, the apply is refused. Only FMT/DCCG/HUBP/CNVC are written, and the exact prior
// values are restored bit-for-bit.
#pragma once
#include <stdint.h>

namespace phx::dc314 {

// ---- absolute register offsets (segment bases included) -----------------------------------------
inline constexpr uint32_t kRegDp0LinkCntl          = 0x055c8u; // DP0_DP_LINK_CNTL
inline constexpr uint32_t kRegDp0PixelFormat       = 0x055c9u; // DP0_DP_PIXEL_FORMAT
inline constexpr uint32_t kRegDp0MsaColorimetry    = 0x055cau; // DP0_DP_MSA_COLORIMETRY
inline constexpr uint32_t kRegDp0VidStreamCntl     = 0x055ccu; // DP0_DP_VID_STREAM_CNTL
inline constexpr uint32_t kRegFmt0BitDepthControl  = 0x04d01u; // FMT0_FMT_BIT_DEPTH_CONTROL
inline constexpr uint32_t kRegPhyPllAPixclkResync  = 0x00100u; // PHYPLLA_PIXCLK_RESYNC_CNTL
inline constexpr uint32_t kRegHubpSurfaceConfig    = 0x03aa5u; // HUBP0_DCSURF_SURFACE_CONFIG
inline constexpr uint32_t kRegCnvcSurfacePixelFmt  = 0x0418fu; // CNVC_CFG0_CNVC_SURFACE_PIXEL_FORMAT

// ---- bitfields -----------------------------------------------------------------------------------
inline constexpr uint32_t kDpPixelEncodingMask     = 0x00000007u; // [2:0], 0 = RGB
inline constexpr uint32_t kDpComponentDepthShift   = 24u;
inline constexpr uint32_t kDpComponentDepthMask    = 0x07000000u; // [26:24]
inline constexpr uint32_t kDpMsaMisc0Shift         = 24u;
inline constexpr uint32_t kDpMsaMisc0Mask          = 0xff000000u; // [31:24]
inline constexpr uint32_t kDpVidStreamEnable       = 0x00000001u; // bit 0
inline constexpr uint32_t kDpVidStreamStatus       = 0x00010000u; // bit 16

inline constexpr uint32_t kFmtTruncateEn           = 0x00000001u; // bit 0
inline constexpr uint32_t kFmtSpatialDitherEn      = 0x00000100u; // bit 8
inline constexpr uint32_t kFmtTemporalDitherEn     = 0x00010000u; // bit 16
inline constexpr uint32_t kFmtAnyNarrowing        = kFmtTruncateEn | kFmtSpatialDitherEn | kFmtTemporalDitherEn;

inline constexpr uint32_t kDccgDeepColorShift      = 4u;
inline constexpr uint32_t kDccgDeepColorMask       = 0x00000030u; // [5:4]

inline constexpr uint32_t kSurfaceFormatMask       = 0x0000007fu; // HUBP + CNVC format field
inline constexpr uint32_t kDcnFormatArgb8888       = 8u;
inline constexpr uint32_t kDcnFormatArgb2101010    = 10u;

// ---- field encodings -----------------------------------------------------------------------------
// DP_MSA_MISC0 bits [7:5] color depth. 0xffffffff = unsupported depth.
inline constexpr uint32_t msaMisc0ForBpc(unsigned bpc) {
    switch (bpc) {
    case 6:  return 0u << 5;   // 000
    case 8:  return 1u << 5;   // 001
    case 10: return 2u << 5;   // 010
    case 12: return 3u << 5;   // 011
    default: return 0xffffffffu;
    }
}
// DP_PIXEL_FORMAT.DP_COMPONENT_DEPTH. 0xffffffff = unsupported depth.
inline constexpr uint32_t dpComponentDepthForBpc(unsigned bpc) {
    switch (bpc) {
    case 6:  return 0u;
    case 8:  return 1u;
    case 10: return 2u;
    case 12: return 3u;
    default: return 0xffffffffu;
    }
}
inline constexpr uint32_t dcnFormatForBpc(unsigned bpc) {
    return bpc == 10 ? kDcnFormatArgb2101010 : kDcnFormatArgb8888;
}
// DCCG_DEEP_COLOR_CNTL: 0 = 8bpc, 1 = 10bpc, 2 = 12bpc.
inline constexpr uint32_t dccgDeepColorForBpc(unsigned bpc) {
    return bpc == 10 ? 1u : (bpc == 12 ? 2u : 0u);
}
// FMT_BIT_DEPTH_CONTROL for an output at `bpc`: no truncation and no dither when the
// surface depth equals the output depth. The three enable bits are cleared, every other
// field (dither depth/offsets, FRC selects) is left to the caller's prior value.
inline constexpr uint32_t fmtBitDepthControlForOutput(uint32_t prior, unsigned bpc) {
    (void)bpc;
    return prior & ~kFmtAnyNarrowing;
}

inline constexpr uint32_t withField(uint32_t reg, uint32_t mask, uint32_t shift, uint32_t value) {
    return (reg & ~mask) | ((value << shift) & mask);
}
inline constexpr uint32_t fieldValue(uint32_t reg, uint32_t mask, uint32_t shift) {
    return (reg & mask) >> shift;
}

inline constexpr bool dpComponentDepthIsTenBit(uint32_t pixelFormat) {
    return fieldValue(pixelFormat, kDpComponentDepthMask, kDpComponentDepthShift) == 2u;
}
inline constexpr bool dpEncodingIsRgb(uint32_t pixelFormat) {
    return (pixelFormat & kDpPixelEncodingMask) == 0u;
}
inline constexpr bool msaMisc0IsTenBit(uint32_t msaColorimetry) {
    return fieldValue(msaColorimetry, kDpMsaMisc0Mask, kDpMsaMisc0Shift) == (2u << 5);
}
inline constexpr bool dpStreamEnabled(uint32_t vidStreamCntl) {
    return (vidStreamCntl & (kDpVidStreamEnable | kDpVidStreamStatus)) ==
           (kDpVidStreamEnable | kDpVidStreamStatus);
}

// ---- 8b/10b link-bandwidth guard -----------------------------------------------------------------
// A DisplayPort lane carries raw bits at linkRateMbps and 8b/10b uses 10 symbols per 8 data
// bits, so the usable payload is raw * 0.8. HBR2 = 5400 Mbps/lane, HBR3 = 8100 Mbps/lane.
// The stream needs pixelClockHz * bpc * 3 bits/s (three components). `kComfortPercent` is 95:
// a stream at 96% of payload (10bpc @120 Hz on 4-lane HBR2) is refused even though it is under
// 100%. 4-lane HBR3 (64%) and 10bpc @60 Hz on 4-lane HBR2 (48%) pass.
inline constexpr uint32_t kComfortPercent = 95u;

inline constexpr bool deepColorFitsLink(uint64_t pixelClockHz, unsigned bpc,
                                        uint32_t linkRateMbps, unsigned laneCount) {
    if (!pixelClockHz || !linkRateMbps || !laneCount) return false;
    if (bpc != 6 && bpc != 8 && bpc != 10 && bpc != 12) return false;
    const uint64_t payload = pixelClockHz * bpc * 3ull;                  // bits/s (24/30/36 bpp)
    const uint64_t capacity = static_cast<uint64_t>(linkRateMbps) * 1000000ull *
                              laneCount * 8ull / 10ull;                  // 8b/10b payload bits/s
    return payload * 100ull <= capacity * kComfortPercent;
}
// The hard 8b/10b ceiling (< 100%). Kept separate so a caller can report the difference
// between "outside the comfortable margin" and "cannot physically fit".
inline constexpr bool deepColorFitsLinkHard(uint64_t pixelClockHz, unsigned bpc,
                                            uint32_t linkRateMbps, unsigned laneCount) {
    if (!pixelClockHz || !linkRateMbps || !laneCount) return false;
    if (bpc != 6 && bpc != 8 && bpc != 10 && bpc != 12) return false;
    const uint64_t payload = pixelClockHz * bpc * 3ull;
    const uint64_t capacity = static_cast<uint64_t>(linkRateMbps) * 1000000ull *
                              laneCount * 8ull / 10ull;
    return payload < capacity;
}

// ---- exact-state snapshot / plan / apply / restore -----------------------------------------------
struct DeepColorState {
    uint32_t dpPixelFormat = 0;
    uint32_t dpMsaColorimetry = 0;
    uint32_t dpVidStreamCntl = 0;
    uint32_t dpLinkCntl = 0;
    uint32_t fmtBitDepthControl = 0;
    uint32_t pixclkResync = 0;
    uint32_t hubpSurfaceConfig = 0;
    uint32_t cnvcSurfacePixelFormat = 0;
    bool valid = false;
};

enum Refusal : uint32_t {
    kOk = 0,
    kBadBpc = 1,
    kUnreadable = 2,
    kDpNotTenBitRgb = 3,
    kDpStreamOff = 4,
    kSurfaceFormatInvalid = 5,
};

struct ApplyPlan {
    uint32_t fmtBitDepthControl = 0;      // value to write
    uint32_t pixclkResync = 0;            // value to write (DCCG field set, others preserved)
    uint32_t hubpSurfaceConfig = 0;       // value to write (format field set)
    uint32_t cnvcSurfacePixelFormat = 0;  // value to write (format field set)
    bool writeSurfaceFormat = true;       // false while a zero-copy frame owns HUBP/CNVC
};

// Read the eight registers once. All eight must be readable (not 0xffffffff).
template <typename ReadReg>
DeepColorState captureState(const ReadReg &read) {
    DeepColorState s;
    s.dpPixelFormat = read(kRegDp0PixelFormat);
    s.dpMsaColorimetry = read(kRegDp0MsaColorimetry);
    s.dpVidStreamCntl = read(kRegDp0VidStreamCntl);
    s.dpLinkCntl = read(kRegDp0LinkCntl);
    s.fmtBitDepthControl = read(kRegFmt0BitDepthControl);
    s.pixclkResync = read(kRegPhyPllAPixclkResync);
    s.hubpSurfaceConfig = read(kRegHubpSurfaceConfig);
    s.cnvcSurfacePixelFormat = read(kRegCnvcSurfacePixelFmt);
    s.valid = s.dpPixelFormat != 0xffffffffu && s.dpMsaColorimetry != 0xffffffffu &&
              s.dpVidStreamCntl != 0xffffffffu && s.dpLinkCntl != 0xffffffffu &&
              s.fmtBitDepthControl != 0xffffffffu && s.pixclkResync != 0xffffffffu &&
              s.hubpSurfaceConfig != 0xffffffffu && s.cnvcSurfacePixelFormat != 0xffffffffu;
    return s;
}

// Build the exact values to program for `bpc`, or return a Refusal without touching anything.
inline uint32_t planTenBit(const DeepColorState &s, unsigned bpc, ApplyPlan &out,
                           bool writeSurfaceFormat = true) {
    out = ApplyPlan{};
    if (bpc != 10 && bpc != 12) return kBadBpc;
    if (!s.valid) return kUnreadable;
    // The stream encoder is verified, never rewritten: a mismatch means the GOP did not
    // train this link at the requested depth, so advertising the framebuffer depth would
    // put pixels the sink cannot interpret on the wire.
    if (!dpComponentDepthIsTenBit(s.dpPixelFormat) || !dpEncodingIsRgb(s.dpPixelFormat))
        return kDpNotTenBitRgb;
    if (!msaMisc0IsTenBit(s.dpMsaColorimetry)) return kDpNotTenBitRgb;
    if (!dpStreamEnabled(s.dpVidStreamCntl)) return kDpStreamOff;
    const uint32_t hubpFmt = s.hubpSurfaceConfig & kSurfaceFormatMask;
    const uint32_t cnvcFmt = s.cnvcSurfacePixelFormat & kSurfaceFormatMask;
    if (bpc == 10 && (hubpFmt != kDcnFormatArgb8888 && hubpFmt != kDcnFormatArgb2101010))
        return kSurfaceFormatInvalid;
    if (bpc == 10 && (cnvcFmt != kDcnFormatArgb8888 && cnvcFmt != kDcnFormatArgb2101010))
        return kSurfaceFormatInvalid;
    out.fmtBitDepthControl = fmtBitDepthControlForOutput(s.fmtBitDepthControl, bpc);
    out.pixclkResync = withField(s.pixclkResync, kDccgDeepColorMask, kDccgDeepColorShift,
                                 dccgDeepColorForBpc(bpc));
    out.hubpSurfaceConfig = withField(s.hubpSurfaceConfig, kSurfaceFormatMask, 0,
                                      dcnFormatForBpc(bpc));
    out.cnvcSurfacePixelFormat = withField(s.cnvcSurfacePixelFormat, kSurfaceFormatMask, 0,
                                           dcnFormatForBpc(bpc));
    out.writeSurfaceFormat = writeSurfaceFormat;
    return kOk;
}

template <typename WriteReg>
bool applyPlan(const ApplyPlan &p, const WriteReg &write) {
    if (!write(kRegFmt0BitDepthControl, p.fmtBitDepthControl)) return false;
    if (!write(kRegPhyPllAPixclkResync, p.pixclkResync)) return false;
    if (p.writeSurfaceFormat) {
        if (!write(kRegHubpSurfaceConfig, p.hubpSurfaceConfig)) return false;
        if (!write(kRegCnvcSurfacePixelFmt, p.cnvcSurfacePixelFormat)) return false;
    }
    return true;
}

// Restore exactly what the snapshot holds. The DP stream registers are only written if
// `restoreDp` is true; the normal path never wrote them, so it passes false.
template <typename WriteReg>
bool restoreState(const DeepColorState &s, const WriteReg &write, bool writeSurfaceFormat = true,
                  bool restoreDp = false) {
    if (!s.valid) return false;
    bool ok = true;
    if (restoreDp) {
        ok = ok && write(kRegDp0PixelFormat, s.dpPixelFormat);
        ok = ok && write(kRegDp0MsaColorimetry, s.dpMsaColorimetry);
    }
    ok = ok && write(kRegFmt0BitDepthControl, s.fmtBitDepthControl);
    ok = ok && write(kRegPhyPllAPixclkResync, s.pixclkResync);
    if (writeSurfaceFormat) {
        ok = ok && write(kRegHubpSurfaceConfig, s.hubpSurfaceConfig);
        ok = ok && write(kRegCnvcSurfacePixelFmt, s.cnvcSurfacePixelFormat);
    }
    return ok;
}

// Read back and compare the fields the plan owns. The DP stream must still be at the
// snapshot values (it was only verified, never written).
template <typename ReadReg>
bool stateMatchesPlan(const DeepColorState &s, const ApplyPlan &p, const ReadReg &read,
                      bool checkSurfaceFormat = true) {
    const uint32_t pf = read(kRegDp0PixelFormat);
    const uint32_t msa = read(kRegDp0MsaColorimetry);
    const uint32_t vs = read(kRegDp0VidStreamCntl);
    if (pf != s.dpPixelFormat || msa != s.dpMsaColorimetry || vs != s.dpVidStreamCntl) return false;
    if (read(kRegFmt0BitDepthControl) != p.fmtBitDepthControl) return false;
    if (read(kRegPhyPllAPixclkResync) != p.pixclkResync) return false;
    if (checkSurfaceFormat && p.writeSurfaceFormat) {
        if (read(kRegHubpSurfaceConfig) != p.hubpSurfaceConfig) return false;
        if (read(kRegCnvcSurfacePixelFmt) != p.cnvcSurfacePixelFormat) return false;
    }
    return true;
}

template <typename ReadReg>
bool stateMatchesSnapshot(const DeepColorState &s, const ReadReg &read,
                          bool checkSurfaceFormat = true) {
    if (!s.valid) return false;
    if (read(kRegDp0PixelFormat) != s.dpPixelFormat) return false;
    if (read(kRegDp0MsaColorimetry) != s.dpMsaColorimetry) return false;
    if (read(kRegDp0VidStreamCntl) != s.dpVidStreamCntl) return false;
    if (read(kRegFmt0BitDepthControl) != s.fmtBitDepthControl) return false;
    if (read(kRegPhyPllAPixclkResync) != s.pixclkResync) return false;
    if (checkSurfaceFormat) {
        if (read(kRegHubpSurfaceConfig) != s.hubpSurfaceConfig) return false;
        if (read(kRegCnvcSurfacePixelFmt) != s.cnvcSurfacePixelFormat) return false;
    }
    return true;
}

} // namespace phx::dc314