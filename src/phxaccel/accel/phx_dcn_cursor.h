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
// DPP/CNVC instance stride verified from Linux dcn_3_1_4_offset.h:
// regCNVC_CUR1_CURSOR0_CONTROL (0x0e5c) - regCNVC_CUR0_CURSOR0_CONTROL (0x0cf1) == 0x016b
inline constexpr uint32_t kCnvcStride = 0x016bu;

// HUBP0 / HUBPREQ0 deadline (TTU) registers (dcn_3_1_4_offset.h:3432,3514,3518,3520,3526,3528;
// segment 2, so the file's segment-relative offsets gain kDcnSeg2Base 0x034c0).
inline constexpr uint32_t kRegHubpCntl = kDcnSeg2Base + 0x05f3u;          // 0x03ab3 DCHUBP_CNTL
inline constexpr uint32_t kRegTtuQosWm = kDcnSeg2Base + 0x062au;          // 0x03aea DCN_TTU_QOS_WM
inline constexpr uint32_t kRegSurf0TtuCntl0 = kDcnSeg2Base + 0x062cu;     // 0x03aec DCN_SURF0_TTU_CNTL0
inline constexpr uint32_t kRegSurf0TtuCntl1 = kDcnSeg2Base + 0x062du;     // 0x03aed DCN_SURF0_TTU_CNTL1
inline constexpr uint32_t kRegCur0TtuCntl0 = kDcnSeg2Base + 0x0630u;      // 0x03af0 DCN_CUR0_TTU_CNTL0
inline constexpr uint32_t kRegCur0TtuCntl1 = kDcnSeg2Base + 0x0631u;      // 0x03af1 DCN_CUR0_TTU_CNTL1

// Dedicated 128 KiB VRAM cursor window in BAR0: strictly between the console framebuffer
// [0, 0xFA0000) and the PSP ring [0x1100000, ...), 64 KiB aligned, clear of every range in
// phx_hidpi_modes.h. On DCN 3.1.4 (Phoenix) HUBP0 hardware cursor fetches must reside inside
// DCN_VM_FB_LOCATION (physical VRAM); pointing CURSOR0_0_CURSOR_SURFACE_ADDRESS at system RAM
// mapped through the flat DCN VM contexts (VMID1..3) renders as a solid white rectangle even
// with valid PTEs, clean CNVC bits, and initialized TTU/DLG registers.
inline constexpr uint64_t kCursorVramOffset = 0x00FC0000ull;
// Head 1 (external HDMI/DP, HUBP1) dedicated 128 KiB VRAM cursor double-buffer immediately
// following Head 0's cursor window: [0x00FE0000, 0x01000000), 64 KiB aligned, strictly clear
// of console framebuffer [0, 0xFA0000) and PSP ring [0x1100000, ...).
inline constexpr uint64_t kCursor1VramOffset = 0x00FE0000ull;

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

