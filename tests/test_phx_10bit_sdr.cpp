// Item #47 Stage 2: host ASan/UBSan tests for the opt-in 30-bit SDR (ARGB2101010) path.
//
// Covers, without any hardware access:
//   * the 8b/10b link-bandwidth guard (10bpc @120 on 4-lane HBR3 vs HBR2, 10bpc @60);
//   * DP MSA_MISC0 / DP_COMPONENT_DEPTH / FMT / DCCG bitfield encodings;
//   * the exact-state snapshot -> plan -> apply -> restore machine;
//   * the AGDC K5 link reply at 8 and 10 bpc (SDR preserved, HDR never claimed);
//   * the PhxAMDFB depth table (depth 0/1 masks, gate-off identity);
//   * l10r -> DCN ARGB2101010 zero-copy and the scaled-HiDPI backing;
//   * the CPU-copy transform matrix (narrow / preserve / expand / refuse);
//   * the independent NVRAM phxfb-10bit parser, boot precedence and refresh edge trigger;
//   * the read-only DCN register-snapshot decoder/formatter (Stage 5A).
#include "../src/amd/phx_dcn314_deepcolor.h"
#include "../src/phxaccel/accel/phxfb_10bit.h"
#include "../src/phxaccel/accel/nvrm-agdc-k5.h"
#include "../src/phxaccel/accel/phx_dcn_zerocopy.h"
#include "../src/phxaccel/accel/phx_dcn_handoff.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace dc = phx::dc314;
namespace fb = phx::fb10;

// ---- bandwidth ------------------------------------------------------------------------------------
static void testBandwidth() {
    constexpr uint64_t kPclk120 = 552921600ull;  // 2720 x 1694 x 120
    constexpr uint64_t kPclk60  = 276460800ull;  // 2720 x 1694 x 60
    constexpr uint32_t kHbr2 = 5400;             // Mbps per lane
    constexpr uint32_t kHbr3 = 8100;

    // 10bpc @120: 16.588 Gbps payload -> 64% on 4xHBR3, 96% on 4xHBR2.
    assert(dc::deepColorFitsLink(kPclk120, 10, kHbr3, 4));
    assert(!dc::deepColorFitsLink(kPclk120, 10, kHbr2, 4));
    // ... but 96% is still under the hard 8b/10b ceiling.
    assert(dc::deepColorFitsLinkHard(kPclk120, 10, kHbr2, 4));
    // 10bpc @60 fits both.
    assert(dc::deepColorFitsLink(kPclk60, 10, kHbr2, 4));
    assert(dc::deepColorFitsLink(kPclk60, 10, kHbr3, 4));
    // 8bpc @120 is 77% on 4xHBR2 and fits.
    assert(dc::deepColorFitsLink(kPclk120, 8, kHbr2, 4));
    // Two lanes never carry 10bpc @120.
    assert(!dc::deepColorFitsLink(kPclk120, 10, kHbr3, 2));
    // 12bpc @120: 19.9 Gbps -> 77% on 4xHBR3, over capacity on 4xHBR2.
    assert(dc::deepColorFitsLink(kPclk120, 12, kHbr3, 4));
    assert(!dc::deepColorFitsLink(kPclk120, 12, kHbr2, 4));
    // Degenerate inputs.
    assert(!dc::deepColorFitsLink(0, 10, kHbr3, 4));
    assert(!dc::deepColorFitsLink(kPclk120, 10, 0, 4));
    assert(!dc::deepColorFitsLink(kPclk120, 10, kHbr3, 0));
    assert(!dc::deepColorFitsLink(kPclk120, 9, kHbr3, 4));
    assert(!dc::deepColorFitsLinkHard(kPclk120, 10, kHbr2, 2));
}

