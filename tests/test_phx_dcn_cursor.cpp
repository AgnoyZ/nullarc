#include "../src/phxaccel/accel/phx_dcn_cursor.h"

#include <cassert>
#include <cstdint>
#include <vector>

using namespace phx::dcncur;

static void testRegisterOffsetsAndLayout() {
    assert(kRegCursorSettings == 0x03b1cu);
    assert(kRegCursorControl == 0x03b38u);
    assert(kRegCursorSurfAddrLo == 0x03b39u);
    assert(kRegCursorSurfAddrHi == 0x03b3au);
    assert(kRegCursorSize == 0x03b3bu);
    assert(kRegCursorPosition == 0x03b3cu);
    assert(kRegCursorHotSpot == 0x03b3du);
    assert(kRegCursorDstOffset == 0x03b3fu);
    assert(kRegCursorMemPwrCtrl == 0x03b40u);
    assert(kRegCnvcCur0Control == 0x041b1u);

    assert(kCursorSlotBytes == 65536u);
    assert(kCursorSlotPages == 16u);
    assert(kCursorTotalPages == 32u);
    assert(kCursorTotalBytes == 131072u);
    assert(kCursorPageStart == 8160u);
    assert(phx::dcnzc::kReservedCursorPages == 32u);
    assert(phx::dcnzc::kMaxScanoutPages == 8160u);

    const uint64_t slot0Buf0 = cursorVaForSlot(0, 0);
    const uint64_t slot0Buf1 = cursorVaForSlot(0, 1);
    const uint64_t slot1Buf0 = cursorVaForSlot(1, 0);
    assert(slot0Buf0 == phx::dcnzc::slotVa(0) + 8160ull * 4096ull);
    assert(slot0Buf1 == slot0Buf0 + 65536ull);
    assert(cursorVaForSlot(0, 2) == slot0Buf0);
    assert(slot1Buf0 == phx::dcnzc::slotVa(1) + 8160ull * 4096ull);
    assert(slot0Buf1 + kCursorSlotBytes == phx::dcnzc::slotVa(0) + phx::dcnzc::kMaxPages * phx::dcnzc::kPageBytes);

    uint64_t bytes = 0;
    uint32_t pages = 0;
    assert(phx::dcnzc::validSurfaceRequest(0x42475241u, 2560, 1600, 10240, 2560, 1600, 10240, bytes, pages));
    assert(pages == 4000u && pages <= phx::dcnzc::kMaxScanoutPages);
    // A 32 MiB surface (8192 pages) must be rejected because top 32 pages are reserved for cursor.
    assert(!phx::dcnzc::validSurfaceRequest(0x42475241u, 4096, 2048, 16384, 4096, 2048, 16384, bytes, pages));
}

static void testPitchAndLinesPerChunk() {
    uint32_t pitch = 0, hwPitch = 99, lpc = 99;
    assert(!selectCursorPitch(0, pitch, hwPitch));
    assert(!selectCursorPitch(129, pitch, hwPitch));
    assert(selectCursorPitch(1, pitch, hwPitch) && pitch == 64u && hwPitch == kCursorPitch64);
    assert(selectCursorPitch(32, pitch, hwPitch) && pitch == 64u && hwPitch == kCursorPitch64);
    assert(selectCursorPitch(64, pitch, hwPitch) && pitch == 64u && hwPitch == kCursorPitch64);
    assert(selectCursorPitch(65, pitch, hwPitch) && pitch == 128u && hwPitch == kCursorPitch128);
    assert(selectCursorPitch(96, pitch, hwPitch) && pitch == 128u && hwPitch == kCursorPitch128);
    assert(selectCursorPitch(128, pitch, hwPitch) && pitch == 128u && hwPitch == kCursorPitch128);

    assert(!selectLinesPerChunk32bpp(0, lpc));
    assert(!selectLinesPerChunk32bpp(257, lpc));
    assert(selectLinesPerChunk32bpp(16, lpc) && lpc == kCursorLpc16);
    assert(selectLinesPerChunk32bpp(32, lpc) && lpc == kCursorLpc16);
    assert(selectLinesPerChunk32bpp(33, lpc) && lpc == kCursorLpc8);
    assert(selectLinesPerChunk32bpp(64, lpc) && lpc == kCursorLpc8);
    assert(selectLinesPerChunk32bpp(65, lpc) && lpc == kCursorLpc4);
    assert(selectLinesPerChunk32bpp(96, lpc) && lpc == kCursorLpc4);
    assert(selectLinesPerChunk32bpp(128, lpc) && lpc == kCursorLpc4);

    // Every supported width has a pitch that covers it and fits the 128x128 buffer.
    for (uint32_t w = 1; w <= kMaxCursorDim; ++w) {
        uint32_t p = 0, code = 0, c = 0;
        assert(selectCursorPitch(w, p, code));
        assert(selectLinesPerChunk32bpp(w, c));
        assert(p >= w);
        assert(static_cast<uint64_t>(p) * kMaxCursorDim <= kCursorSlotBytes / sizeof(uint32_t));
        assert(p == (w <= 64u ? 64u : 128u));
        assert(code == (w <= 64u ? kCursorPitch64 : kCursorPitch128));
        assert(c == (w <= 32u ? kCursorLpc16 : w <= 64u ? kCursorLpc8 : kCursorLpc4));
    }
    // 256-wide cursors are intentionally outside kMaxCursorDim: the descriptor advertises 128.
    assert(!selectCursorPitch(256, pitch, hwPitch));
    assert(selectLinesPerChunk32bpp(256, lpc) && lpc == kCursorLpc2);
}

