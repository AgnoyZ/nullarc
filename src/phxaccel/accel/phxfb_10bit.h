// phxfb_10bit.h — the opt-in 30-bit (ARGB2101010) framebuffer policy and the CPU-copy
// pixel transforms that must agree with the DCN surface depth.
//
// Pure C++ (stdint only, no IOKit): phxfb.cpp adapts these values to IOPixelInformation and
// nvrm-accel.cpp uses the copy modes; the host ASan/UBSan tests compile the same header.
//
// Default path (gate off, depth 0) is the origin/main behaviour exactly: one depth index,
// IO32BitDirectPixels, 8 bits per component, and an l10r source copied to 8 bits.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "../../amd/phx_dcn314_deepcolor.h"

namespace phx::fb10 {

// IOFramebuffer depth indices advertised by PhxAMDFB.
inline constexpr unsigned kDepth8 = 0;       // IO32BitDirectPixels (ARGB8888)
inline constexpr unsigned kDepth10 = 1;      // kIO30BitDirectPixels (ARGB2101010)

// IOSurface fourccs the accelerator presents.
inline constexpr uint32_t kPixelFormatBgra = 0x42475241u; // 'BGRA'
inline constexpr uint32_t kPixelFormatL10r = 0x6c313072u; // 'l10r' = ARGB2101010

// The 10-bit channel layout: --RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB.
inline constexpr uint32_t kMask10R = 0x3ff00000u;
inline constexpr uint32_t kMask10G = 0x000ffc00u;
inline constexpr uint32_t kMask10B = 0x000003ffu;
inline constexpr uint32_t kAlpha10 = 0xc0000000u; // top two bits, kept opaque

// The 8-bit channel layout used by origin/main: --------RRRRRRRRGGGGGGGGBBBBBBBB.
inline constexpr uint32_t kMask8R = 0x00ff0000u;
inline constexpr uint32_t kMask8G = 0x0000ff00u;
inline constexpr uint32_t kMask8B = 0x000000ffu;

struct PixelInfo {
    uint32_t bitsPerPixel;
    uint32_t bitsPerComponent;
    uint32_t componentCount;
    uint32_t componentMasks[3];
};

inline constexpr PixelInfo kPixelInfo8 = {32u, 8u, 3u, {kMask8R, kMask8G, kMask8B}};
inline constexpr PixelInfo kPixelInfo10 = {32u, 10u, 3u, {kMask10R, kMask10G, kMask10B}};

inline constexpr PixelInfo pixelInfoForDepth(unsigned depth) {
    return depth == kDepth10 ? kPixelInfo10 : kPixelInfo8;
}

// Gate-off identity: depth 1 is valid only while the gate is on and the pipe verified.
inline constexpr bool depthValid(unsigned depth, bool tenBitAdvertised) {
    return depth == kDepth8 || (tenBitAdvertised && depth == kDepth10);
}
inline constexpr unsigned maxDepthIndex(bool tenBitAdvertised) {
    return tenBitAdvertised ? kDepth10 : kDepth8;
}
inline constexpr bool advertisesThirtyBit(bool gateOn, bool eligible) {
    return gateOn && eligible;
}

// ---- CPU-copy transforms -------------------------------------------------------------------------
// The display pipe's interpretation of the aperture follows the ACTIVE framebuffer depth, not the
// fourcc of the compositor's surface. Four combinations are possible:
//   depth 8  + BGRA  : copy as-is                       (origin/main)
//   depth 8  + l10r  : narrow ARGB2101010 -> XRGB8888   (origin/main)
//   depth 10 + l10r  : copy as-is (10 bits preserved)   (new)
//   depth 10 + BGRA  : expand 8-bit -> ARGB2101010      (new)
enum CopyMode : uint8_t {
    kCopyAsIs = 0,
    kNarrow10To8 = 1,
    kExpand8To10 = 2,
    kRefuse = 3,
};

inline constexpr CopyMode copyModeFor(bool activeDepth10, uint32_t sourceFormat) {
    if (sourceFormat != kPixelFormatBgra && sourceFormat != kPixelFormatL10r) return kRefuse;
    if (activeDepth10)
        return sourceFormat == kPixelFormatL10r ? kCopyAsIs : kExpand8To10;
    return sourceFormat == kPixelFormatL10r ? kNarrow10To8 : kCopyAsIs;
}

// ARGB2101010 -> XRGB8888, the exact shifts origin/main uses in both the SSE and scalar paths.
inline constexpr uint32_t narrow10To8(uint32_t v) {
    return 0xff000000u | ((v >> 6) & 0x00ff0000u) | ((v >> 4) & 0x0000ff00u) |
           ((v >> 2) & 0x000000ffu);
}

// XRGB8888 -> ARGB2101010. Replicating the high bits (c << 2 | c >> 6) maps 0x00 and 0xff
// exactly to 0 and 0x3ff, so an 8-bit source survives a 10-bit round trip losslessly.
inline constexpr uint32_t expand8To10(uint32_t v) {
    const uint32_t r = (v >> 16) & 0xffu;
    const uint32_t g = (v >> 8) & 0xffu;
    const uint32_t b = v & 0xffu;
    return kAlpha10 | (((r << 2) | (r >> 6)) << 20) | (((g << 2) | (g >> 6)) << 10) |
           ((b << 2) | (b >> 6));
}

inline constexpr uint32_t transformPixel(CopyMode mode, uint32_t v) {
    switch (mode) {
    case kNarrow10To8: return narrow10To8(v);
    case kExpand8To10: return expand8To10(v);
    case kCopyAsIs:
    default: return v;
    }
}

// ---- independent NVRAM early boot gate (phxfb-10bit) ---------------------------------------------
// OpenCore deletes boot-args on every boot, but it leaves independent NVRAM variables such as
// phxfb-boot and phxfb-10bit alone. This is the boot gate an operator can set without touching
// EFI/OC/config.plist: `nvram phxfb-10bit=1` survives a reboot.
enum GateSource : uint8_t {
    kGateOff = 0,
    kGateNvram = 1,
    kGateBootArg = 2,
    kGateSysctl = 3,
};

inline const char *gateSourceName(GateSource source) {
    switch (source) {
    case kGateNvram: return "nvram";
    case kGateBootArg: return "boot-arg";
    case kGateSysctl: return "sysctl";
    case kGateOff:
    default: return "off";
    }
}

// Strict, fail-closed NVRAM value parser. Enabled only for:
//   * one byte 0x01 (the phxfb-boot convention), or
//   * ASCII '1' optionally followed by NUL/whitespace (the `nvram var=1` string form).
// Everything else -- absent, empty, "0", 0x00, a two-byte 0x01 0x00, "10", junk -- is OFF.
inline bool nvramValueEnables(const uint8_t *bytes, size_t length) {
    if (!bytes || length == 0) return false;
    if (length == 1) return bytes[0] == '1' || bytes[0] == 0x01;
    if (bytes[0] != '1') return false;
    for (size_t i = 1; i < length; ++i) {
        const uint8_t c = bytes[i];
        if (c == '\0' || c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        return false;
    }
    return true;
}

struct GateDecision {
    bool enabled;
    GateSource source;
};

// Boot precedence: an explicit boot-arg disable wins, then a boot-arg enable, then the
// independent NVRAM variable. The default is OFF (source "off").
inline GateDecision resolveBootGate(bool bootArgDisable, bool bootArgEnable, bool nvramEnable) {
    if (bootArgDisable) return { false, kGateOff };
    if (bootArgEnable) return { true, kGateBootArg };
    if (nvramEnable) return { true, kGateNvram };
    return { false, kGateOff };
}

// Edge trigger for the WindowServer depth-table refresh: fire only when the framebuffer is
// started and tenBitEligible() actually changed sign. A refused 1 -> 0 write never reaches
// here (the sysctl returns EAGAIN before touching the gate), and a transient ineligible
// enable (gate on, stream not 10bpc) produces false == false, so nothing is delivered.
inline bool transitionNeedsNotify(bool started, bool oldEligible, bool newEligible) {
    return started && oldEligible != newEligible;
}

// ---- read-only DCN register snapshot decoding ----------------------------------------------------
// The driver itself has authoritative MMIO access, so its own capture is the strongest possible
// evidence for live acceptance: no userspace BAR5 probe is needed to prove the pipe really
// programmed FMT/HUBP/CNVC/DP at 10 bits.
struct DcnDecoded {
    bool valid;
    bool dpRgb;
    bool dpTenBit;
    bool msaTenBit;
    bool streamEnabled;
    bool fmtNarrowing;
    uint32_t hubpFormat;
    uint32_t cnvcFormat;
    uint32_t dpComponentDepth;   // AMD code: 0 = 6bpc, 1 = 8bpc, 2 = 10bpc, 3 = 12bpc
    uint32_t msaColorDepth;      // DP_MSA_MISC0 bits [7:5] as 0..3
};

inline DcnDecoded decodeDcn(const phx::dc314::DeepColorState &s) {
    DcnDecoded d{};
    d.valid = s.valid;
    d.dpRgb = phx::dc314::dpEncodingIsRgb(s.dpPixelFormat);
    d.dpTenBit = phx::dc314::dpComponentDepthIsTenBit(s.dpPixelFormat);
    d.msaTenBit = phx::dc314::msaMisc0IsTenBit(s.dpMsaColorimetry);
    d.streamEnabled = phx::dc314::dpStreamEnabled(s.dpVidStreamCntl);
    d.fmtNarrowing = (s.fmtBitDepthControl & phx::dc314::kFmtAnyNarrowing) != 0;
    d.hubpFormat = s.hubpSurfaceConfig & phx::dc314::kSurfaceFormatMask;
    d.cnvcFormat = s.cnvcSurfacePixelFormat & phx::dc314::kSurfaceFormatMask;
    d.dpComponentDepth = phx::dc314::fieldValue(s.dpPixelFormat, phx::dc314::kDpComponentDepthMask,
                                                phx::dc314::kDpComponentDepthShift);
    d.msaColorDepth = phx::dc314::fieldValue(s.dpMsaColorimetry, phx::dc314::kDpMsaMisc0Mask,
                                             phx::dc314::kDpMsaMisc0Shift) >> 5;
    return d;
}

namespace detail {
// Allocation-free, bounds-checked string building (the header stays usable in the kext and in
// the host tests; no stdio and no IOKit).
inline size_t appendText(char *out, size_t cap, size_t pos, const char *text) {
    if (!out || cap == 0) return pos;
    for (; text && *text; ++text) {
        if (pos + 1 < cap) out[pos++] = *text;
    }
    out[pos < cap ? pos : cap - 1] = '\0';
    return pos;
}

inline size_t appendHex32(char *out, size_t cap, size_t pos, uint32_t value) {
    pos = appendText(out, cap, pos, "0x");
    static const char kDigits[] = "0123456789abcdef";
    bool started = false;
    for (int shift = 28; shift >= 0; shift -= 4) {
        const uint32_t digit = (value >> shift) & 0xfu;
        if (!started && digit == 0 && shift != 0) continue;
        started = true;
        const char one[2] = { kDigits[digit], '\0' };
        pos = appendText(out, cap, pos, one);
    }
    return pos;
}
} // namespace detail

// Compact one-line view of the eight registers that decide the stream. Truncates safely.
inline size_t formatDcnSnapshot(char *out, size_t cap, const phx::dc314::DeepColorState &s) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    size_t p = 0;
    p = detail::appendText(out, cap, p, "valid=");
    p = detail::appendText(out, cap, p, s.valid ? "1" : "0");
    p = detail::appendText(out, cap, p, " dpPix=");   p = detail::appendHex32(out, cap, p, s.dpPixelFormat);
    p = detail::appendText(out, cap, p, " msa=");     p = detail::appendHex32(out, cap, p, s.dpMsaColorimetry);
    p = detail::appendText(out, cap, p, " vid=");     p = detail::appendHex32(out, cap, p, s.dpVidStreamCntl);
    p = detail::appendText(out, cap, p, " link=");    p = detail::appendHex32(out, cap, p, s.dpLinkCntl);
    p = detail::appendText(out, cap, p, " fmt=");     p = detail::appendHex32(out, cap, p, s.fmtBitDepthControl);
    p = detail::appendText(out, cap, p, " pixclk=");  p = detail::appendHex32(out, cap, p, s.pixclkResync);
    p = detail::appendText(out, cap, p, " hubp=");    p = detail::appendHex32(out, cap, p, s.hubpSurfaceConfig);
    p = detail::appendText(out, cap, p, " cnvc=");    p = detail::appendHex32(out, cap, p, s.cnvcSurfacePixelFormat);
    return p;
}

} // namespace phx::fb10