// ---- field encodings ------------------------------------------------------------------------------
static void testFieldEncodings() {
    assert(dc::msaMisc0ForBpc(6) == 0x00u);
    assert(dc::msaMisc0ForBpc(8) == 0x20u);
    assert(dc::msaMisc0ForBpc(10) == 0x40u);
    assert(dc::msaMisc0ForBpc(12) == 0x60u);
    assert(dc::msaMisc0ForBpc(9) == 0xffffffffu);

    assert(dc::dpComponentDepthForBpc(6) == 0u);
    assert(dc::dpComponentDepthForBpc(8) == 1u);
    assert(dc::dpComponentDepthForBpc(10) == 2u);
    assert(dc::dpComponentDepthForBpc(12) == 3u);
    assert(dc::dpComponentDepthForBpc(9) == 0xffffffffu);

    assert(dc::dcnFormatForBpc(8) == dc::kDcnFormatArgb8888);
    assert(dc::dcnFormatForBpc(10) == dc::kDcnFormatArgb2101010);

    assert(dc::dccgDeepColorForBpc(8) == 0u);
    assert(dc::dccgDeepColorForBpc(10) == 1u);
    assert(dc::dccgDeepColorForBpc(12) == 2u);

    // Field replacement preserves every other bit.
    assert(dc::withField(0x40000000u, dc::kDpMsaMisc0Mask, dc::kDpMsaMisc0Shift, 0x20u) == 0x20000000u);
    assert(dc::withField(0x000000ffu, dc::kDccgDeepColorMask, dc::kDccgDeepColorShift, 1u) == 0x000000dfu);

    // FMT: only the three narrowing enables are cleared; dither depths / FRC selects stay.
    const uint32_t prior = dc::kFmtTruncateEn | dc::kFmtSpatialDitherEn |
                           dc::kFmtTemporalDitherEn | 0x00000600u | 0x0c000000u;
    const uint32_t out = dc::fmtBitDepthControlForOutput(prior, 10);
    assert(out == (0x00000600u | 0x0c000000u));
    assert((out & dc::kFmtAnyNarrowing) == 0);
    assert(dc::fmtBitDepthControlForOutput(0u, 10) == 0u);
}

static void testLiveDecoding() {
    // The exact values read from the live GOP stream (Stage 2 probe).
    assert(dc::dpComponentDepthIsTenBit(0x02000000u));
    assert(dc::dpEncodingIsRgb(0x02000000u));
    assert(dc::msaMisc0IsTenBit(0x40000000u));
    assert(dc::dpStreamEnabled(0x00010201u));

    assert(!dc::dpComponentDepthIsTenBit(0x01000000u));  // 8bpc
    assert(!dc::dpEncodingIsRgb(0x02000001u));           // YCbCr
    assert(!dc::msaMisc0IsTenBit(0x20000000u));          // 8bpc
    assert(!dc::dpStreamEnabled(0x00000201u));           // enable, status off
    assert(!dc::dpStreamEnabled(0x00010200u));           // status on, enable off
}

// ---- snapshot / plan / apply / restore -------------------------------------------------------------
struct RegFile {
    std::unordered_map<uint32_t, uint32_t> m;
    uint32_t read(uint32_t r) const {
        const auto it = m.find(r);
        return it == m.end() ? 0xffffffffu : it->second;
    }
    bool write(uint32_t r, uint32_t v) {
        m[r] = v;
        return true;
    }
};

static RegFile liveGopState() {
    RegFile rf;
    rf.m[dc::kRegDp0PixelFormat] = 0x02000000u;       // 10bpc RGB
    rf.m[dc::kRegDp0MsaColorimetry] = 0x40000000u;    // MISC0 = 010b
    rf.m[dc::kRegDp0VidStreamCntl] = 0x00010201u;     // enabled + status
    rf.m[dc::kRegDp0LinkCntl] = 0x00000110u;          // trained + ready
    rf.m[dc::kRegFmt0BitDepthControl] = 0x00000000u;  // no truncation/dither
    rf.m[dc::kRegPhyPllAPixclkResync] = 0x00000000u;  // resync block off
    rf.m[dc::kRegHubpSurfaceConfig] = 0x00000008u;    // ARGB8888
    rf.m[dc::kRegCnvcSurfacePixelFmt] = 0x00000008u;  // ARGB8888
    return rf;
}