static void testRegisterEncodings() {
    assert(encodeCursorSize(64, 64) == ((64u << 16) | 64u));
    assert(encodeCursorSize(32, 48) == ((32u << 16) | 48u));

    // IOFramebuffer::convertCursorImage() hands us unpremultiplied pixels.
    assert(kCursorModeDefault == kCursorModeColorUnPreMultAlpha);
    assert(kCursorModeDefault == 3u);

    const uint32_t priorCtl = 0x80000000u | kCurCtlMagnify2x;
    const uint32_t enabledCtl = encodeCursorControl(
        priorCtl, true, kCursorModeDefault, kCursorPitch64, kCursorLpc8);
    assert((enabledCtl & 0x80000000u) == 0x80000000u);
    assert((enabledCtl & kCurCtlEnable) == kCurCtlEnable);
    assert((enabledCtl & kCurCtlReqMode) == kCurCtlReqMode);
    assert((enabledCtl & kCurCtlMagnify2x) == 0u);
    assert(((enabledCtl & kCurCtlModeMask) >> kCurCtlModeShift) == kCursorModeColorUnPreMultAlpha);
    assert(((enabledCtl & kCurCtlPitchMask) >> kCurCtlPitchShift) == kCursorPitch64);
    assert(((enabledCtl & kCurCtlLinesPerChunkMask) >> kCurCtlLinesPerChunkShift) == kCursorLpc8);

    const uint32_t disabledCtl = encodeCursorControl(
        enabledCtl, false, kCursorModeDefault, kCursorPitch128, kCursorLpc4);
    assert((disabledCtl & kCurCtlEnable) == 0u);
    assert(((disabledCtl & kCurCtlPitchMask) >> kCurCtlPitchShift) == kCursorPitch128);
    assert(((disabledCtl & kCurCtlLinesPerChunkMask) >> kCurCtlLinesPerChunkShift) == kCursorLpc4);

    const uint32_t priorCnvc = 0x0000ff00u | kCnvcCur0ExpansionMask | kCnvcCur0RomEnMask;
    const uint32_t enabledCnvc = encodeCnvcCursorControl(priorCnvc, true, kCursorModeDefault);
    assert((enabledCnvc & 0x0000ff00u) == 0x0000ff00u);
    assert((enabledCnvc & kCnvcCur0Enable) == kCnvcCur0Enable);
    assert((enabledCnvc & kCnvcCur0ExpansionMask) == 0u);
    assert((enabledCnvc & kCnvcCur0RomEnMask) == 0u);
    assert(((enabledCnvc & kCnvcCur0ModeMask) >> kCnvcCur0ModeShift) == kCursorModeColorUnPreMultAlpha);

    const uint32_t disabledCnvc = encodeCnvcCursorControl(enabledCnvc, false, kCursorModeDefault);
    assert((disabledCnvc & kCnvcCur0Enable) == 0u);
}

