// phxfb_10bit.h — the opt-in 30-bit (ARGB2101010) framebuffer policy and the CPU-copy
// pixel transforms that must agree with the DCN surface depth.
//
// Pure C++ (stdint only, no IOKit): phxfb.cpp adapts these values to IOPixelInformation and
// nvrm-accel.cpp uses the copy modes; the host ASan/UBSan tests compile the same header.
//
// Default path (gate off, depth 0) is the origin/main behaviour exactly: one depth index,
// IO32BitDirectPixels, 8 bits per component, and an l10r source copied to 8 bits.
#pragma once
#include <stdint.h>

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

} // namespace phx::fb10