static void testApplyRestore() {
    RegFile rf = liveGopState();
    const auto read = [&rf](uint32_t r) { return rf.read(r); };
    const auto write = [&rf](uint32_t r, uint32_t v) { return rf.write(r, v); };

    const dc::DeepColorState snap = dc::captureState(read);
    assert(snap.valid);
    assert(snap.dpPixelFormat == 0x02000000u);

    dc::ApplyPlan plan{};
    assert(dc::planTenBit(snap, 10, plan, true) == dc::kOk);
    assert(plan.fmtBitDepthControl == 0u);
    assert(plan.pixclkResync == 0x00000010u);
    assert((plan.hubpSurfaceConfig & dc::kSurfaceFormatMask) == dc::kDcnFormatArgb2101010);
    assert((plan.cnvcSurfacePixelFormat & dc::kSurfaceFormatMask) == dc::kDcnFormatArgb2101010);
    // Non-format bits of the surface registers are preserved.
    assert((plan.hubpSurfaceConfig & ~dc::kSurfaceFormatMask) ==
           (snap.hubpSurfaceConfig & ~dc::kSurfaceFormatMask));
    assert((plan.cnvcSurfacePixelFormat & ~dc::kSurfaceFormatMask) ==
           (snap.cnvcSurfacePixelFormat & ~dc::kSurfaceFormatMask));

    assert(dc::applyPlan(plan, write));
    assert(rf.read(dc::kRegFmt0BitDepthControl) == 0u);
    assert(rf.read(dc::kRegPhyPllAPixclkResync) == 0x00000010u);
    assert((rf.read(dc::kRegHubpSurfaceConfig) & dc::kSurfaceFormatMask) == 10u);
    assert((rf.read(dc::kRegCnvcSurfacePixelFmt) & dc::kSurfaceFormatMask) == 10u);
    // The DP stream is verified, never written.
    assert(rf.read(dc::kRegDp0PixelFormat) == 0x02000000u);
    assert(rf.read(dc::kRegDp0MsaColorimetry) == 0x40000000u);
    assert(rf.read(dc::kRegDp0VidStreamCntl) == 0x00010201u);
    assert(dc::stateMatchesPlan(snap, plan, read, true));

    // Exact rollback: every one of the four written registers is the original value again.
    assert(dc::restoreState(snap, write, true));
    assert(dc::stateMatchesSnapshot(snap, read, true));
    assert(rf.read(dc::kRegFmt0BitDepthControl) == 0u);
    assert(rf.read(dc::kRegPhyPllAPixclkResync) == 0u);
    assert(rf.read(dc::kRegHubpSurfaceConfig) == 0x00000008u);
    assert(rf.read(dc::kRegCnvcSurfacePixelFmt) == 0x00000008u);
}

static void testPlanPreservesOtherBits() {
    RegFile rf = liveGopState();
    rf.m[dc::kRegFmt0BitDepthControl] = dc::kFmtTruncateEn | 0x00000600u;
    rf.m[dc::kRegPhyPllAPixclkResync] = 0x00000101u;  // DTO status + pixclk enable
    rf.m[dc::kRegHubpSurfaceConfig] = 0x00000008u | 0x10000000u;
    rf.m[dc::kRegCnvcSurfacePixelFmt] = 0x00000008u | 0x00000100u;

    const auto read = [&rf](uint32_t r) { return rf.read(r); };
    const dc::DeepColorState snap = dc::captureState(read);
    dc::ApplyPlan plan{};
    assert(dc::planTenBit(snap, 10, plan, true) == dc::kOk);
    assert(plan.fmtBitDepthControl == 0x00000600u);
    assert(plan.pixclkResync == 0x00000111u);
    assert(plan.hubpSurfaceConfig == (0x10000000u | 10u));
    assert(plan.cnvcSurfacePixelFormat == (0x00000100u | 10u));
}