// The CNVC color stage must be programmed from this driver's own contract, not from the value the
// firmware/GOP left in CUR0_PIX_INV_MODE (bit 2) and CUR0_PIXEL_ALPHA_MOD_EN (bit 7). The Linux
// amdgpu trace on this exact 780M reads/writes 0x00010084 on 0x041b1 (both bits plus the hardware
// UPDATE_PENDING status) and amdgpu's DPP cursor RMW preserves them; the live macOS sample while
// the gate was on was 0x000000b5. Neither may leave a color-semantics bit behind.
static void testCursorColorSemanticsOwned() {
    assert(kCnvcCur0PixInvMask == 0x00000004u);
    assert(kCnvcCur0PixelAlphaModMask == 0x00000080u);
    assert(kCnvcCur0UpdatePending == 0x00010000u);
    assert(kCurCtlTmz == 0x00001000u);
    assert(kCurCtlXyPositionRotationMirroringBypass == 0x00100000u);

    const uint32_t firmwareCnvc = 0x00010084u;
    assert(firmwareCnvc == (kCnvcCur0PixInvMask | kCnvcCur0PixelAlphaModMask | kCnvcCur0UpdatePending));
    const uint32_t cleaned = encodeCnvcCursorControl(firmwareCnvc, true, kCursorModeDefault);
    assert((cleaned & kCnvcCur0PixInvMask) == 0u);
    assert((cleaned & kCnvcCur0PixelAlphaModMask) == 0u);
    assert((cleaned & kCnvcCur0UpdatePending) == kCnvcCur0UpdatePending);   // status: preserved
    assert(cleaned == (kCnvcCur0UpdatePending | kCnvcCur0Enable |
                       (kCursorModeDefault << kCnvcCur0ModeShift)));
    assert(cleaned == 0x00010031u);

    // Live pre-fix sample: ENABLE=1, PIX_INV=1, MODE=3, ALPHA_MOD=1.
    const uint32_t liveOn = 0x000000b5u;
    const uint32_t liveOnClean = encodeCnvcCursorControl(liveOn, true, kCursorModeDefault);
    assert(liveOnClean == 0x00000031u);
    // Mitigated sample: ENABLE cleared, the inherited bits still there before the fix.
    const uint32_t liveOffClean = encodeCnvcCursorControl(0x000000b4u, false, kCursorModeDefault);
    assert(liveOffClean == 0x00000030u);   // MODE kept, ENABLE and both inherited bits gone

    // Unrelated/reserved bits still survive the RMW.
    const uint32_t reserved = 0x00ff0000u;
    assert((encodeCnvcCursorControl(reserved | 0x000000ffu, true, kCursorModeDefault) & reserved) == reserved);

    // HUBP: Trusted Memory Zone and the position/rotation/mirroring bypass are never ours to inherit.
    const uint32_t dirtyHubp = 0x80000000u | kCurCtlTmz | kCurCtlXyPositionRotationMirroringBypass;
    const uint32_t hubp = encodeCursorControl(
        dirtyHubp, true, kCursorModeDefault, kCursorPitch64, kCursorLpc8);
    assert((hubp & kCurCtlTmz) == 0u);
    assert((hubp & kCurCtlXyPositionRotationMirroringBypass) == 0u);
    assert((hubp & 0x80000000u) == 0x80000000u);
    assert((hubp & kCurCtlReqMode) == kCurCtlReqMode);
}

// The diagnostic statistics are what the live A/B reads back from "PhxFBHwCurDiag": they must cover
// the exact width x height rectangle at the hardware pitch and nothing in the padding.
static void testCursorImageStats() {
    constexpr uint32_t W = 4, H = 3, P = 64;
    std::vector<uint32_t> px(P * H, 0xdeadbeefu);   // padding: opaque-ish garbage, must be ignored
    px[0 * P + 0] = 0x00000000u;   // transparent
    px[0 * P + 1] = 0xffffffffu;   // opaque white (the white-square signature)
    px[0 * P + 2] = 0x00000000u;   // transparent
    px[0 * P + 3] = 0x80ff0000u;   // semi-transparent red
    px[1 * P + 0] = 0xff000000u;   // opaque black
    px[1 * P + 1] = 0xff000000u;
    px[1 * P + 2] = 0xff000000u;
    px[1 * P + 3] = 0xff000000u;
    // Row 2 stays fully transparent (0).
    for (uint32_t col = 0; col < W; ++col) px[2 * P + col] = 0u;

    CursorImageStats s{};
    assert(computeCursorImageStats(px.data(), W, H, P, static_cast<uint32_t>(px.size()), s));
    assert(s.pixels == 12u);
    assert(s.alphaZero == 6u);
    assert(s.alphaOpaque == 5u);
    assert(s.alphaPartial == 1u);
    assert(s.nonZero == 6u);
    assert(s.opaqueWhite == 1u);
    assert(s.first == 0x00000000u);
    assert(s.center == 0xff000000u);
    assert(s.last == 0x00000000u);

    // All transparent: the normal 64x64 padded macOS cursor with an empty arrow area.
    std::vector<uint32_t> clear(64 * 64, 0u);
    assert(computeCursorImageStats(clear.data(), 64, 64, 64, static_cast<uint32_t>(clear.size()), s));
    assert(s.pixels == 4096u && s.alphaZero == 4096u && s.nonZero == 0u && s.opaqueWhite == 0u);

    // All opaque white: what a fully broken color stage would fetch/emit.
    std::vector<uint32_t> white(64 * 64, 0xffffffffu);
    assert(computeCursorImageStats(white.data(), 64, 64, 64, static_cast<uint32_t>(white.size()), s));
    assert(s.alphaOpaque == 4096u && s.opaqueWhite == 4096u && s.nonZero == 4096u);

    // Semi-transparent only.
    std::vector<uint32_t> semi(64 * 32, 0x7f102030u);
    assert(computeCursorImageStats(semi.data(), 32, 32, 64, static_cast<uint32_t>(semi.size()), s));
    assert(s.alphaPartial == 1024u && s.alphaZero == 0u && s.alphaOpaque == 0u);

    // 128-wide HiDPI image at the 128-pixel pitch.
    std::vector<uint32_t> wide(128 * 128, 0xffffffffu);
    assert(computeCursorImageStats(wide.data(), 128, 128, 128, static_cast<uint32_t>(wide.size()), s));
    assert(s.pixels == 16384u && s.alphaOpaque == 16384u);

    // Rejected inputs: no image, empty, oversized, or a pitch that cannot cover the width.
    assert(!computeCursorImageStats(nullptr, W, H, P, 4096u, s));
    assert(!computeCursorImageStats(px.data(), 0, H, P, 4096u, s));
    assert(!computeCursorImageStats(px.data(), W, 0, P, 4096u, s));
    assert(!computeCursorImageStats(px.data(), kMaxCursorDim + 1u, H, 128u, 1u << 20, s));
    assert(!computeCursorImageStats(px.data(), W, kMaxCursorDim + 1u, P, 1u << 20, s));
    assert(!computeCursorImageStats(px.data(), 65u, H, 64u, 4096u, s));
    assert(!computeCursorImageStats(px.data(), W, H, 32u, 4096u, s));
    // A buffer smaller than pitch * height must be refused, not read past.
    assert(!computeCursorImageStats(px.data(), W, H, P, P * H - 1u, s));
}

