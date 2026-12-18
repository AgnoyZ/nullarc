// phx_panel_size.h: physical panel-size state shared by the framebuffer and host tests.
//
// The size comes from the panel EDID (preferring the millimetre DTD fields, falling back to
// the centimetre fields). PhxAMDFB updates it at startup, lazily on the display callbacks, and
// when PhxBacklight is handed the IODisplay after IOFramebuffer::start() has already built
// IOFBConfig. A late transition from "unknown" (0x0) to a complete size must ask WindowServer
// to re-sense the display, exactly as the 10-bit depth-table refresh does.
//
// Pure C++ (no IOKit, no MMIO): the same predicates are used by phxfb.cpp and the host tests.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "phx_panel_timing.h"
#include "../../common/phx_machine_quirks.h"

namespace phx::panelsize {

struct Size {
    uint16_t widthMm = 0;
    uint16_t heightMm = 0;
};

inline bool complete(const Size &s) {
    return s.widthMm != 0 && s.heightMm != 0;
}

inline bool same(const Size &a, const Size &b) {
    return a.widthMm == b.widthMm && a.heightMm == b.heightMm;
}

// Decode the panel physical size from a base EDID block. Thin wrapper over the read-only
// decodeEdidPanelSizeMm() so callers share the same validation and preference rules.
inline bool fromEdid(const uint8_t *edid, size_t length, uint32_t activeWidth,
                     uint32_t activeHeight, Size &out) {
    out = Size{};
    uint16_t widthMm = 0, heightMm = 0;
    if (!decodeEdidPanelSizeMm(edid, length, activeWidth, activeHeight, widthMm, heightMm))
        return false;
    out.widthMm = widthMm;
    out.heightMm = heightMm;
    return true;
}

// Extract EDID manufacturer ID (bytes 8..9 big-endian) and product ID (bytes 10..11 little-endian)
// from a valid 128-byte EDID 1.x base block (header + checksum verified).
inline bool edidPanelIds(const uint8_t *edid, size_t length,
                         uint16_t &manufacturerOut, uint16_t &productOut) {
    manufacturerOut = 0;
    productOut = 0;
    if (!edid || length < 128) return false;
    static constexpr uint8_t kHeader[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    for (size_t i = 0; i < 8; ++i)
        if (edid[i] != kHeader[i]) return false;
    uint8_t sum = 0;
    for (size_t i = 0; i < 128; ++i) sum = static_cast<uint8_t>(sum + edid[i]);
    if (sum != 0) return false;
    manufacturerOut = static_cast<uint16_t>((static_cast<uint16_t>(edid[8]) << 8) | edid[9]);
    productOut = static_cast<uint16_t>(edid[10] | (static_cast<uint16_t>(edid[11]) << 8));
    return true;
}

// Resolve panel physical size from an EDID block with table-driven machine quirk fallback:
//   1. Always trusts valid real non-zero EDID physical dimensions (DTD mm or cm*10).
//   2. Only when EDID physical dimensions are missing (0x0), consults phx_machine_quirk_resolve_panel_mm()
//      so ThinkBook 16 G6+ AHP + CSOT MNG007DA1-J gets the exact 344x215 mm fallback while generic hosts
//      and other panels receive no fabricated override.
inline bool fromEdidWithQuirk(const uint8_t *edid, size_t length, uint32_t activeWidth,
                              uint32_t activeHeight, const phx_machine_quirk_t *quirk,
                              Size &out, bool *usedQuirkOut = nullptr) {
    out = Size{};
    if (usedQuirkOut) *usedQuirkOut = false;
    uint16_t edidW = 0, edidH = 0;
    const bool haveEdidSize = decodeEdidPanelSizeMm(edid, length, activeWidth, activeHeight, edidW, edidH);
    uint16_t mfg = 0, prod = 0;
    const bool haveIds = edidPanelIds(edid, length, mfg, prod);
    if (!haveEdidSize && !haveIds) return false;
    phx_panel_mm_t resolved{edidW, edidH};
    const bool usedFallback = phx_machine_quirk_resolve_panel_mm(
        quirk, mfg, prod, haveEdidSize ? edidW : 0u, haveEdidSize ? edidH : 0u, &resolved);
    if (resolved.width_mm == 0u || resolved.height_mm == 0u) return false;
    out.widthMm = resolved.width_mm;
    out.heightMm = resolved.height_mm;
    if (usedQuirkOut) *usedQuirkOut = usedFallback;
    return true;
}

// True only for the unknown -> known transition that requires a deferred display-dims refresh.
inline bool needsLateAttachNotify(bool started, const Size &before, const Size &after) {
    return started && !complete(before) && complete(after);
}

template <typename Info>
inline void fillImageDimensions(Info &info, const Size &size) {
    info.imageWidth = size.widthMm;
    info.imageHeight = size.heightMm;
}

} // namespace phx::panelsize
