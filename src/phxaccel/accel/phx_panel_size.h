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