// Native panel (2560x1600): backing and raster are the same space. DST offset uses the real DCHUB
// reference clock (24 MHz), not the old hardcoded 100 MHz.
static void testNativeCursorMapping() {
    const CursorMapping native{2560, 1600, 2560, 1600, 24000u, 500000u};

    const PositionRegs p = computeCursorPosition(320, 240, true, 64, 64, native);
    assert(p.visible);
    assert(p.positionReg == ((320u << 16) | 240u));
    assert(p.hotSpotReg == 0u);
    assert(p.dstOffsetReg == (320u * 24000u) / 500000u);   // 15
    assert(p.dstOffsetReg == 15u);

    // Top-left origin has no source offset.
    const PositionRegs origin = computeCursorPosition(0, 0, true, 64, 64, native);
    assert(origin.visible && origin.positionReg == 0u && origin.dstOffsetReg == 0u);

    // 12 MHz reference-divided DCHUB halves the offset (hubbub31_get_dchub_ref_freq).
    const CursorMapping native12{2560, 1600, 2560, 1600, 12000u, 500000u};
    const PositionRegs half = computeCursorPosition(320, 240, true, 64, 64, native12);
    assert(half.dstOffsetReg == 7u);   // floor(320 * 12000 / 500000) = 7

    // WindowServer may legally place a 128x128 cursor at the last pixel; it stays visible.
    const PositionRegs corner = computeCursorPosition(2559, 1599, true, 128, 128, native);
    assert(corner.visible);
    assert(corner.positionReg == ((2559u << 16) | 1599u));
    assert(corner.dstOffsetReg == (2559u * 24000u) / 500000u);
}

// 1440x900 @2x on the 2560x1600 panel: WindowServer places the cursor in 2880x1800 backing
// coordinates while the display engine scans 2560x1600 and scales. The old helper used the raster
// for the visibility bound, which hid the cursor over the right/bottom ~11% of the desktop.
static void testHiDpiScaledCursorMapping() {
    const CursorMapping scaled{2880, 1800, 2560, 1600, 24000u, 24000u};

    // Coordinates beyond the raster but inside the backing must remain visible.
    const PositionRegs farRight = computeCursorPosition(2879, 1799, true, 64, 64, scaled);
    assert(farRight.visible);
    assert(farRight.positionReg == ((2879u << 16) | 1799u));
    assert(farRight.hotSpotReg == 0u);

    const PositionRegs pastRaster = computeCursorPosition(2700, 1700, true, 64, 64, scaled);
    assert(pastRaster.visible);
    assert(pastRaster.positionReg == ((2700u << 16) | 1700u));

    // With ref == pixel clock the DST offset is x * rasterWidth / backingWidth (the scaler's
    // h_scale_ratio division in hubp1_cursor_set_position).
    const PositionRegs mid = computeCursorPosition(1800, 900, true, 64, 64, scaled);
    assert(mid.visible);
    assert(mid.dstOffsetReg == 1600u);   // 1800 * 2560 / 2880

    assert(computeCursorPosition(2559, 100, true, 64, 64, scaled).dstOffsetReg ==
           (2559u * 2560u) / 2880u);
    assert(computeCursorPosition(2880, 100, true, 64, 64, scaled).visible == false);
    assert(computeCursorPosition(100, 1800, true, 64, 64, scaled).visible == false);

    // The native mapping of the same backing coordinate differs: without scaling x passes through.
    const CursorMapping native{2880, 1800, 2880, 1800, 24000u, 24000u};
    assert(computeCursorPosition(1800, 900, true, 64, 64, native).dstOffsetReg == 1800u);
    assert(computeCursorPosition(2700, 1700, true, 64, 64, native).visible);
}