static void testRejections() {
    // Not 10bpc on the wire.
    {
        RegFile rf = liveGopState();
        rf.m[dc::kRegDp0PixelFormat] = 0x01000000u;
        const auto read = [&rf](uint32_t r) { return rf.read(r); };
        dc::ApplyPlan plan{};
        assert(dc::planTenBit(dc::captureState(read), 10, plan) == dc::kDpNotTenBitRgb);
    }
    // MSA says 8bpc.
    {
        RegFile rf = liveGopState();
        rf.m[dc::kRegDp0MsaColorimetry] = 0x20000000u;
        const auto read = [&rf](uint32_t r) { return rf.read(r); };
        dc::ApplyPlan plan{};
        assert(dc::planTenBit(dc::captureState(read), 10, plan) == dc::kDpNotTenBitRgb);
    }
    // Stream not fully on.
    {
        RegFile rf = liveGopState();
        rf.m[dc::kRegDp0VidStreamCntl] = 0x00000001u;  // enable set, status not on
        const auto read = [&rf](uint32_t r) { return rf.read(r); };
        dc::ApplyPlan plan{};
        assert(dc::planTenBit(dc::captureState(read), 10, plan) == dc::kDpStreamOff);
    }
    // Unreadable MMIO.
    {
        RegFile rf;
        const auto read = [&rf](uint32_t r) { return rf.read(r); };
        const dc::DeepColorState s = dc::captureState(read);
        assert(!s.valid);
        dc::ApplyPlan plan{};
        assert(dc::planTenBit(s, 10, plan) == dc::kUnreadable);
    }
    // Unsupported bpc.
    {
        RegFile rf = liveGopState();
        const auto read = [&rf](uint32_t r) { return rf.read(r); };
        dc::ApplyPlan plan{};
        assert(dc::planTenBit(dc::captureState(read), 8, plan) == dc::kBadBpc);
    }
    // A surface format that is neither ARGB8888 nor ARGB2101010.
    {
        RegFile rf = liveGopState();
        rf.m[dc::kRegHubpSurfaceConfig] = 3u;
        const auto read = [&rf](uint32_t r) { return rf.read(r); };
        dc::ApplyPlan plan{};
        assert(dc::planTenBit(dc::captureState(read), 10, plan) == dc::kSurfaceFormatInvalid);
    }
}

// ---- AGDC K5 --------------------------------------------------------------------------------------
static void fillTiming(uint32_t t[NVK5_TIMING_WORDS]) {
    for (unsigned i = 0; i < NVK5_TIMING_WORDS; ++i) t[i] = 0;
    t[NVK5_T_TAG] = NVK5_TIMING_TAG;
    t[NVK5_T_HVIS] = 2560; t[NVK5_T_HSS] = 2608; t[NVK5_T_HSE] = 2640; t[NVK5_T_HTOT] = 2720;
    t[NVK5_T_VVIS] = 1600; t[NVK5_T_VSS] = 1603; t[NVK5_T_VSE] = 1609; t[NVK5_T_VTOT] = 1694;
    t[NVK5_T_PCLK] = 552921600; t[NVK5_T_REFRESH_MHZ] = 120000;
    t[NVK5_T_HSYNCPOS] = 1; t[NVK5_T_VSYNCPOS] = 0;
}