// GPU MC address of the active hardware cursor buffer. Prefers the dedicated BAR0 VRAM double
// buffer inside DCN_VM_FB_LOCATION (bypasses DCN VM translation, verified on Phoenix DCN 3.1.4);
// falls back to the slot's flat-table VA only when VRAM is unavailable.
inline constexpr uint64_t cursorSurfaceAddress(uint32_t slotIndex, uint32_t bufIdx,
                                               uint64_t homeVramMcAddr, bool vramReady) {
    if (vramReady && homeVramMcAddr) {
        return homeVramMcAddr + kCursorVramOffset +
            static_cast<uint64_t>(bufIdx % kCursorBufferCount) * kCursorSlotBytes;
    }
    return cursorVaForSlot(slotIndex, bufIdx);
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

// ---------------------------------------------------------------------------------------------
// HUBP deadline (TTU) requestor repair for the hardware cursor.
//
// The UEFI GOP leaves the inherited pipe with HUBP_TTU_DISABLE (DCHUBP_CNTL bit 12) set and both
// cursor deadline registers at zero, so the cursor requestor has no configured delivery deadline
// and never issues a fetch. Linux's hubp2_set_blank_regs() always clears HUBP_TTU_DISABLE, and
// hubp2_program_deadline()/hubp2_setup_interdependent() program DCN_TTU_QOS_WM, DCN_SURF0_TTU_CNTL0/1
// and DCN_CUR0_TTU_CNTL0/1 from the DML plan (dcn20_hubp.c:146-166,281-288). This block derives the
// same numbers from the live clocks and the cursor geometry, and describes a repair that is
// fail-closed and reversible:
//   * nothing is written when the pipe is already initialized (Linux/firmware state is preserved);
//   * before DCHUBP_CNTL is un-disabled, the primary surface gets a nonzero deadline, so the pipe
//     never runs enabled TTU with DCN_SURF0_TTU_CNTL0.REFCYC == 0;
//   * every touched register's original value is captured once and written back in reverse order
//     when the hardware cursor is turned off.
//
// Field masks (dcn_3_1_4_sh_mask.h:17297-17332 DCHUBP_CNTL, 17573-17576 DCN_TTU_QOS_WM,
// 17589-17597 DCN_SURF0_TTU_CNTL0/1, 17609-17617 DCN_CUR0_TTU_CNTL0/1).
inline constexpr uint32_t kHubpTtuDisable = 1u << 12;              // 0x00001000
inline constexpr uint32_t kTtuRefcycPerReqDeliveryMask = 0x007fffffu;
inline constexpr uint32_t kTtuQosLevelFixedShift = 24u;
inline constexpr uint32_t kTtuQosLevelFixedMask = 0x0f000000u;
inline constexpr uint32_t kTtuQosRampDisable = 0x10000000u;
inline constexpr uint32_t kTtuQosLowWmMask = 0x00003fffu;
inline constexpr uint32_t kTtuQosHighWmShift = 16u;
inline constexpr uint32_t kTtuQosHighWmMask = 0x3fff0000u;

// DML constants for every DCN2-class cursor plan (display_rq_dlg_calc_20.c:1508-1520): cursor QoS
// is the fixed level 8 with ramping enabled, and the watermark high level is 4 lines of output.
inline constexpr uint32_t kTtuQosLevelFixed = 8u;
inline constexpr bool kTtuQosRampDisableOff = false;
inline constexpr uint32_t kTtuRefcycShift = 10u;   // DML stores refcyc_per_req_delivery in Q10

inline constexpr uint32_t encodeTtuCntl0(uint32_t refcycPerReqDelivery, uint32_t qosLevelFixed,
                                         bool qosRampDisable) {
    return (refcycPerReqDelivery & kTtuRefcycPerReqDeliveryMask) |
        ((qosLevelFixed & 0xfu) << kTtuQosLevelFixedShift) |
        (qosRampDisable ? kTtuQosRampDisable : 0u);
}

inline constexpr uint32_t encodeTtuCntl1(uint32_t refcycPerReqDeliveryPre) {
    return refcycPerReqDeliveryPre & kTtuRefcycPerReqDeliveryMask;
}

inline constexpr uint32_t encodeTtuQosWm(uint32_t qosLevelLowWm, uint32_t qosLevelHighWm) {
    return (qosLevelLowWm & kTtuQosLowWmMask) |
        ((qosLevelHighWm & 0x3fffu) << kTtuQosHighWmShift);
}

// The only change this driver ever makes to DCHUBP_CNTL: clear HUBP_TTU_DISABLE, keep every other
// bit (VTG_SEL, VREADY, UNBOUNDED_REQ_MODE, status bits) exactly as the inherited pipe has them.
inline constexpr uint32_t encodeTtuEnable(uint32_t priorHubpCntl) {
    return priorHubpCntl & ~kHubpTtuDisable;
}

// Linux DCN2 DML calculate_ttu_cursor() (display_rq_dlg_calc_20.c:1579-1665): a 32bpp cursor is
// fetched in 64-byte requests for widths 1-16, 128-byte for 17-31 and 256-byte (64 pixels)
// otherwise. cur_req_per_width is that rounded-up width divided by the request width.
inline constexpr bool ttuCursorRequestGeometry(uint32_t cursorWidth, uint32_t &reqWidthPxOut,
                                               uint32_t &reqCountOut) {
    if (!cursorWidth || cursorWidth > 256u) return false;
    uint32_t reqBytes = 256u;
    if (cursorWidth <= 16u) reqBytes = 64u;
    else if (cursorWidth <= 31u) reqBytes = 128u;
    reqWidthPxOut = reqBytes / 4u;
    reqCountOut = (cursorWidth + reqWidthPxOut - 1u) / reqWidthPxOut;
    return true;
}

// refclk cycles (Q10) to deliver one request that covers `pixels` output pixels.
inline constexpr uint32_t ttuRefcycForPixels(uint32_t pixels, uint32_t refClkKhz,
                                             uint32_t pixelClkKhz, uint32_t reqCount) {
    if (!pixels || !refClkKhz || !pixelClkKhz || !reqCount) return 0u;
    const uint64_t num = static_cast<uint64_t>(pixels) * refClkKhz * (1u << kTtuRefcycShift);
    const uint64_t den = static_cast<uint64_t>(pixelClkKhz) * reqCount;
    const uint64_t value = num / den;
    return value > kTtuRefcycPerReqDeliveryMask ? kTtuRefcycPerReqDeliveryMask
                                                : static_cast<uint32_t>(value);
}

// Cursor deadline. hactive_cur is the cursor width carried through the scaler's h_scale_ratio
// (raster/backing), then divided by the per-request width. At the native 2560x1600 timing this is
// 64 * 24000 / 552921 * 1024 = 2844 for any cursor up to 64 pixels wide, exactly the DML plan's
// ttu.refcyc_per_req_delivery_l for this panel (phx_hidpi_dml_panel.h).
inline constexpr bool computeCursorTtuRefcyc(uint32_t cursorWidth, uint32_t backingWidth,
                                             uint32_t rasterWidth, uint32_t refClkKhz,
                                             uint32_t pixelClkKhz, uint32_t &refcycOut) {
    refcycOut = 0u;
    uint32_t reqWidth = 0u, reqCount = 0u;
    if (!ttuCursorRequestGeometry(cursorWidth, reqWidth, reqCount)) return false;
    if (!backingWidth || !rasterWidth) return false;
    // hactive_cur = cur_src_width / hscl_ratio, hscl_ratio = rasterWidth / backingWidth.
    const uint64_t scaled = static_cast<uint64_t>(cursorWidth) * backingWidth;
    const uint64_t hactive = (scaled + rasterWidth - 1u) / rasterWidth;
    if (hactive > UINT32_MAX) return false;
    refcycOut = ttuRefcycForPixels(static_cast<uint32_t>(hactive), refClkKhz, pixelClkKhz, reqCount);
    return refcycOut != 0u;
}

// Primary-surface deadline: one 64-pixel scanout chunk is consumed every 64 output pixels, i.e.
// 64 * refclk / pixclk in Q10. At 2560x1600@120 that is 2844, matching the same DML plan.
inline constexpr uint32_t computeSurfaceTtuRefcyc(uint32_t refClkKhz, uint32_t pixelClkKhz) {
    return ttuRefcycForPixels(64u, refClkKhz, pixelClkKhz, 1u);
}

// DML watermark high level (display_rq_dlg_calc_20.c:1510): 4 * htotal * refclk/pixclk, 14 bits.
inline constexpr uint32_t computeTtuQosHighWm(uint32_t htotal, uint32_t refClkKhz,
                                              uint32_t pixelClkKhz) {
    if (!htotal || !refClkKhz || !pixelClkKhz) return 0u;
    const uint64_t value = (4ull * htotal * refClkKhz) / pixelClkKhz;
    return value > 0x3fffull ? 0x3fffu : static_cast<uint32_t>(value);
}

// The six registers a repair may touch, and their saved values. The enum drives both the write
// order and the reverse-order restore from one definition, so the two cannot drift apart.
enum class TtuReg : uint8_t {
    kHubpCntl = 0,
    kQosWm,
    kSurf0Cntl0,
    kSurf0Cntl1,
    kCur0Cntl0,
    kCur0Cntl1,
};

inline constexpr uint32_t ttuRegister(TtuReg reg) {
    switch (reg) {
    case TtuReg::kHubpCntl: return kRegHubpCntl;
    case TtuReg::kQosWm: return kRegTtuQosWm;
    case TtuReg::kSurf0Cntl0: return kRegSurf0TtuCntl0;
    case TtuReg::kSurf0Cntl1: return kRegSurf0TtuCntl1;
    case TtuReg::kCur0Cntl0: return kRegCur0TtuCntl0;
    case TtuReg::kCur0Cntl1: return kRegCur0TtuCntl1;
    }
    return 0u;
}

struct TtuValues {
    uint32_t hubpCntl = 0;
    uint32_t qosWm = 0;
    uint32_t surf0Cntl0 = 0;
    uint32_t surf0Cntl1 = 0;
    uint32_t cur0Cntl0 = 0;
    uint32_t cur0Cntl1 = 0;
};

inline constexpr uint32_t ttuValue(const TtuValues &v, TtuReg reg) {
    switch (reg) {
    case TtuReg::kHubpCntl: return v.hubpCntl;
    case TtuReg::kQosWm: return v.qosWm;
    case TtuReg::kSurf0Cntl0: return v.surf0Cntl0;
    case TtuReg::kSurf0Cntl1: return v.surf0Cntl1;
    case TtuReg::kCur0Cntl0: return v.cur0Cntl0;
    case TtuReg::kCur0Cntl1: return v.cur0Cntl1;
    }
    return 0u;
}

// Repair writes: watermarks and surface deadlines first, then the cursor deadlines, and DCHUBP_CNTL
// (which clears HUBP_TTU_DISABLE) last, so no register set is sampled with the requestor enabled
// but a deadline still zero.
inline constexpr TtuReg kTtuRepairProgramOrder[6] = {
    TtuReg::kQosWm, TtuReg::kSurf0Cntl0, TtuReg::kSurf0Cntl1,
    TtuReg::kCur0Cntl0, TtuReg::kCur0Cntl1, TtuReg::kHubpCntl,
};

// Restore writes: re-disable the requestor first (DCHUBP_CNTL back to its GOP value), then the
// deadlines and watermarks, so the pipe never runs enabled TTU with a deadline already restored
// to zero.
inline constexpr TtuReg kTtuRestoreOrder[6] = {
    TtuReg::kHubpCntl, TtuReg::kCur0Cntl0, TtuReg::kCur0Cntl1,
    TtuReg::kSurf0Cntl0, TtuReg::kSurf0Cntl1, TtuReg::kQosWm,
};

struct CursorTtuInputs {
    uint32_t priorHubpCntl = 0;
    uint32_t priorQosWm = 0;
    uint32_t priorSurf0Cntl0 = 0;
    uint32_t priorSurf0Cntl1 = 0;
    uint32_t priorCur0Cntl0 = 0;
    uint32_t priorCur0Cntl1 = 0;
    uint32_t refClkKhz = 0;
    uint32_t pixelClkKhz = 0;
    uint32_t backingWidth = 0;
    uint32_t rasterWidth = 0;
    uint32_t htotal = 0;
    uint32_t cursorWidth = 0;
};

struct CursorTtuPlan {
    bool valid = false;         // the plan may be executed
    bool repairNeeded = false;  // the inherited pipe lacks the cursor requestor setup
    bool writeQosWm = false;
    bool writeSurf0 = false;    // both SURF0 TTU registers, as a pair
    bool writeCur0 = false;     // both CUR0 TTU registers, as a pair
    bool writeHubpCntl = false;
    TtuValues values{};
};

// Pure planning function. A failed register read (UINT32_MAX) is never treated as a repair
// target: the caller drops the whole plan and trips the cursor off. An already-initialized pipe
// (TTU enabled with nonzero cursor deadlines) yields a valid, empty plan: nothing is rewritten.
inline constexpr CursorTtuPlan computeCursorTtuPlan(const CursorTtuInputs &in) {
    CursorTtuPlan plan{};
    if (in.priorHubpCntl == UINT32_MAX || in.priorQosWm == UINT32_MAX ||
        in.priorSurf0Cntl0 == UINT32_MAX || in.priorSurf0Cntl1 == UINT32_MAX ||
        in.priorCur0Cntl0 == UINT32_MAX || in.priorCur0Cntl1 == UINT32_MAX) return plan;
    plan.repairNeeded = (in.priorHubpCntl & kHubpTtuDisable) != 0u ||
        in.priorCur0Cntl0 == 0u || in.priorCur0Cntl1 == 0u;
    if (!plan.repairNeeded) {
        plan.valid = true;
        return plan;
    }
    uint32_t curRefcyc = 0u;
    if (!computeCursorTtuRefcyc(in.cursorWidth, in.backingWidth, in.rasterWidth,
                                in.refClkKhz, in.pixelClkKhz, curRefcyc)) return plan;
    const uint32_t surfRefcyc = computeSurfaceTtuRefcyc(in.refClkKhz, in.pixelClkKhz);
    if (!surfRefcyc) return plan;
    const uint32_t qosHigh = computeTtuQosHighWm(in.htotal, in.refClkKhz, in.pixelClkKhz);
    plan.writeQosWm = in.priorQosWm == 0u;
    // The surface requestor must never be left enabled with REFCYC == 0 (the safety boundary the
    // inherited GOP state violates). Both CNTL0 and CNTL1 move together.
    plan.writeSurf0 = (in.priorSurf0Cntl0 & kTtuRefcycPerReqDeliveryMask) == 0u ||
        (in.priorSurf0Cntl1 & kTtuRefcycPerReqDeliveryMask) == 0u;
    if (plan.writeQosWm && !qosHigh) return plan;   // no watermark to program: fail closed
    plan.values.qosWm = plan.writeQosWm ? encodeTtuQosWm(0u, qosHigh) : in.priorQosWm;
    plan.values.surf0Cntl0 = encodeTtuCntl0(surfRefcyc, kTtuQosLevelFixed, kTtuQosRampDisableOff);
    plan.values.surf0Cntl1 = encodeTtuCntl1(surfRefcyc);
    plan.values.cur0Cntl0 = encodeTtuCntl0(curRefcyc, kTtuQosLevelFixed, kTtuQosRampDisableOff);
    plan.values.cur0Cntl1 = encodeTtuCntl1(curRefcyc);
    plan.writeCur0 = true;
    plan.writeHubpCntl = true;
    plan.values.hubpCntl = encodeTtuEnable(in.priorHubpCntl);
    plan.valid = true;
    return plan;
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

// Map a signed cursor top-left coordinate from desktop backing space (e.g. 3200x1800 HiDPI)
// into physical raster space (e.g. 1920x1080) with symmetric half-up rounding, purely in integer math.
inline constexpr int32_t mapCursorCoordToRaster(int32_t coord, uint32_t backingDim, uint32_t rasterDim) {
    if (!backingDim || !rasterDim || backingDim == rasterDim) return coord;
    const int64_t num = static_cast<int64_t>(coord) * static_cast<int64_t>(rasterDim);
    const int64_t den = static_cast<int64_t>(backingDim);
    const int64_t bias = num >= 0 ? (den / 2) : -(den / 2);
    return static_cast<int32_t>((num + bias) / den);
}

// Compute the scaled cursor bitmap dimension for an external display whose backing resolution
// differs from the physical raster (no DSCL scaler active on HUBP1). Clamped to [1, kMaxCursorDim].
inline constexpr uint32_t scaledCursorDim(uint32_t rawDim, uint32_t backingDim, uint32_t rasterDim) {
    if (!rawDim) return 0u;
    if (!backingDim || !rasterDim || backingDim == rasterDim)
        return rawDim > kMaxCursorDim ? kMaxCursorDim : rawDim;
    const uint64_t scaled = (static_cast<uint64_t>(rawDim) * rasterDim + (backingDim / 2u)) / backingDim;
    if (scaled < 1ull) return 1u;
    if (scaled > kMaxCursorDim) return kMaxCursorDim;
    return static_cast<uint32_t>(scaled);
}

// Pure-integer premultiplied-alpha bilinear rescale + repack of an unpremultiplied 32bpp ARGB
// cursor bitmap into a DCN cursor buffer with row stride `pitchPixels`. Premultiplying RGB by A
// before interpolation prevents dark or bright halos around antialiased transparent edges.
inline bool rescaleAndRepackCursorImage32(const uint32_t *src, uint32_t srcW, uint32_t srcH,
                                          uint32_t *dst, uint32_t dstW, uint32_t dstH,
                                          uint32_t pitchPixels, uint32_t dstPixelsCapacity) {
    if (!src || !dst || !srcW || !srcH || !dstW || !dstH) return false;
    if (srcW > kMaxCursorDim || srcH > kMaxCursorDim || dstW > kMaxCursorDim || dstH > kMaxCursorDim) return false;
    if (pitchPixels < dstW || (pitchPixels != 64u && pitchPixels != 128u)) return false;
    if (static_cast<uint64_t>(pitchPixels) * dstH > dstPixelsCapacity) return false;
    if (srcW == dstW && srcH == dstH)
        return repackCursorImage32(src, srcW, srcH, dst, pitchPixels, dstPixelsCapacity);

    const uint32_t maxSx = srcW - 1u;
    const uint32_t maxSy = srcH - 1u;
    // Center-aligned 16.16 fixed-point mapping: (dx + 0.5) * src / dst - 0.5
    const int64_t xStep = (static_cast<int64_t>(srcW) << 16) / static_cast<int64_t>(dstW);
    const int64_t yStep = (static_cast<int64_t>(srcH) << 16) / static_cast<int64_t>(dstH);
    const int64_t xInit = (xStep >> 1) - 32768;
    const int64_t yInit = (yStep >> 1) - 32768;

    for (uint32_t dy = 0; dy < dstH; ++dy) {
        int64_t fy = yInit + static_cast<int64_t>(dy) * yStep;
        if (fy < 0) fy = 0;
        const int64_t maxFy = static_cast<int64_t>(maxSy) << 16;
        if (fy > maxFy) fy = maxFy;
        const uint32_t y0 = static_cast<uint32_t>(fy >> 16);
        const uint32_t y1 = y0 < maxSy ? (y0 + 1u) : maxSy;
        const uint32_t wy = static_cast<uint32_t>((fy >> 8) & 0xff);
        const uint32_t iwy = 256u - wy;
        const uint32_t *row0 = src + static_cast<uint64_t>(y0) * srcW;
        const uint32_t *row1 = src + static_cast<uint64_t>(y1) * srcW;
        uint32_t *dstRow = dst + static_cast<uint64_t>(dy) * pitchPixels;

        for (uint32_t dx = 0; dx < dstW; ++dx) {
            int64_t fx = xInit + static_cast<int64_t>(dx) * xStep;
            if (fx < 0) fx = 0;
            const int64_t maxFx = static_cast<int64_t>(maxSx) << 16;
            if (fx > maxFx) fx = maxFx;
            const uint32_t x0 = static_cast<uint32_t>(fx >> 16);
            const uint32_t x1 = x0 < maxSx ? (x0 + 1u) : maxSx;
            const uint32_t wx = static_cast<uint32_t>((fx >> 8) & 0xff);
            const uint32_t iwx = 256u - wx;

            const uint32_t w00 = iwx * iwy;
            const uint32_t w01 = wx * iwy;
            const uint32_t w10 = iwx * wy;
            const uint32_t w11 = wx * wy;

            const uint32_t p00 = row0[x0], p01 = row0[x1];
            const uint32_t p10 = row1[x0], p11 = row1[x1];

            const uint64_t a00 = (p00 >> 24) & 0xffu, a01 = (p01 >> 24) & 0xffu;
            const uint64_t a10 = (p10 >> 24) & 0xffu, a11 = (p11 >> 24) & 0xffu;
            const uint64_t wa00 = a00 * w00, wa01 = a01 * w01, wa10 = a10 * w10, wa11 = a11 * w11;
            const uint64_t aSum = wa00 + wa01 + wa10 + wa11;
            const uint32_t outA = static_cast<uint32_t>((aSum + 32768ull) >> 16);
            if (outA == 0u || aSum == 0ull) {
                dstRow[dx] = 0u;
                continue;
            }
            const uint64_t rSum = ((p00 >> 16) & 0xffu) * wa00 + ((p01 >> 16) & 0xffu) * wa01 +
                                  ((p10 >> 16) & 0xffu) * wa10 + ((p11 >> 16) & 0xffu) * wa11;
            const uint64_t gSum = ((p00 >> 8) & 0xffu) * wa00 + ((p01 >> 8) & 0xffu) * wa01 +
                                  ((p10 >> 8) & 0xffu) * wa10 + ((p11 >> 8) & 0xffu) * wa11;
            const uint64_t bSum = (p00 & 0xffu) * wa00 + (p01 & 0xffu) * wa01 +
                                  (p10 & 0xffu) * wa10 + (p11 & 0xffu) * wa11;
            uint32_t outR = static_cast<uint32_t>((rSum + (aSum >> 1)) / aSum);
            uint32_t outG = static_cast<uint32_t>((gSum + (aSum >> 1)) / aSum);
            uint32_t outB = static_cast<uint32_t>((bSum + (aSum >> 1)) / aSum);
            if (outR > 255u) outR = 255u;
            if (outG > 255u) outG = 255u;
            if (outB > 255u) outB = 255u;
            const uint32_t clampedA = outA > 255u ? 255u : outA;
            dstRow[dx] = (clampedA << 24) | (outR << 16) | (outG << 8) | outB;
        }
        for (uint32_t dx = dstW; dx < pitchPixels; ++dx) dstRow[dx] = 0u;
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