static void testEdgeAndNegativeCoordinates() {
    const CursorMapping m{2560, 1600, 2560, 1600, 24000u, 500000u};

    // Negative top-left shifts into the hotspot while position clamps to 0.
    const PositionRegs neg = computeCursorPosition(-12, -5, true, 64, 64, m);
    assert(neg.visible);
    assert(neg.positionReg == 0u);
    assert(neg.hotSpotReg == ((12u << 16) | 5u));
    assert(neg.dstOffsetReg == 0u);

    // One pixel before fully offscreen uses the maximum in-range hotspot.
    const PositionRegs almost = computeCursorPosition(-63, -63, true, 64, 64, m);
    assert(almost.visible);
    assert(almost.hotSpotReg == ((63u << 16) | 63u));

    // Partial offscreen at right/bottom edge stays visible.
    const PositionRegs edge = computeCursorPosition(2559, 1599, true, 64, 64, m);
    assert(edge.visible);
    assert(edge.positionReg == ((2559u << 16) | 1599u));
    assert(edge.hotSpotReg == 0u);

    // Completely offscreen left/top/right/bottom or hidden -> not visible.
    assert(!computeCursorPosition(-64, 100, true, 64, 64, m).visible);
    assert(!computeCursorPosition(100, -64, true, 64, 64, m).visible);
    assert(!computeCursorPosition(-100, -100, true, 64, 64, m).visible);
    assert(!computeCursorPosition(2560, 100, true, 64, 64, m).visible);
    assert(!computeCursorPosition(100, 1600, true, 64, 64, m).visible);
    assert(!computeCursorPosition(2560, 1600, true, 64, 64, m).visible);
    assert(!computeCursorPosition(100, 100, false, 64, 64, m).visible);

    // Invalid sizes and mappings never program a cursor.
    assert(!computeCursorPosition(100, 100, true, 0, 64, m).visible);
    assert(!computeCursorPosition(100, 100, true, 64, 0, m).visible);
    assert(!computeCursorPosition(100, 100, true, kMaxCursorDim + 1u, 64, m).visible);
    assert(!computeCursorPosition(100, 100, true, 64, kMaxCursorDim + 1u, m).visible);
    const CursorMapping empty{};
    assert(!computeCursorPosition(100, 100, true, 64, 64, empty).visible);
    assert(!computeCursorPosition(100, 100, true, 64, 64, CursorMapping{2560, 1600, 0, 1600, 24000u, 500000u}).visible);
    assert(!computeCursorPosition(100, 100, true, 64, 64, CursorMapping{0, 1600, 2560, 1600, 24000u, 500000u}).visible);

    // dst_x_offset clamps at 0x1fff.
    const CursorMapping huge{2560, 1600, 2560, 1600, 1000000u, 1000u};
    const PositionRegs clamped = computeCursorPosition(2500, 10, true, 32, 32, huge);
    assert(clamped.visible && clamped.dstOffsetReg == kCursorDstOffsetMax);

    // Unknown pixel clock: position/hotspot still valid, no DST offset (0).
    const CursorMapping noClock{2560, 1600, 2560, 1600, 24000u, 0u};
    const PositionRegs noOffset = computeCursorPosition(320, 240, true, 64, 64, noClock);
    assert(noOffset.visible && noOffset.dstOffsetReg == 0u);
}

static void testEligibilityAndToggleStateMachine() {
    CursorEligibility ok{true, true, true, true, true, false, false};
    assert(cursorEligible(ok));
    assert(cursorUpdateAction(ok) == CursorAction::kProgram);
    assert(cursorToggleAction(true, ok) == CursorAction::kProgram);
    assert(cursorToggleAction(false, ok) == CursorAction::kDisable);

    // Any single missing precondition disables the hardware on an image/state update.
    CursorEligibility e = ok;
    e.gate = false;       assert(!cursorEligible(e) && cursorUpdateAction(e) == CursorAction::kDisable);
    e = ok; e.bufReady = false;
                          assert(!cursorEligible(e) && cursorUpdateAction(e) == CursorAction::kDisable);
    e = ok; e.hasImage = false;
                          assert(!cursorEligible(e) && cursorUpdateAction(e) == CursorAction::kDisable);
    e = ok; e.armed = false;
                          assert(!cursorEligible(e) && cursorUpdateAction(e) == CursorAction::kDisable);
    e = ok; e.frontSlotOk = false;
                          assert(!cursorEligible(e) && cursorUpdateAction(e) == CursorAction::kDisable);
    e = ok; e.tripped = true;
                          assert(!cursorEligible(e) && cursorUpdateAction(e) == CursorAction::kDisable);
    e = ok; e.stopping = true;
                          assert(!cursorEligible(e) && cursorUpdateAction(e) == CursorAction::kDisable);

    // Enabling never programs an ineligible image; it leaves the cache for the next update.
    // Disabling is unconditional so a ghost cursor can never survive.
    for (CursorEligibility x : {CursorEligibility{false, true, true, true, true, false, false},
                                CursorEligibility{true, false, true, true, true, false, false},
                                CursorEligibility{true, true, false, true, true, false, false},
                                CursorEligibility{true, true, true, false, true, false, false},
                                CursorEligibility{true, true, true, true, false, false, false},
                                CursorEligibility{true, true, true, true, true, true, false},
                                CursorEligibility{true, true, true, true, true, false, true}}) {
        assert(cursorToggleAction(true, x) == CursorAction::kNone);
        assert(cursorToggleAction(false, x) == CursorAction::kDisable);
    }
    assert(cursorTransitionDisables(true));
    assert(!cursorTransitionDisables(false));
}