static void testAgdcK5() {
    uint32_t t[NVK5_TIMING_WORDS];
    fillTiming(t);
    assert(nvk5_timing_bad(t, sizeof t) == 0);

    NVAGDCLinkConfig l{};
    l.id = 7;
    nvk5_fill_link(&l, t, NVK5_BPC_8);
    assert(l.timing.pixelEncoding == 0x0001u);
    assert(l.timing.bitsPerColorComponent == NVK5_BPC_8);
    assert(l.timing.colorimetry == 0x0001u);    // standard, never BT.2020
    assert(l.timing.dynamicRange == 0x0001u);   // SDR, never HDR
    assert(l.timing.hActive == 2560 && l.timing.vActive == 1600);
    assert(l.timing.pixelClock == 552921600ull);

    nvk5_fill_link(&l, t, NVK5_BPC_10);
    assert(l.timing.bitsPerColorComponent == NVK5_BPC_10);
    assert(l.timing.colorimetry == 0x0001u);
    assert(l.timing.dynamicRange == 0x0001u);

    // The full reply path carries the head's depth; a zero defaults to 8bpc (origin/main).
    NVAGDCLinkConfig in{}, out{};
    in.id = 0;
    const nvk5_head h10 = {t, sizeof t, 0, NVK5_BPC_10};
    int why = 0; int32_t idx = -1;
    assert(nvk5_answer_heads(NVK5_CMD_LINKCONFIG, &in, sizeof in, &out, sizeof out,
                             &h10, 1, &why, &idx) == NVK5_R_LINK);
    assert(idx == 0);
    assert(out.timing.bitsPerColorComponent == NVK5_BPC_10);
    assert(out.timing.dynamicRange == 0x0001u);

    const nvk5_head h0 = {t, sizeof t, 0, 0};
    NVAGDCLinkConfig out0{};
    assert(nvk5_answer_heads(NVK5_CMD_LINKCONFIG, &in, sizeof in, &out0, sizeof out0,
                             &h0, 1, &why, &idx) == NVK5_R_LINK);
    assert(out0.timing.bitsPerColorComponent == NVK5_BPC_8);
}

// ---- PhxAMDFB depth table -------------------------------------------------------------------------
static void testDepthTable() {
    assert(fb::depthValid(fb::kDepth8, false));
    assert(!fb::depthValid(fb::kDepth10, false));
    assert(fb::depthValid(fb::kDepth8, true));
    assert(fb::depthValid(fb::kDepth10, true));
    assert(!fb::depthValid(2, true));

    assert(fb::maxDepthIndex(false) == 0u);
    assert(fb::maxDepthIndex(true) == 1u);
    assert(!fb::advertisesThirtyBit(false, true));
    assert(!fb::advertisesThirtyBit(true, false));
    assert(fb::advertisesThirtyBit(true, true));

    const fb::PixelInfo eight = fb::pixelInfoForDepth(fb::kDepth8);
    assert(eight.bitsPerPixel == 32u && eight.bitsPerComponent == 8u && eight.componentCount == 3u);
    assert(eight.componentMasks[0] == 0x00ff0000u);
    assert(eight.componentMasks[1] == 0x0000ff00u);
    assert(eight.componentMasks[2] == 0x000000ffu);

    const fb::PixelInfo ten = fb::pixelInfoForDepth(fb::kDepth10);
    assert(ten.bitsPerPixel == 32u && ten.bitsPerComponent == 10u && ten.componentCount == 3u);
    assert(ten.componentMasks[0] == 0x3ff00000u);
    assert(ten.componentMasks[1] == 0x000ffc00u);
    assert(ten.componentMasks[2] == 0x000003ffu);
    // The masks cover 30 bits and do not overlap.
    assert((ten.componentMasks[0] & ten.componentMasks[1]) == 0u);
    assert((ten.componentMasks[1] & ten.componentMasks[2]) == 0u);
    assert((ten.componentMasks[0] | ten.componentMasks[1] | ten.componentMasks[2]) == 0x3fffffffu);
}

