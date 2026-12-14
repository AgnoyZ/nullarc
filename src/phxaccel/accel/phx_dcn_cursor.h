#pragma once

#include <stdint.h>
#include "phx_dcn_zerocopy.h"

namespace phx::dcncur {

inline constexpr uint32_t kDcnSeg2Base = phx::dcnzc::kDcnSeg2Base;

// HUBP0 / HUBPREQ0 cursor registers (DCN 3.1.4 DMU segment 2, dword offsets)
inline constexpr uint32_t kRegCursorSettings = kDcnSeg2Base + 0x065cu;    // 0x03b1c
inline constexpr uint32_t kRegCursorControl = kDcnSeg2Base + 0x0678u;     // 0x03b38
inline constexpr uint32_t kRegCursorSurfAddrLo = kDcnSeg2Base + 0x0679u;  // 0x03b39
inline constexpr uint32_t kRegCursorSurfAddrHi = kDcnSeg2Base + 0x067au;  // 0x03b3a
inline constexpr uint32_t kRegCursorSize = kDcnSeg2Base + 0x067bu;        // 0x03b3b
inline constexpr uint32_t kRegCursorPosition = kDcnSeg2Base + 0x067cu;    // 0x03b3c
inline constexpr uint32_t kRegCursorHotSpot = kDcnSeg2Base + 0x067du;     // 0x03b3d
inline constexpr uint32_t kRegCursorDstOffset = kDcnSeg2Base + 0x067fu;   // 0x03b3f
inline constexpr uint32_t kRegCursorMemPwrCtrl = kDcnSeg2Base + 0x0680u;  // 0x03b40

// DPP0 / CNVC0 cursor registers (DCN 3.1.4 DMU segment 2, dword offsets)
inline constexpr uint32_t kRegCnvcCur0Control = kDcnSeg2Base + 0x0cf1u;   // 0x041b1

// CURSOR0_0_CURSOR_CONTROL fields
inline constexpr uint32_t kCurCtlEnable = 1u << 0;
inline constexpr uint32_t kCurCtlReqMode = 1u << 2;
inline constexpr uint32_t kCurCtlMagnify2x = 1u << 4;
inline constexpr uint32_t kCurCtlModeShift = 8u;
inline constexpr uint32_t kCurCtlModeMask = 0x7u << kCurCtlModeShift;
inline constexpr uint32_t kCurCtlPitchShift = 16u;
inline constexpr uint32_t kCurCtlPitchMask = 0x3u << kCurCtlPitchShift;
inline constexpr uint32_t kCurCtlLinesPerChunkShift = 24u;
inline constexpr uint32_t kCurCtlLinesPerChunkMask = 0x1fu << kCurCtlLinesPerChunkShift;
// Trusted Memory Zone and the position/rotation/mirroring bypass are not part of any cursor format
// this driver produces: the cursor BO is ordinary write-back system memory, and IOFramebuffer always
// hands over an axis-aligned top-left pixel rectangle. Both bits must be owned and cleared instead
// of inheriting a boot/firmware value (a set TMZ makes the fetch read the BO as protected memory).
inline constexpr uint32_t kCurCtlTmz = 1u << 12;
inline constexpr uint32_t kCurCtlXyPositionRotationMirroringBypass = 1u << 20;

// CNVC_CUR0_CURSOR0_CONTROL fields (dcn_3_1_4_sh_mask.h:21237-21250)
inline constexpr uint32_t kCnvcCur0Enable = 1u << 0;
inline constexpr uint32_t kCnvcCur0ExpansionMask = 1u << 1;
inline constexpr uint32_t kCnvcCur0PixInvMask = 1u << 2;         // CUR0_PIX_INV_MODE
inline constexpr uint32_t kCnvcCur0RomEnMask = 1u << 3;
inline constexpr uint32_t kCnvcCur0ModeShift = 4u;
inline constexpr uint32_t kCnvcCur0ModeMask = 0x7u << kCnvcCur0ModeShift;
inline constexpr uint32_t kCnvcCur0PixelAlphaModMask = 1u << 7;  // CUR0_PIXEL_ALPHA_MOD_EN
inline constexpr uint32_t kCnvcCur0UpdatePending = 1u << 16;     // status; left to the hardware

// HUBPREQ0_CURSOR_SETTINGS fields
inline constexpr uint32_t kCurSettingsChunkHdlAdjust = 3u << 8;

// CURSOR0_0_CURSOR_MEM_PWR_CTRL fields
inline constexpr uint32_t kCurMemPwrForceMask = 0x3u;
inline constexpr uint32_t kCurMemPwrDis = 1u << 2;

// DCN cursor color modes (dc_cursor_color_format)
inline constexpr uint32_t kCursorModeMono = 0u;
inline constexpr uint32_t kCursorModeColor1BitAnd = 1u;
inline constexpr uint32_t kCursorModeColorPreMultAlpha = 2u;
inline constexpr uint32_t kCursorModeColorUnPreMultAlpha = 3u;
// IOFramebuffer::convertCursorImage() unpremultiplies the compositor's premultiplied 32bpp cursor
// (IOGraphics' convertCursorImage divides red/green/blue by alpha before it fills hardwareCursorData).
// The pixels handed to the DCN fetch are therefore UNPREMULTIPLIED, so the cursor's color mode must be
// UN_PRE_MULT: PRE_MULT would multiply by alpha a second time and darken antialiased edges.
inline constexpr uint32_t kCursorModeDefault = kCursorModeColorUnPreMultAlpha;

// DCN cursor pitch codes (enum cursor_pitch)
inline constexpr uint32_t kCursorPitch64 = 0u;
inline constexpr uint32_t kCursorPitch128 = 1u;
inline constexpr uint32_t kCursorPitch256 = 2u;

// DCN cursor lines per chunk codes (enum cursor_lines_per_chunk)
inline constexpr uint32_t kCursorLpc1 = 0u;
inline constexpr uint32_t kCursorLpc2 = 1u;
inline constexpr uint32_t kCursorLpc4 = 2u;
inline constexpr uint32_t kCursorLpc8 = 3u;
inline constexpr uint32_t kCursorLpc16 = 4u;

// Double-buffered 128x128 32bpp cursor surface mapped in the top 32 PTEs of each zero-copy VMID slot.
inline constexpr uint32_t kMaxCursorDim = 128u;
inline constexpr uint32_t kCursorBufferCount = 2u;
inline constexpr uint32_t kCursorSlotBytes = kMaxCursorDim * kMaxCursorDim * 4u; // 64 KiB
inline constexpr uint32_t kCursorSlotPages = kCursorSlotBytes / static_cast<uint32_t>(phx::dcnzc::kPageBytes); // 16
inline constexpr uint32_t kCursorTotalPages = kCursorSlotPages * kCursorBufferCount; // 32
inline constexpr uint64_t kCursorTotalBytes = static_cast<uint64_t>(kCursorTotalPages) * phx::dcnzc::kPageBytes; // 128 KiB
inline constexpr uint32_t kCursorPageStart = phx::dcnzc::kMaxPages - kCursorTotalPages; // 8160
inline constexpr uint64_t kCursorVaOffset = static_cast<uint64_t>(kCursorPageStart) * phx::dcnzc::kPageBytes;

static_assert(kCursorPageStart == 8160u, "cursor pages occupy top 32 PTEs of the 8192-PTE flat table");
static_assert(kCursorPageStart + kCursorTotalPages == phx::dcnzc::kMaxPages, "cursor range matches kMaxPages");

inline constexpr uint64_t cursorVaForSlot(uint32_t zcSlotIndex, uint32_t bufferIndex) {
    return phx::dcnzc::slotVa(zcSlotIndex) + kCursorVaOffset +
        static_cast<uint64_t>(bufferIndex % kCursorBufferCount) * kCursorSlotBytes;
}

// A scanout slot's flat page table has kMaxPages entries. The plane fills [0, scanoutPages) and
// the cursor BO lives at the top [kCursorPageStart, kMaxPages). The plane fill zeroes every entry
// above the plane, so the two ranges must not overlap or the cursor would silently disappear.
inline constexpr bool cursorPteRangeValid(uint32_t scanoutPages, uint32_t reservedStart,
                                          uint32_t reservedCount) {
    if (!scanoutPages || scanoutPages > phx::dcnzc::kMaxScanoutPages) return false;
    if (!reservedCount || reservedCount > phx::dcnzc::kMaxPages) return false;
    if (reservedStart < scanoutPages) return false;
    return static_cast<uint64_t>(reservedStart) + reservedCount <= phx::dcnzc::kMaxPages;
}

// HUBP's VM context covers [slotVa, slotVa + pages * kPageBytes). A cursor BO mapped at the top
// of the table is only reachable when the context spans the whole flat table; otherwise the
// fetch at cursorVaForSlot() would be outside the translated range (and fault). The native path
// already does this (contextPages = kMaxPages once the cursor BO is resident).
inline constexpr uint32_t cursorContextPages(bool cursorResident, uint32_t scanoutPages) {
    return cursorResident ? phx::dcnzc::kMaxPages : scanoutPages;
}

inline constexpr bool selectCursorPitch(uint32_t width, uint32_t &pitchPixelsOut, uint32_t &hwPitchOut) {
    if (width == 0 || width > kMaxCursorDim) return false;
    if (width <= 64u) {
        pitchPixelsOut = 64u;
        hwPitchOut = kCursorPitch64;
        return true;
    }
    pitchPixelsOut = 128u;
    hwPitchOut = kCursorPitch128;
    return true;
}

inline constexpr bool selectLinesPerChunk32bpp(uint32_t width, uint32_t &lpcOut) {
    if (width == 0 || width > 256u) return false;
    if (width <= 32u) { lpcOut = kCursorLpc16; return true; }
    if (width <= 64u) { lpcOut = kCursorLpc8; return true; }
    if (width <= 128u) { lpcOut = kCursorLpc4; return true; }
    lpcOut = kCursorLpc2;
    return true;
}

inline constexpr uint32_t encodeCursorSize(uint32_t width, uint32_t height) {
    return ((width & 0x1ffu) << 16) | (height & 0x1ffu);
}

inline constexpr uint32_t encodeCursorControl(uint32_t prior, bool enable, uint32_t mode,
                                              uint32_t hwPitch, uint32_t lpc) {
    constexpr uint32_t kClearMask = kCurCtlEnable | kCurCtlReqMode | kCurCtlMagnify2x |
        kCurCtlTmz | kCurCtlXyPositionRotationMirroringBypass |
        kCurCtlModeMask | kCurCtlPitchMask | kCurCtlLinesPerChunkMask;
    uint32_t value = (prior & ~kClearMask) | kCurCtlReqMode;
    if (enable) value |= kCurCtlEnable;
    value |= (mode & 0x7u) << kCurCtlModeShift;
    value |= (hwPitch & 0x3u) << kCurCtlPitchShift;
    value |= (lpc & 0x1fu) << kCurCtlLinesPerChunkShift;
    return value;
}

// The CNVC cursor block is the color stage of the cursor: it must be programmed from the driver's
// own format contract, never from whatever the firmware/GOP left behind. The inherited value on
// this ASIC has CUR0_PIX_INV_MODE (bit 2) and CUR0_PIXEL_ALPHA_MOD_EN (bit 7) set -- the Linux
// amdgpu trace of this exact machine reads/writes 0x00010084 on 0x041b1 -- and amdgpu's DPP cursor
// code only read-modify-writes MODE/EXPANSION_MODE/ROM_EN, so it preserves both bits. This driver
// feeds convertCursorImage()'s unpremultiplied ARGB (transparent padding 0x00000000) and owns the
// whole color path, so it clears both bits and every mode/enable bit it writes. Bit 16
// (CUR0_UPDATE_PENDING) is a hardware status bit and is deliberately preserved by the RMW.
inline constexpr uint32_t encodeCnvcCursorControl(uint32_t prior, bool enable, uint32_t mode) {
    constexpr uint32_t kClearMask = kCnvcCur0Enable | kCnvcCur0ExpansionMask |
        kCnvcCur0PixInvMask | kCnvcCur0RomEnMask | kCnvcCur0ModeMask |
        kCnvcCur0PixelAlphaModMask;
    uint32_t value = prior & ~kClearMask;
    if (enable) value |= kCnvcCur0Enable;
    value |= (mode & 0x7u) << kCnvcCur0ModeShift;
    return value;
}

struct PositionRegs {
    bool visible;
    uint32_t positionReg;
    uint32_t hotSpotReg;
    uint32_t dstOffsetReg;
};

// Register field limits (dcn_3_1_4_sh_mask.h): CURSOR_X/Y_POSITION are 14 bits, the hotspot is
// 8 bits, and CURSOR_DST_X_OFFSET is 13 bits.
inline constexpr uint32_t kCursorPositionMax = 0x3fffu;
inline constexpr uint32_t kCursorHotSpotMax = 0xffu;
inline constexpr uint32_t kCursorDstOffsetMax = 0x1fffu;

// The coordinate spaces of one cursor update. Three sizes must not be conflated (see
// phx_hidpi_modes.h): WindowServer renders and places the cursor in desktop *backing* pixels, while
// the display engine scans the fixed *raster* timing and scales the backing onto it.
//
//  backingWidth/Height  coordinate space of IOFramebuffer::setCursorState's top-left x/y
//  rasterWidth/Height   DCN output size: what CURSOR0_POSITION's visibility window is measured against
//  refClkKhz            DCHUB reference clock (24 MHz or 12 MHz on DCN 3.1.4)
//  pixelClkKhz          stream pixel clock (0 = unknown: no scaled DST offset can be computed)
struct CursorMapping {
    uint32_t backingWidth = 0, backingHeight = 0;
    uint32_t rasterWidth = 0, rasterHeight = 0;
    uint32_t refClkKhz = 0, pixelClkKhz = 0;
};

// Compute CURSOR0_POSITION, CURSOR0_HOT_SPOT and CURSOR0_DST_OFFSET from IOFramebuffer's top-left
// (x, y). IOFramebuffer::setCursorState(x, y, visible) already subtracts the cursor hotspot, so
// (x, y) is the signed top-left corner of the cursor bitmap.
//
// Unlike the first version of this helper, visibility and clamping use the mode's *backing* size,
// not the raster: in a scaled HiDPI mode (e.g. 1440x900 @2x -> 2880x1800 backing on the 2560x1600
// panel) WindowServer legally places the cursor at x up to 2879, which the old raster bound would
// have hidden for the rightmost/bottom ~11 % of the desktop.
//
// CURSOR0_DST_OFFSET follows Linux' hubp1_cursor_set_position (v6.17): the source-pixel offset is
// converted to DCHUB reference-clock cycles with ref_clk/pixel_clk and then divided by the scaler's
// h_scale_ratio (backingWidth/rasterWidth), i.e. multiplied by rasterWidth/backingWidth. The old
// code passed a hardcoded 100 MHz reference and skipped the ratio, so scaled modes got a wrong
// offset.
inline constexpr PositionRegs computeCursorPosition(int32_t topLeftX, int32_t topLeftY, bool visible,
                                                    uint32_t cursorWidth, uint32_t cursorHeight,
                                                    const CursorMapping &m) {
    PositionRegs out{false, 0u, 0u, 0u};
    if (!visible || !cursorWidth || !cursorHeight ||
        !m.backingWidth || !m.backingHeight || !m.rasterWidth || !m.rasterHeight) return out;
    if (cursorWidth > kMaxCursorDim || cursorHeight > kMaxCursorDim) return out;
    if (topLeftX >= static_cast<int32_t>(m.backingWidth) ||
        topLeftY >= static_cast<int32_t>(m.backingHeight)) return out;
    if (topLeftX + static_cast<int32_t>(cursorWidth) <= 0 ||
        topLeftY + static_cast<int32_t>(cursorHeight) <= 0) return out;

    uint32_t posX = 0u;
    uint32_t posY = 0u;
    uint32_t hotX = 0u;
    uint32_t hotY = 0u;
    if (topLeftX < 0) {
        const uint32_t negX = static_cast<uint32_t>(-topLeftX);
        hotX = negX < cursorWidth ? negX : (cursorWidth - 1u);
    } else {
        posX = static_cast<uint32_t>(topLeftX);
    }
    if (topLeftY < 0) {
        const uint32_t negY = static_cast<uint32_t>(-topLeftY);
        hotY = negY < cursorHeight ? negY : (cursorHeight - 1u);
    } else {
        posY = static_cast<uint32_t>(topLeftY);
    }

    uint32_t dstXOffset = 0u;
    if (posX > 0u && m.refClkKhz > 0u && m.pixelClkKhz > 0u) {
        // Reference-clock cycles for the source-pixel offset, then / h_scale_ratio, where the
        // scaler ratio is backingWidth/rasterWidth.
        uint64_t scaled = (static_cast<uint64_t>(posX) * m.refClkKhz) / m.pixelClkKhz;
        if (m.backingWidth != m.rasterWidth)
            scaled = (scaled * m.rasterWidth) / m.backingWidth;
        dstXOffset = scaled > kCursorDstOffsetMax ? kCursorDstOffsetMax : static_cast<uint32_t>(scaled);
    }

    out.visible = true;
    out.positionReg = ((posX & kCursorPositionMax) << 16) | (posY & kCursorPositionMax);
    out.hotSpotReg = ((hotX & kCursorHotSpotMax) << 16) | (hotY & kCursorHotSpotMax);
    out.dstOffsetReg = dstXOffset & kCursorDstOffsetMax;
    return out;
}

// ---------------------------------------------------------------------------------------------
// Cursor eligibility and transition policy.
//
// These are the decisions the kext's I/O paths share. Keeping them here (pure, constexpr) means the
// image/state updates, the zero-copy latch hook, the runtime gate toggle and the DPMS/mode-switch
// teardowns cannot drift apart, and the host tests can exercise every transition without MMIO.

// Which display path currently owns HUBP's scanout (and therefore which slot's VA the cursor BO
// must be fetched through). The two paths are mutually exclusive: #29's scaled session performs
// the native HOME before its first frame (fZcArmed = false), and end() restores the firmware
// surface before native zero-copy can re-arm.
enum class CursorFramePath : uint8_t {
    kNone,
    kNative,   // #30 native zero-copy owns a VMID slot named by fZcFrontSlot
    kScaled,   // #29 scaled HiDPI session owns the slot in fScanout.snapshot()
};

// Native wins only when both its arming bit AND a valid front slot agree. An armed #30 with no
// usable front slot is fail-closed: there is no slot VA to point the cursor at. The scaled path
// is accepted only when the caller has independently verified the bound session, the live slot,
// the cursor BO PTEs in that slot's table and a powered display (see scaledCursorActive()).
inline constexpr CursorFramePath cursorFramePath(bool armed, bool frontSlotOk, bool scaledActive) {
    if (armed && frontSlotOk) return CursorFramePath::kNative;
    if (scaledActive) return CursorFramePath::kScaled;
    return CursorFramePath::kNone;
}

struct CursorEligibility {
    bool gate;         // debug.phxfb_hwcursor
    bool bufReady;     // the cursor BO and its PTEs are resident
    bool hasImage;     // a converted image is cached in the cursor BO
    bool armed;        // DCN owns native scanout through a zero-copy VMID slot
    bool frontSlotOk;  // fZcFrontSlot names one of those slots
    bool tripped;      // a prior MMIO error latched the cursor off
    bool stopping;
    // #29's scaled HiDPI session owns scanout (native HOME already taken), the session is bound
    // to a scaled mode and the cursor BO PTEs travel with its active slot's page table. Defaults
    // false so the native-only struct literals keep their meaning.
    bool scaledActive = false;
    // Display is on (DPMS). A slept panel must never program a cursor; the cached image is kept
    // for the wake path. Defaults true so pre-existing native literals stay "powered on".
    bool powered = true;
};

inline constexpr bool cursorEligible(const CursorEligibility &e) {
    return e.gate && e.bufReady && e.hasImage && e.powered && !e.tripped && !e.stopping &&
        cursorFramePath(e.armed, e.frontSlotOk, e.scaledActive) != CursorFramePath::kNone;
}

enum class CursorAction { kNone, kProgram, kDisable };

// An image or position update: program when the frame path can fetch the cursor, otherwise force the
// hardware enable bits off (so a stale image cannot linger after a failure).
inline constexpr CursorAction cursorUpdateAction(const CursorEligibility &e) {
    return cursorEligible(e) ? CursorAction::kProgram : CursorAction::kDisable;
}

// Runtime gate toggle. Turning the gate off always clears the hardware enable bits but keeps the
// cached image, so enabling again restores the cursor immediately instead of waiting for the next
// image update. Enabling with no image / no zero-copy front flips to kNone: the next update arms it.
inline constexpr CursorAction cursorToggleAction(bool enable, const CursorEligibility &e) {
    if (!enable) return CursorAction::kDisable;
    return cursorEligible(e) ? CursorAction::kProgram : CursorAction::kNone;
}

// A mode switch must remove a cursor programmed for the old backing/raster; the cached image is kept
// so the next zero-copy latch (or the OS's next cursor update) reprograms it against the new mode.
// Power-off likewise disables, but also hides the cursor before the pipe is torn down.
inline constexpr bool cursorTransitionDisables(bool hwEnabled) { return hwEnabled; }

// Repack tightly-packed width*height 32bpp pixels (from IOFramebuffer::convertCursorImage)
// into a DCN cursor buffer with row stride `pitchPixels`, zero-filling padding pixels.
inline bool repackCursorImage32(const uint32_t *src, uint32_t width, uint32_t height,
                                uint32_t *dst, uint32_t pitchPixels, uint32_t dstPixelsCapacity) {
    if (!src || !dst || !width || !height || width > kMaxCursorDim || height > kMaxCursorDim) return false;
    if (pitchPixels < width || (pitchPixels != 64u && pitchPixels != 128u)) return false;
    if (static_cast<uint64_t>(pitchPixels) * height > dstPixelsCapacity) return false;
    for (uint32_t row = 0; row < height; ++row) {
        const uint32_t *srcRow = src + static_cast<uint64_t>(row) * width;
        uint32_t *dstRow = dst + static_cast<uint64_t>(row) * pitchPixels;
        for (uint32_t col = 0; col < width; ++col) dstRow[col] = srcRow[col];
        for (uint32_t col = width; col < pitchPixels; ++col) dstRow[col] = 0u;
    }
    return true;
}

// Read-only diagnostics for the live cursor A/B. The published form is the IORegistry property
// "PhxFBHwCurDiag", refreshed only when a new cursor image is installed (or the runtime gate is
// toggled), never from setCursorState()'s move path. The counts describe exactly the pixels the DCN
// cursor fetch will read from the BO: width x height at pitchPixels, alpha in bits 31:24 of each
// little-endian ARGB word. `opaqueWhite` is the white-square signature: a fully opaque white pixel
// is what a broken inversion/alpha-modifier stage turns transparent padding into.
struct CursorImageStats {
    uint32_t pixels = 0;
    uint32_t alphaZero = 0;     // alpha == 0x00: transparent padding
    uint32_t alphaOpaque = 0;   // alpha == 0xff
    uint32_t alphaPartial = 0;  // 0 < alpha < 0xff: antialiased edges
    uint32_t nonZero = 0;       // any channel non-zero
    uint32_t opaqueWhite = 0;   // 0xffffffff
    uint32_t first = 0;         // pixel (0, 0)
    uint32_t center = 0;        // pixel (height / 2, width / 2)
    uint32_t last = 0;          // pixel (height - 1, width - 1)
};

inline bool computeCursorImageStats(const uint32_t *pixels, uint32_t width, uint32_t height,
                                    uint32_t pitchPixels, uint32_t capacityPixels,
                                    CursorImageStats &out) {
    out = CursorImageStats{};
    if (!pixels || !width || !height || width > kMaxCursorDim || height > kMaxCursorDim) return false;
    if (pitchPixels < width || (pitchPixels != 64u && pitchPixels != 128u)) return false;
    if (static_cast<uint64_t>(pitchPixels) * height > capacityPixels) return false;
    out.pixels = width * height;
    for (uint32_t row = 0; row < height; ++row) {
        const uint32_t *srcRow = pixels + static_cast<uint64_t>(row) * pitchPixels;
        for (uint32_t col = 0; col < width; ++col) {
            const uint32_t px = srcRow[col];
            const uint32_t alpha = px >> 24;
            if (alpha == 0u) ++out.alphaZero;
            else if (alpha == 0xffu) ++out.alphaOpaque;
            else ++out.alphaPartial;
            if (px != 0u) ++out.nonZero;
            if (px == 0xffffffffu) ++out.opaqueWhite;
        }
    }
    out.first = pixels[0];
    out.center = pixels[static_cast<uint64_t>(height / 2u) * pitchPixels + (width / 2u)];
    out.last = pixels[static_cast<uint64_t>(height - 1u) * pitchPixels + (width - 1u)];
    return true;
}

} // namespace phx::dcncur