// 0 -> 1 -> 0 runtime toggle: the image and position cache must survive the off period, so enabling
// reprograms immediately (kProgram) instead of waiting for WindowServer to resend, and disabling
// always clears the enable bits (kDisable) so no ghost frame is left on screen.
static void testRuntimeToggleRetainsImage() {
    CursorEligibility e{true, true, true, true, true, false, false};
    assert(cursorToggleAction(true, e) == CursorAction::kProgram);

    // Gate off: hardware disabled, image retained (hasImage stays true in the kext).
    assert(cursorToggleAction(false, e) == CursorAction::kDisable);
    e.gate = false;
    assert(cursorUpdateAction(e) == CursorAction::kDisable);

    // Gate back on with the retained image and a live zero-copy front slot.
    e.gate = true;
    assert(cursorUpdateAction(e) == CursorAction::kProgram);
    assert(cursorToggleAction(true, e) == CursorAction::kProgram);

    // Mode switch / DPMS off: visibility is cleared, cache kept. Re-enabling still programs; the
    // cursor stays hidden because computeCursorPosition takes `visible`, not the stale position.
    const CursorMapping m{2560, 1600, 2560, 1600, 24000u, 500000u};
    assert(!computeCursorPosition(320, 240, false, 64, 64, m).visible);
    assert(e.hasImage && cursorToggleAction(true, e) == CursorAction::kProgram);
}

static void testRepackCursorImage32() {
    {
        const uint32_t width = 36u, height = 20u, pitch = 64u;
        std::vector<uint32_t> src(width * height);
        for (uint32_t row = 0; row < height; ++row)
            for (uint32_t col = 0; col < width; ++col)
                src[row * width + col] = 0xff000000u | (row << 8) | col;

        std::vector<uint32_t> dst(kCursorSlotBytes / sizeof(uint32_t), 0xdeadbeefu);
        assert(repackCursorImage32(src.data(), width, height, dst.data(), pitch, static_cast<uint32_t>(dst.size())));
        for (uint32_t row = 0; row < height; ++row) {
            for (uint32_t col = 0; col < width; ++col)
                assert(dst[row * pitch + col] == src[row * width + col]);
            for (uint32_t col = width; col < pitch; ++col)
                assert(dst[row * pitch + col] == 0u);
        }
        // Rows after `height` are untouched.
        for (uint32_t i = height * pitch; i < 1000u; ++i) assert(dst[i] == 0xdeadbeefu);
    }

    // Full 128x128 image exactly fills the slot, bit for bit.
    {
        std::vector<uint32_t> src(kMaxCursorDim * kMaxCursorDim);
        for (uint32_t i = 0; i < src.size(); ++i) src[i] = 0x01020304u * (i + 1u);
        std::vector<uint32_t> dst(kCursorSlotBytes / sizeof(uint32_t), 0u);
        assert(repackCursorImage32(src.data(), kMaxCursorDim, kMaxCursorDim, dst.data(),
                                   kMaxCursorDim, static_cast<uint32_t>(dst.size())));
        for (uint32_t i = 0; i < src.size(); ++i) assert(dst[i] == src[i]);
    }

    // 64-wide image at the 128 pitch: every other 64-pixel run is zero padding.
    {
        const uint32_t width = 64u, height = 4u, pitch = 128u;
        std::vector<uint32_t> src(width * height, 0xaabbccddu);
        std::vector<uint32_t> dst(kCursorSlotBytes / sizeof(uint32_t), 0x11111111u);
        assert(repackCursorImage32(src.data(), width, height, dst.data(), pitch, static_cast<uint32_t>(dst.size())));
        for (uint32_t row = 0; row < height; ++row) {
            for (uint32_t col = 0; col < width; ++col) assert(dst[row * pitch + col] == 0xaabbccddu);
            for (uint32_t col = width; col < pitch; ++col) assert(dst[row * pitch + col] == 0u);
        }
    }

    // Capacity is measured in pixels, not bytes: exact fit succeeds, one pixel short fails.
    {
        const uint32_t width = 64u, height = 64u, pitch = 64u;
        std::vector<uint32_t> src(width * height, 0xffffffffu);
        std::vector<uint32_t> dst(width * height, 0u);
        assert(repackCursorImage32(src.data(), width, height, dst.data(), pitch, width * height));
        assert(!repackCursorImage32(src.data(), width, height, dst.data(), pitch, width * height - 1u));
    }

    std::vector<uint32_t> dst(kCursorSlotBytes / sizeof(uint32_t), 0u);
    std::vector<uint32_t> src(64u * 64u, 0u);
    assert(!repackCursorImage32(nullptr, 64, 64, dst.data(), 64, static_cast<uint32_t>(dst.size())));
    assert(!repackCursorImage32(src.data(), 64, 64, nullptr, 64, static_cast<uint32_t>(dst.size())));
    assert(!repackCursorImage32(src.data(), 0, 64, dst.data(), 64, static_cast<uint32_t>(dst.size())));
    assert(!repackCursorImage32(src.data(), 64, 0, dst.data(), 64, static_cast<uint32_t>(dst.size())));
    assert(!repackCursorImage32(src.data(), kMaxCursorDim + 1u, 1, dst.data(), 128, static_cast<uint32_t>(dst.size())));
    assert(!repackCursorImage32(src.data(), 65, 64, dst.data(), 64, static_cast<uint32_t>(dst.size())));
    assert(!repackCursorImage32(src.data(), 33, 64, dst.data(), 32, static_cast<uint32_t>(dst.size())));
    assert(!repackCursorImage32(src.data(), 33, 64, dst.data(), 96, static_cast<uint32_t>(dst.size())));
    assert(!repackCursorImage32(src.data(), 33, 64, dst.data(), 256, static_cast<uint32_t>(dst.size())));
}