// ---- zero-copy / scaled HiDPI ---------------------------------------------------------------------
static void testZeroCopyAndScaled() {
    using namespace phx::dcnzc;
    uint32_t dcnFmt = 0;
    assert(dcnPixelFormatFor(kPixelFormatL10r, dcnFmt) && dcnFmt == kDcnFormatArgb2101010);
    assert(dcnPixelFormatFor(kPixelFormatBgra, dcnFmt) && dcnFmt == kDcnFormatArgb8888);

    uint64_t bytes = 0; uint32_t pages = 0;
    assert(validSurfaceRequest(kPixelFormatL10r, 2560, 1600, 10240, 2560, 1600, 10240, bytes, pages));
    assert(bytes == 16384000ull && pages == 4000u);

    // The 2880x1800 scaled backing is now admissible as either BGRA or l10r (same pitch).
    assert(classifyLayout(2880, 1800, 11520, 0, kPixelFormatL10r, 2560, 1600, 10240, true) ==
           LayoutKind::ScaledExact);
    assert(classifyLayout(2880, 1800, 11520, 0, kPixelFormatBgra, 2560, 1600, 10240, true) ==
           LayoutKind::ScaledExact);
    assert(isScaledHidpiBacking(2880, 1800, 11520, kPixelFormatL10r));
    assert(isScaledHidpiBacking(2880, 1800, 11520, kPixelFormatBgra));
    assert(!isScaledHidpiBacking(2560, 1600, 10240, kPixelFormatL10r));

    // HUBP admission accepts a 10-bit surface snapshot.
    std::unordered_map<uint32_t, uint32_t> registers = {
        {kRegHubpCntl, 0}, {kRegOtgControl, kOtgEnabledMask}, {kRegOdmSelect, 0},
        {kRegOtgGlobalCtl2, 0}, {kRegHubpSurfaceConfig, kDcnFormatArgb2101010},
        {kRegHubpReturnCtl, kArgbRedBlue}, {kRegHubpSurfaceCtl, 0}, {kRegHubpTilingConfig, 0},
        {kRegHubpViewportStart, 0}, {kRegHubpViewportDim, (1600u << 16) | 2560u},
        {kRegHubpPitch, 2559u}, {kRegHubpFlipCtl, 0}, {kRegHubpFlipCtl2, 0},
    };
    const auto read = [&registers](uint32_t reg) {
        const auto it = registers.find(reg);
        return it == registers.end() ? 0u : it->second;
    };
    assert(hubpGeometryReady(2560, 1600, 10240, read));
}

// ---- CPU copy --------------------------------------------------------------------------------------
static void testCpuCopyModes() {
    assert(fb::copyModeFor(false, fb::kPixelFormatBgra) == fb::kCopyAsIs);
    assert(fb::copyModeFor(false, fb::kPixelFormatL10r) == fb::kNarrow10To8);
    assert(fb::copyModeFor(true,  fb::kPixelFormatL10r) == fb::kCopyAsIs);
    assert(fb::copyModeFor(true,  fb::kPixelFormatBgra) == fb::kExpand8To10);
    assert(fb::copyModeFor(false, 0x52474241u) == fb::kRefuse);
    assert(fb::copyModeFor(true,  0x52474241u) == fb::kRefuse);

    assert(fb::transformPixel(fb::kCopyAsIs, 0x12345678u) == 0x12345678u);
    assert(fb::transformPixel(fb::kRefuse, 0x12345678u) == 0x12345678u);

    // One pixel through both directions: XRGB8888 -> 10bpc -> 8bpc is lossless.
    const uint32_t pixel8 = 0x00abcdefu;   // R=ab G=cd B=ef
    const uint32_t pixel10 = fb::expand8To10(pixel8);
    assert((pixel10 & fb::kAlpha10) == fb::kAlpha10);
    // 0xab is not 0xff: the exact 10-bit values are (c << 2) | (c >> 6).
    assert(((pixel10 & fb::kMask10R) >> 20) == ((0xabu << 2) | (0xabu >> 6)));
    assert(((pixel10 & fb::kMask10G) >> 10) == ((0xcdu << 2) | (0xcdu >> 6)));
    assert((pixel10 & fb::kMask10B) == ((0xefu << 2) | (0xefu >> 6)));
    assert(fb::narrow10To8(pixel10) == 0xffabcdefu);

    // Every 8-bit channel value survives expand -> narrow.
    for (uint32_t c = 0; c < 256; ++c) {
        const uint32_t v8 = 0x00000000u | (c << 16) | (c << 8) | c;
        assert(fb::narrow10To8(fb::expand8To10(v8)) == (0xff000000u | v8));
    }

    // Narrowing an ARGB2101010 word keeps only the top 8 bits of each channel.
    const uint32_t v10 = 0xc0000000u | (0x3ffu << 20) | (0x200u << 10) | 0x001u;
    assert(fb::narrow10To8(v10) == 0xffff8000u);

    // The reference mode matrix matches the SSE scalar path's documented shifts.
    assert(fb::transformPixel(fb::kNarrow10To8, v10) == fb::narrow10To8(v10));
    assert(fb::transformPixel(fb::kExpand8To10, pixel8) == pixel10);
}

