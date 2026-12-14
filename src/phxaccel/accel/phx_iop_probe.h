// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// phx_iop_probe.h — the bounded, default-off head-0 copy-present diagnostic (v2 M2).
//
// WHAT IT MEASURES, EXACTLY. performTransaction copies WindowServer's IOSurface into the panel's scan-out and
// then fences the non-temporal stores (sfence). This probe samples that SAME source surface and the SAME
// scan-out mapping the copy wrote, on the same CPU, in the same call, after the fence. So it can say whether the
// copy's own stores landed where and how the row loop intended. It CANNOT see what the display engine fetched
// later, what the panel scanned, or what a compositor drew: an all-zero or all-uniform half here is a statement
// about the copied bytes, never proof that a visible pixel was right or wrong.
//
// IT IS BOUNDED. No full-frame CRC, no ring buffer of pixels, no retained VRAM. A fixed 8x8 grid per half: at
// most 64 samples per half per side. The caller probes only head 0, only a finite number of frames after the
// sysctl is turned on, and logs only classifications and a mismatch POSITION plus a per-channel difference mask
// (never pixel values), so nothing that looks like a screenshot is written anywhere.

#ifndef PHX_IOP_PROBE_H
#define PHX_IOP_PROBE_H

#include <stdint.h>

namespace phx780m {

// The narrow this driver applies when the display surface is 10-bit 'l10r' (ARGB2101010) and the panel is
// 8-bit XRGB: the exact expression the copy's scalar tail and SSE lane use.
constexpr uint32_t probeNarrowL10r(uint32_t v) {
    return 0xff000000u | ((v >> 6) & 0xff0000u) | ((v >> 4) & 0xff00u) | ((v >> 2) & 0xffu);
}
constexpr uint32_t probeExpected(uint32_t v, bool l10r) { return l10r ? probeNarrowL10r(v) : v; }

// One half of the frame (top: rows [0, h/2), bottom: rows [h/2, h)). `samples` is the number actually taken
// (0 for an empty half). `zero` counts samples whose RGB is 0, `varied` those differing from the half's first
// sample: together they classify the half as blank, uniform, or varied without storing any pixel.
//
// Both counters and the comparison read the NORMALIZED source (probeExpected(s)), not the raw word. For BGRA
// they are the same word; for l10r the raw `s & 0xffffff` would drop the high red bits of ARGB2101010 and split
// a genuinely uniform half into "varied". The copy writes the narrowed RGB, so that is what is classified.
struct HalfProbe {
    uint32_t samples;
    uint32_t zero;
    uint32_t varied;
    uint32_t same;       // destination == the converted source at that sample
    uint32_t differ;     // ... != it
    uint32_t firstRow;   // the first differing sample's row (absolute, 0..h-1)
    uint32_t firstCol;   // ... its column
    uint32_t firstMask;  // (got ^ want) of that sample: which channels/bytes differ
};

struct FrameProbe {
    uint32_t topValid;     // 1 when the top half had at least one row and was probed
    uint32_t bottomValid;  // ... the bottom half
    HalfProbe top, bottom;
};

// The 8 sample columns of a w-wide row: (w*(2j+1))/16, clamped under the source stride.
constexpr uint32_t probeCol(uint32_t w, uint32_t j, uint32_t strideWords) {
    uint32_t x = (w * (2u * j + 1u)) / 16u;
    return x < strideWords ? x : strideWords - 1u;
}
// The 8 sample rows of a half spanning rows [y0, y1): y0 + ((y1-y0)*(2i+1))/16.
constexpr uint32_t probeRow(uint32_t y0, uint32_t y1, uint32_t i) {
    return y0 + (((y1 - y0) * (2u * i + 1u)) / 16u);
}

// Samples one half [y0, y1) of src against the same positions in dst. `spr`/`dpr` are the source/destination
// pitches in words; the samples are always inside both because both strides cover w. `l10r` applies the same
// narrow the copy applies, so an equal comparison here means the copy's own conversion was consistent.
// Classification uses `want` (the copy's own output for this sample), so an l10r half is judged on the RGB the
// panel actually receives, and two samples that differ only in the dropped l10r bits count as the same colour.
inline HalfProbe probeHalf(const volatile uint32_t *src, const volatile uint32_t *dst,
                           uint32_t w, uint32_t y0, uint32_t y1, uint32_t spr, uint32_t dpr, bool l10r) {
    HalfProbe p{};
    if (y1 <= y0) return p;
    uint32_t firstRgb = 0;
    for (uint32_t i = 0; i < 8; i++) {
        const uint32_t y = probeRow(y0, y1, i);
        for (uint32_t j = 0; j < 8; j++) {
            const uint32_t x = probeCol(w, j, spr);
            const uint32_t s = src[(uint64_t)y * spr + x];
            const uint32_t want = probeExpected(s, l10r);       // the copy's output for this sample
            const uint32_t got = dst[(uint64_t)y * dpr + x];
            const uint32_t rgb = want & 0xffffffu;              // classify what the panel receives
            if (p.samples == 0) firstRgb = rgb;
            if (rgb == 0) p.zero++;
            if (rgb != firstRgb) p.varied++;
            if (got == want) p.same++;
            else {
                if (p.differ == 0) { p.firstRow = y; p.firstCol = x; p.firstMask = got ^ want; }
                p.differ++;
            }
            p.samples++;
        }
    }
    return p;
}

// Both halves of one frame. Call only for head 0 and only while the probe window is open. The split rounds UP,
// so an odd height gives the extra row to the top and a one-row frame has a top half and no bottom half -- every
// row belongs to exactly one half, and an empty half is reported as "not probed", never as "uniform".
inline FrameProbe probeFrame(const volatile uint32_t *src, const volatile uint32_t *dst,
                             uint32_t w, uint32_t h, uint32_t spr, uint32_t dpr, bool l10r) {
    FrameProbe f{};
    const uint32_t mid = (h + 1u) / 2u;
    if (mid) { f.top = probeHalf(src, dst, w, 0, mid, spr, dpr, l10r); f.topValid = 1; }
    if (h > mid) { f.bottom = probeHalf(src, dst, w, mid, h, spr, dpr, l10r); f.bottomValid = 1; }
    return f;
}

// A known-colour fixture: eight equal vertical bars over the RGB cube plus black and white, so a bar boundary
// lands inside the sampled grid on both a packed and a padded stride and an off-by-one half offset is visible.
// Index 0..7 -> 0x000000, 0xff0000, 0x00ff00, 0xffff00, 0x0000ff, 0xff00ff, 0x00ffff, 0xffffff (0xff alpha).
constexpr uint32_t probeColourBar(uint32_t x, uint32_t w) {
    const uint32_t bar = w ? (uint32_t)(((uint64_t)x * 8u) / w) : 0u;
    const uint32_t r = (bar & 1u) ? 0xffu : 0u, g = (bar & 2u) ? 0xffu : 0u, b = (bar & 4u) ? 0xffu : 0u;
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

// A half is "blank" when every sample's RGB is 0, "uniform" when none differs from the first, else "varied".
constexpr int probeClass(const HalfProbe &p) {
    if (p.samples == 0) return -1;
    if (p.zero == p.samples) return 0;
    if (p.varied == 0) return 1;
    return 2;
}

// The classification as it appears in a log line: the empty half is "absent", never "uniform".
constexpr const char *probeClassName(int cls) {
    return cls < 0 ? "absent" : cls == 0 ? "blank" : cls == 1 ? "uniform" : "varied";
}

// The source-vs-written comparison token: an unprobed half is "absent", a differing one "MISMATCH", else "equal".
constexpr const char *probeCompareName(uint32_t valid, uint32_t differ) {
    return !valid ? "absent" : differ ? "MISMATCH" : "equal";
}

} // namespace phx780m
#endif