// The scaled HiDPI path owns scanout while the native zero-copy path is explicitly homed
// (fZcArmed == false). Eligibility must accept that as a second, equal frame path: the cursor
// BO PTEs travel with every scaled slot table and are fetched through the live HUBP VMID.
// Everything else (gate off, no image/BO, fault, teardown, DPMS off) still fails closed.
static void testScaledEligibilityAndFramePath() {
    using FP = CursorFramePath;
    assert(cursorFramePath(false, false, false) == FP::kNone);
    assert(cursorFramePath(false, true, false) == FP::kNone);
    assert(cursorFramePath(true, true, false) == FP::kNative);
    assert(cursorFramePath(true, false, false) == FP::kNone);   // armed but no slot: fail closed
    assert(cursorFramePath(false, false, true) == FP::kScaled);
    assert(cursorFramePath(false, true, true) == FP::kScaled);
    assert(cursorFramePath(true, true, true) == FP::kNative);   // native wins when fully valid

    // Native-shaped literal (7 fields) is still a native, powered cursor.
    CursorEligibility native{true, true, true, true, true, false, false};
    assert(native.scaledActive == false && native.powered == true);
    assert(cursorEligible(native));
    assert(cursorToggleAction(true, native) == CursorAction::kProgram);

    // Scaled mode: armed/frontSlotOk are false exactly as the live Stage 2 failure showed.
    CursorEligibility scaled{true, true, true, false, false, false, false};
    scaled.scaledActive = true;
    assert(cursorEligible(scaled));
    assert(cursorUpdateAction(scaled) == CursorAction::kProgram);
    assert(cursorToggleAction(true, scaled) == CursorAction::kProgram);
    assert(cursorFramePath(scaled.armed, scaled.frontSlotOk, scaled.scaledActive) == FP::kScaled);

    // Scaled active does not rescue any other precondition.
    struct Case { bool gate, buf, image, tripped, stopping, powered; };
    for (Case c : {Case{false, true, true, false, false, true},
                   Case{true, false, true, false, false, true},
                   Case{true, true, false, false, false, true},
                   Case{true, true, true, true, false, true},
                   Case{true, true, true, false, true, true},
                   Case{true, true, true, false, false, false}}) {
        CursorEligibility e{};
        e.gate = c.gate; e.bufReady = c.buf; e.hasImage = c.image;
        e.tripped = c.tripped; e.stopping = c.stopping; e.powered = c.powered;
        e.armed = false; e.frontSlotOk = false; e.scaledActive = true;
        assert(!cursorEligible(e));
        assert(cursorUpdateAction(e) == CursorAction::kDisable);
        assert(cursorToggleAction(true, e) == CursorAction::kNone);
    }

    // Neither frame path owns scanout: not eligible even with a cached image.
    CursorEligibility idle{true, true, true, false, false, false, false};
    assert(!cursorEligible(idle));
    assert(cursorUpdateAction(idle) == CursorAction::kDisable);

    // Native armed but the front slot is stale: scaledActive must not be required to be false,
    // but an invalid native path alone is not enough.
    CursorEligibility staleNative{true, true, true, true, false, false, false};
    assert(!cursorEligible(staleNative));
    staleNative.scaledActive = true;   // the scaled session is the live owner
    assert(cursorEligible(staleNative));
}