// ---- independent NVRAM early boot gate (Stage 5A) --------------------------------------------------
static void testNvramParser() {
    // Enabled: ASCII '1' (optionally NUL/whitespace padded) or one raw 0x01.
    const uint8_t one[] = {'1'};
    const uint8_t oneNul[] = {'1', '\0'};
    const uint8_t oneSpace[] = {'1', ' ', '\t', '\r', '\n', '\0'};
    const uint8_t byteOne[] = {0x01};
    assert(fb::nvramValueEnables(one, sizeof one));
    assert(fb::nvramValueEnables(oneNul, sizeof oneNul));
    assert(fb::nvramValueEnables(oneSpace, sizeof oneSpace));
    assert(fb::nvramValueEnables(byteOne, sizeof byteOne));

    // Everything else is strictly OFF (fail closed).
    const uint8_t zero[] = {'0'};
    const uint8_t byteZero[] = {0x00};
    const uint8_t empty[] = "";
    const uint8_t twoByteOne[] = {0x01, 0x00};
    const uint8_t ten[] = {'1', '0'};
    const uint8_t leadingSpace[] = {' ', '1'};
    const uint8_t oneJunk[] = {'1', 'x'};
    const uint8_t byteTwo[] = {0x02};
    assert(!fb::nvramValueEnables(nullptr, 0));
    assert(!fb::nvramValueEnables(empty, 0));
    assert(!fb::nvramValueEnables(zero, sizeof zero));
    assert(!fb::nvramValueEnables(byteZero, sizeof byteZero));
    assert(!fb::nvramValueEnables(twoByteOne, sizeof twoByteOne));
    assert(!fb::nvramValueEnables(ten, sizeof ten));
    assert(!fb::nvramValueEnables(leadingSpace, sizeof leadingSpace));
    assert(!fb::nvramValueEnables(oneJunk, sizeof oneJunk));
    assert(!fb::nvramValueEnables(byteTwo, sizeof byteTwo));
}

static void testGatePrecedence() {
    // Boot-arg disable beats boot-arg enable and NVRAM; boot-arg enable beats NVRAM.
    fb::GateDecision d = fb::resolveBootGate(false, false, false);
    assert(!d.enabled && d.source == fb::kGateOff);
    d = fb::resolveBootGate(false, false, true);
    assert(d.enabled && d.source == fb::kGateNvram);
    d = fb::resolveBootGate(false, true, false);
    assert(d.enabled && d.source == fb::kGateBootArg);
    d = fb::resolveBootGate(false, true, true);
    assert(d.enabled && d.source == fb::kGateBootArg);
    d = fb::resolveBootGate(true, false, true);
    assert(!d.enabled && d.source == fb::kGateOff);
    d = fb::resolveBootGate(true, true, true);
    assert(!d.enabled && d.source == fb::kGateOff);

    assert(std::strcmp(fb::gateSourceName(fb::kGateOff), "off") == 0);
    assert(std::strcmp(fb::gateSourceName(fb::kGateNvram), "nvram") == 0);
    assert(std::strcmp(fb::gateSourceName(fb::kGateBootArg), "boot-arg") == 0);
    assert(std::strcmp(fb::gateSourceName(fb::kGateSysctl), "sysctl") == 0);
}

static void testTransitionEdge() {
    // Never for an unstarted framebuffer or an unchanged eligibility answer.
    assert(!fb::transitionNeedsNotify(false, false, true));
    assert(!fb::transitionNeedsNotify(false, true, false));
    assert(!fb::transitionNeedsNotify(true, false, false));
    assert(!fb::transitionNeedsNotify(true, true, true));
    // Exactly the two sign changes.
    assert(fb::transitionNeedsNotify(true, false, true));
    assert(fb::transitionNeedsNotify(true, true, false));
}

static void testDcnSnapshot() {
    dc::DeepColorState s{};
    s.dpPixelFormat = dc::withField(0, dc::kDpComponentDepthMask, dc::kDpComponentDepthShift, 2u);
    s.dpMsaColorimetry = dc::withField(0, dc::kDpMsaMisc0Mask, dc::kDpMsaMisc0Shift, dc::msaMisc0ForBpc(10));
    s.dpVidStreamCntl = dc::kDpVidStreamEnable | dc::kDpVidStreamStatus;
    s.fmtBitDepthControl = 0;
    s.hubpSurfaceConfig = dc::kDcnFormatArgb2101010;
    s.cnvcSurfacePixelFormat = dc::kDcnFormatArgb2101010;
    s.valid = true;

    const fb::DcnDecoded ten = fb::decodeDcn(s);
    assert(ten.valid && ten.dpRgb && ten.dpTenBit && ten.msaTenBit && ten.streamEnabled && !ten.fmtNarrowing);
    assert(ten.hubpFormat == 10u && ten.cnvcFormat == 10u);
    assert(ten.dpComponentDepth == 2u && ten.msaColorDepth == 2u);

    dc::DeepColorState e{};
    e.dpPixelFormat = dc::withField(0, dc::kDpComponentDepthMask, dc::kDpComponentDepthShift, 1u);
    e.dpMsaColorimetry = dc::withField(0, dc::kDpMsaMisc0Mask, dc::kDpMsaMisc0Shift, dc::msaMisc0ForBpc(8));
    e.dpVidStreamCntl = 0;
    e.fmtBitDepthControl = dc::kFmtTruncateEn | dc::kFmtSpatialDitherEn;
    e.hubpSurfaceConfig = dc::kDcnFormatArgb8888;
    e.cnvcSurfacePixelFormat = dc::kDcnFormatArgb8888;
    e.valid = true;

    const fb::DcnDecoded eight = fb::decodeDcn(e);
    assert(eight.valid && eight.dpRgb && !eight.dpTenBit && !eight.msaTenBit && !eight.streamEnabled && eight.fmtNarrowing);
    assert(eight.hubpFormat == 8u && eight.cnvcFormat == 8u);
    assert(eight.dpComponentDepth == 1u && eight.msaColorDepth == 1u);

    // Exact textual fields, and the size contract.
    char buf[192];
    const size_t n = fb::formatDcnSnapshot(buf, sizeof buf, s);
    assert(n == std::strlen(buf));
    assert(std::strstr(buf, "valid=1") != nullptr);
    assert(std::strstr(buf, "hubp=0xa") != nullptr);
    assert(std::strstr(buf, "cnvc=0xa") != nullptr);
    assert(std::strstr(buf, "dpPix=0x2000000") != nullptr);

    // Truncation is bounds-safe (ASan) and keeps the string terminated.
    char tiny[8];
    std::memset(tiny, 0x7f, sizeof tiny);
    const size_t m = fb::formatDcnSnapshot(tiny, sizeof tiny, s);
    assert(m < sizeof tiny);
    assert(tiny[sizeof tiny - 1] == '\0');

    dc::DeepColorState bad{};
    char buf2[64];
    (void)fb::formatDcnSnapshot(buf2, sizeof buf2, bad);
    assert(std::strstr(buf2, "valid=0") != nullptr);
}

int main() {
    testBandwidth();
    testFieldEncodings();
    testLiveDecoding();
    testApplyRestore();
    testPlanPreservesOtherBits();
    testRejections();
    testAgdcK5();
    testDepthTable();
    testZeroCopyAndScaled();
    testCpuCopyModes();
    testNvramParser();
    testGatePrecedence();
    testTransitionEdge();
    testDcnSnapshot();
    std::puts("test_phx_10bit_sdr: all checks passed");
    return 0;
}