// The cursor BO occupies the top 32 entries of every scanout slot's 8192-entry flat table. The
// plane fill must not overlap it, and HUBP's VM context must span the whole table or the fetch
// at cursorVaForSlot() lands outside the translated range.
static void testScaledCursorPtePlacement() {
    // 2880x1800x4 = 5063 pages of plane in front of the cursor range.
    assert(cursorPteRangeValid(5063u, kCursorPageStart, kCursorTotalPages));
    assert(cursorPteRangeValid(phx::dcnzc::kMaxScanoutPages, kCursorPageStart, kCursorTotalPages));
    assert(!cursorPteRangeValid(0u, kCursorPageStart, kCursorTotalPages));
    assert(!cursorPteRangeValid(5063u, 0u, kCursorTotalPages));               // overlaps the plane
    assert(!cursorPteRangeValid(5063u, 5062u, kCursorTotalPages));            // one page too low
    assert(!cursorPteRangeValid(5063u, kCursorPageStart, 0u));                // nothing to map
    assert(!cursorPteRangeValid(5063u, kCursorPageStart, kCursorTotalPages + 1u));
    assert(!cursorPteRangeValid(5063u, kCursorPageStart + 1u, kCursorTotalPages));
    assert(!cursorPteRangeValid(phx::dcnzc::kMaxScanoutPages + 1u, kCursorPageStart, kCursorTotalPages));

    // Context range: kMaxPages when the BO is resident, otherwise only the plane.
    assert(cursorContextPages(true, 5063u) == phx::dcnzc::kMaxPages);
    assert(cursorContextPages(false, 5063u) == 5063u);
    assert(cursorContextPages(true, phx::dcnzc::kMaxScanoutPages) == phx::dcnzc::kMaxPages);

    // The cursor VA of every slot is exactly inside the extended context range.
    for (uint32_t slot = 0; slot < phx::dcnzc::kSlotCount; ++slot) {
        const uint64_t base = phx::dcnzc::slotVa(slot);
        for (uint32_t buf = 0; buf < kCursorBufferCount; ++buf) {
            const uint64_t va = cursorVaForSlot(slot, buf);
            assert(va >= base && va + kCursorSlotBytes <= base + phx::dcnzc::kPageBytes * phx::dcnzc::kMaxPages);
        }
    }
}

// A mode switch and a DPMS power-down must both fail closed; the cached image survives so the
// next eligible update (new scaled frame / wake) restores the cursor without a resend.
static void testScaledModeAndPowerTransitions() {
    CursorEligibility e{true, true, true, false, false, false, false};
    e.scaledActive = true;
    assert(cursorEligible(e));

    // DPMS off: powered false, visibility cleared, hardware disabled, image kept.
    e.powered = false;
    assert(!cursorEligible(e));
    assert(cursorUpdateAction(e) == CursorAction::kDisable);
    const CursorMapping scaled{2880, 1800, 2560, 1600, 24000u, 24000u};
    assert(!computeCursorPosition(1800, 900, false, 64, 64, scaled).visible);

    // Wake: powered true, same cached image and the still-bound scaled session -> program again.
    e.powered = true;
    assert(cursorUpdateAction(e) == CursorAction::kProgram);

    // Mode switch: curModeChangedLocked clears visibility and disables; the scaled session is
    // not armed yet, so the cursor stays off until the first frame latches.
    e.scaledActive = false;
    assert(!cursorEligible(e));
    assert(cursorTransitionDisables(true));
    assert(!cursorTransitionDisables(false));

    // The first scaled frame latches: the session hook installed the cursor BO PTEs and the
    // cursor can be restored at the new backing->raster mapping.
    e.scaledActive = true;
    assert(cursorEligible(e));
    const CursorMapping switched{2880, 1800, 2560, 1600, 24000u, 24000u};
    const PositionRegs pos = computeCursorPosition(1800, 900, true, 64, 64, switched);
    assert(pos.visible && pos.dstOffsetReg == 1600u);
}

int main() {
    testRegisterOffsetsAndLayout();
    testPitchAndLinesPerChunk();
    testRegisterEncodings();
    testCursorColorSemanticsOwned();
    testCursorImageStats();
    testNativeCursorMapping();
    testHiDpiScaledCursorMapping();
    testEdgeAndNegativeCoordinates();
    testEligibilityAndToggleStateMachine();
    testRuntimeToggleRetainsImage();
    testScaledEligibilityAndFramePath();
    testScaledCursorPtePlacement();
    testScaledModeAndPowerTransitions();
    testRepackCursorImage32();
    return 0;
}
