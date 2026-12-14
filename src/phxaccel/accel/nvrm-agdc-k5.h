/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#ifndef NVRM_AGDC_K5_H
#define NVRM_AGDC_K5_H
#include <stdint.h>

#define NVK5_CMD_LINKCONFIG   0x921u
#define NVK5_CMD_FBCAPEX      0x711u
#define NVK5_CAP_CSC          0x01u
#define NVK5_CAP_GAMMA        0x02u
#define NVK5_CAP_LINEARIZATION 0x04u
#define NVK5_CAP_PLANESCALER  0x10u
#define NVK5_CAP_CURSOR       0x8000u
#define NVK5_SCALER_FILTER_TYPE 4u     // Apple: ((~bit0 of [fb+0x71a]) & 1) << 2
#define NVK5_CSC_FORMAT_MASK  0x70007u // the format set this driver's plane already advertises
#define NVK5_GAMMA_MAX_SIZE   1u
#define NVK5_GAMMA_SCALED_TYPE 0x10u
// AGDC link depth encoding in NVAGDCTiming.bitsPerColorComponent (Item #47).
#define NVK5_BPC_8            0x0002u
#define NVK5_BPC_10           0x0004u
#define NVK5_TIMING_TAG       0x4b350001u
#define NVK5_TIMING_WORDS     13

enum { NVK5_T_TAG, NVK5_T_PCLK, NVK5_T_HVIS, NVK5_T_HSS, NVK5_T_HSE, NVK5_T_HTOT, NVK5_T_VVIS, NVK5_T_VSS, NVK5_T_VSE, NVK5_T_VTOT,
       NVK5_T_REFRESH_MHZ, NVK5_T_HSYNCPOS, NVK5_T_VSYNCPOS };

#pragma pack(push, 1)
struct NVAGDCTiming {
    uint32_t hScaledInset, vScaledInset, scalerFlags, hScaled, vScaled, signalConfig, signalLevels;
    uint64_t pixelClock, minPixelClock, maxPixelClock;
    uint32_t hActive, hBlanking, hSyncOffset, hSyncPulseWidth;
    uint32_t vActive, vBlanking, vSyncOffset, vSyncPulseWidth;
    uint32_t hBorderLeft, hBorderRight, vBorderTop, vBorderBottom;
    uint32_t hSyncConfig, hSyncLevel, vSyncConfig, vSyncLevel;
    uint32_t numLinks, vBlankingExtension;
    uint16_t pixelEncoding, bitsPerColorComponent, colorimetry, dynamicRange;
    uint16_t dscBitsPerPixel, dscSliceHeight, dscSliceWidth, field8a;
    uint8_t  tail[8];
};
struct NVAGDCLinkConfig {
    int32_t  id;
    int32_t  groupID;
    uint64_t flags;
    struct NVAGDCTiming timing;
    uint32_t port, stream;
    uint32_t state;
};
struct NVAGDCFBExtCap {
    uint32_t fbIndex, type, count;
    uint8_t  entry[8][0x32c];
};
#pragma pack(pop)
_Static_assert(sizeof(struct NVAGDCTiming) == 0x94, "AGDC timing is 0x94");
_Static_assert(sizeof(struct NVAGDCLinkConfig) == 0xb0, "AGDCLinkConfig_t is 0xb0");
_Static_assert(__builtin_offsetof(struct NVAGDCLinkConfig, port) == 0xa4, "stream address at +0xa4");
_Static_assert(sizeof(struct NVAGDCFBExtCap) == 0x196c, "AGDCFBGetExtendedCapability_t is 0x196c");

static inline void nvk5_zero(void *p, unsigned long n) { uint8_t *b = (uint8_t *)p; while (n--) *b++ = 0; }
static inline void nvk5_put32(uint8_t *e, unsigned off, uint32_t v) { e[off] = (uint8_t)v; e[off+1] = (uint8_t)(v >> 8); e[off+2] = (uint8_t)(v >> 16); e[off+3] = (uint8_t)(v >> 24); }
static inline void nvk5_put64(uint8_t *e, unsigned off, uint64_t v) { nvk5_put32(e, off, (uint32_t)v); nvk5_put32(e, off + 4, (uint32_t)(v >> 32)); }

static inline int nvk5_timing_bad(const uint32_t *t, unsigned long bytes)
{
    if (!t || bytes != NVK5_TIMING_WORDS * sizeof(uint32_t)) return 1;
    if (t[NVK5_T_TAG] != NVK5_TIMING_TAG) return 2;
    if (!t[NVK5_T_PCLK] || !t[NVK5_T_HVIS] || !t[NVK5_T_VVIS]) return 3;
    if (!(t[NVK5_T_HVIS] <= t[NVK5_T_HSS] && t[NVK5_T_HSS] < t[NVK5_T_HSE] && t[NVK5_T_HSE] <= t[NVK5_T_HTOT])) return 4;
    if (!(t[NVK5_T_VVIS] <= t[NVK5_T_VSS] && t[NVK5_T_VSS] < t[NVK5_T_VSE] && t[NVK5_T_VSE] <= t[NVK5_T_VTOT])) return 5;
    if (t[NVK5_T_HTOT] == t[NVK5_T_HVIS] || t[NVK5_T_VTOT] == t[NVK5_T_VVIS]) return 6;
    return 0;
}

static inline void nvk5_fill_link(struct NVAGDCLinkConfig *l, const uint32_t *t,
                                  uint16_t bpcEncoded)
{
    int32_t id = l->id; nvk5_zero(l, sizeof *l); l->id = id;
    l->groupID = -1;
    l->flags = 0x8 | 0x1 | 0x2;
    struct NVAGDCTiming *g = &l->timing;
    g->pixelClock = g->minPixelClock = g->maxPixelClock = t[NVK5_T_PCLK];
    g->hActive = t[NVK5_T_HVIS]; g->hBlanking = t[NVK5_T_HTOT] - t[NVK5_T_HVIS];
    g->hSyncOffset = t[NVK5_T_HSS] - t[NVK5_T_HVIS]; g->hSyncPulseWidth = t[NVK5_T_HSE] - t[NVK5_T_HSS];
    g->vActive = t[NVK5_T_VVIS]; g->vBlanking = t[NVK5_T_VTOT] - t[NVK5_T_VVIS];
    g->vSyncOffset = t[NVK5_T_VSS] - t[NVK5_T_VVIS]; g->vSyncPulseWidth = t[NVK5_T_VSE] - t[NVK5_T_VSS];
    g->hSyncConfig = t[NVK5_T_HSYNCPOS] ? 1 : 0; g->vSyncConfig = t[NVK5_T_VSYNCPOS] ? 1 : 0;
    g->numLinks = 1;
    g->pixelEncoding = 0x0001;
    g->bitsPerColorComponent = bpcEncoded;
    g->colorimetry = 0x0001;
    g->dynamicRange = 0x0001;
    l->port = 1; l->stream = 0;
    l->state = 1;
}
static inline void nvk5_fill_link_port(struct NVAGDCLinkConfig *l, const uint32_t *t,
                                       uint32_t port, uint16_t bpcEncoded)
{
    nvk5_fill_link(l, t, bpcEncoded); l->port = port;
}

static inline void nvk5_fill_planescaler(struct NVAGDCFBExtCap *c, const uint32_t *t)
{
    uint32_t idx = c->fbIndex, type = c->type; nvk5_zero(c, sizeof *c); c->fbIndex = idx; c->type = type;
    c->count = 1;
    uint8_t *e = c->entry[0]; uint32_t w = t[NVK5_T_HVIS], h = t[NVK5_T_VVIS];
    nvk5_put32(e, 0x000, 0x80004);
    nvk5_put32(e, 0x004, 0);
    nvk5_put32(e, 0x01c, 1);
    nvk5_put32(e, 0x024, h); nvk5_put32(e, 0x028, w); nvk5_put32(e, 0x02c, h); nvk5_put32(e, 0x030, w);
    nvk5_put32(e, 0x034, 0x70007);
    nvk5_put32(e, 0x038, NVK5_SCALER_FILTER_TYPE);
    nvk5_put32(e, 0x1a4, 1);
    nvk5_put32(e, 0x1ac, h); nvk5_put32(e, 0x1b0, w); nvk5_put32(e, 0x1b4, h); nvk5_put32(e, 0x1b8, w);
    nvk5_put32(e, 0x1bc, 0x70007);
    nvk5_put32(e, 0x1c0, NVK5_SCALER_FILTER_TYPE);
}

// ---- 0x711 capability classes: Candidate B precise A/B ---------------------------------------
//
// Apple answers five of IOPresentment's sixteen types: CSC 0x1, Gamma 0x2, Linearization 0x4,
// PlaneScaler 0x10 and Cursor 0x8000. This candidate answers only Gamma 0x2 and PlaneScaler 0x10,
// exactly as D0A9E97 answered them, and refuses CSC 0x1, Linearization 0x4, Cursor 0x8000,
// PipelineScaler 0x8 and every other type with 0xe00002c7 (NVK5_R_UNSUPPORTED). That narrows the
// 0x711 answer set to the scaler plus gamma as the single variable against the #29 display-sleep/
// wake residual. The builders below mirror the record Apple writes into the same 0x32c-byte entry
// (RCA §7.2); they use the zero-initialised reply and never touch the caller's type/fbIndex. Only
// nvk5_fill_gamma and nvk5_fill_planescaler are reachable; the CSC, Linearization and Cursor
// builders are kept for reference and are intentionally unused.
//
// Values Apple derives from the DC object have no PhxAccel equivalent and are synthesised:
//   * CSC  format mask 0x70007      — the same 8/10-bit set this driver's plane already reports;
//   * Gamma Type                    — native Type 0 matches the reply used in the bar-free trial.
//     A verified scaled mode exposes the recognized Type 0x10 used in the D4 handoff.
//     Both replies preserve one segment and MaximumSize 1, below SetPipeGamma's table threshold;
//   * Linearization table           — Apple's literal {0x10, 0x20}, two entries;
//   * Cursor feature(0x6)           — 0, leaving the entry's 0xe5 header alone.

static inline void nvk5_fill_csc(struct NVAGDCFBExtCap *c)
{
    uint32_t idx = c->fbIndex, type = c->type; nvk5_zero(c, sizeof *c); c->fbIndex = idx; c->type = type;
    c->count = 1;
    uint8_t *e = c->entry[0];
    nvk5_put32(e, 0x000, 0x00080005);
    nvk5_put64(e, 0x004, 1);
    nvk5_put64(e, 0x00c, 0x0000000800000000ull);
    nvk5_put32(e, 0x014, 0);
    nvk5_put64(e, 0x018, 0);
    nvk5_put32(e, 0x020, NVK5_CSC_FORMAT_MASK);
    nvk5_put32(e, 0x024, 0xbf800000u);   // -1.0f
    nvk5_put32(e, 0x028, 0x3f800000u);   // +1.0f
}

static inline void nvk5_fill_gamma(struct NVAGDCFBExtCap *c, int verifiedScaledMode)
{
    uint32_t idx = c->fbIndex, type = c->type; nvk5_zero(c, sizeof *c); c->fbIndex = idx; c->type = type;
    c->count = 1;
    uint8_t *e = c->entry[0];
    nvk5_put32(e, 0x000, 0x00088005);
    nvk5_put64(e, 0x004, 1);
    nvk5_put32(e, 0x010, verifiedScaledMode ? NVK5_GAMMA_SCALED_TYPE : 0u);
    nvk5_put32(e, 0x014, 0);
    nvk5_put32(e, 0x020, 0);             // 0.0f
    nvk5_put32(e, 0x024, 0x3f800000u);   // 1.0f: identity, as Apple's own entry
    nvk5_put64(e, 0x028, NVK5_GAMMA_MAX_SIZE);
}

static inline void nvk5_fill_linearization(struct NVAGDCFBExtCap *c)
{
    uint32_t idx = c->fbIndex, type = c->type; nvk5_zero(c, sizeof *c); c->fbIndex = idx; c->type = type;
    c->count = 2;
    static const uint32_t table[2] = { 0x10u, 0x20u };
    for (unsigned i = 0; i < 2; i++) {
        uint8_t *e = c->entry[i];
        nvk5_put32(e, 0x000, 0x00080005);
        nvk5_put64(e, 0x004, 1);
        nvk5_put64(e, 0x00c, 0x0000000100000000ull);
        nvk5_put32(e, 0x014, 0);
        nvk5_put64(e, 0x018, table[i]);  // | [fb+0x2e798], base synthesised 0
        nvk5_put32(e, 0x020, 0);         // 0.0f
        nvk5_put32(e, 0x024, 0x3f800000u);// 1.0f
        nvk5_put64(e, 0x028, 1);
    }
}

static inline void nvk5_fill_cursor(struct NVAGDCFBExtCap *c)
{
    uint32_t idx = c->fbIndex, type = c->type; nvk5_zero(c, sizeof *c); c->fbIndex = idx; c->type = type;
    c->count = 1;
    uint8_t *e = c->entry[0];
    nvk5_put32(e, 0x000, 0xe5);          // +0x04..+0x2b zero
    nvk5_put32(e, 0x014, 0);             // feature(0x6)
    nvk5_put32(e, 0x018, 0);             // feature(0x6)
}

// ---- Scaled modes (0x921 / 0x711 post-fill) --------------------------------------------------
//
// A native reply is built exactly as before (`nvk5_fill_link` / `nvk5_fill_planescaler`); the
// helpers below only run for the one scaled geometry whose DCN transaction is verified, and they
// touch only the fields IOPresentment/CoreDisplay read for scaling. Everything else about the
// reply stays byte-identical, so a native boot is indistinguishable from the live build.

// 0x921 NVAGDCTiming: the panel raster stays hActive/vActive; the desktop backing goes into
// hScaled/vScaled (what IOFramebuffer reports as horizontalScaled/verticalScaled and what
// CoreDisplay's IOPCapabilities::GetEndpointSize() turns into the pipe's endpoint). The scaler
// fills the raster exactly, so stretch-to-fit is the only truthful flag.
static inline void nvk5_link_apply_scaled(struct NVAGDCLinkConfig *l, uint32_t w, uint32_t h)
{
    if (!l || !w || !h || (w == l->timing.hActive && h == l->timing.vActive)) return;
    struct NVAGDCTiming *g = &l->timing;
    g->hScaledInset = 0; g->vScaledInset = 0;
    g->hScaled = w; g->vScaled = h;
    g->scalerFlags = 0x1u;   // kScaleStretchToFit
}

// 0x711 plane-scaler capability: one supported source-size range.
//
// IOPPresentment reads each 0x32C entry as two descriptor arrays (count at +0x1C / +0x1A4,
// entries at +0x24 / +0x1AC stride 0x20). For each 0x20 entry it applies `pshufd $0xb1`
// (0x7ff8159979f0 / 0x7ff815997af3) to the first four dwords, producing CoreDisplay's
// {Width, Height, MaxWidth, MaxHeight}. CoreDisplay's SupportsDownscalingToEndpointE
// (0x7ff805359ffe) then requires Width <= req <= MaxWidth and Height <= req <= MaxHeight, so
// Width/Height are the MINIMUM supported scaler size and MaxWidth/MaxHeight the MAXIMUM. A bare
// source->destination order inverts that interval for a downscale (min > max -> empty range), and
// CoreDisplay then silently keeps compositor scaling. The entry header carries the source subregion
// at +0x0C..+0x18 in {x, y, height, width} order (converted to a {x,y,w,h} rect at 0x7ff815997893,
// which swaps the last two) and a float frame period at +0x08 ("NonAtomicApplicationPeriod",
// 0x7ff815997843).
//
// `nvk5_fill_planescaler` already writes a raster -> raster plane (min == max) with format mask
// 0x70007; this helper rewrites the two descriptor pairs and the header for the scaled geometry.
static inline void nvk5_planescaler_apply_scaled(struct NVAGDCFBExtCap *c,
                                                 uint32_t srcW, uint32_t srcH,
                                                 uint32_t dstW, uint32_t dstH,
                                                 uint32_t refreshMilliHz)
{
    if (!c || !srcW || !srcH || !dstW || !dstH) return;
    if (srcW == dstW && srcH == dstH) return;
    uint8_t *e = c->entry[0];
    // Minimum/maximum supported source sizes. "Width/Height" in the consumer are the minimum
    // (the raster, for a downscale) and "MaxWidth/MaxHeight" the maximum (the backing); see the
    // comment above. Ordering min-first keeps min <= max for both down- and up-scaling, so
    // SupportsDownscalingToEndpointE's interval is never empty.
    const uint32_t minW = dstW < srcW ? dstW : srcW;
    const uint32_t maxW = dstW < srcW ? srcW : dstW;
    const uint32_t minH = dstH < srcH ? dstH : srcH;
    const uint32_t maxH = dstH < srcH ? srcH : dstH;
    // Raw {minH, minW, maxH, maxW}; pshufd $0xb1 -> {minW, minH, maxW, maxH}.
    nvk5_put32(e, 0x024, minH); nvk5_put32(e, 0x028, minW);
    nvk5_put32(e, 0x02c, maxH); nvk5_put32(e, 0x030, maxW);
    nvk5_put32(e, 0x1ac, minH); nvk5_put32(e, 0x1b0, minW);
    nvk5_put32(e, 0x1b4, maxH); nvk5_put32(e, 0x1b8, maxW);
    // SourceSubRegion, raw {x, y, height, width}.
    nvk5_put32(e, 0x00c, 0); nvk5_put32(e, 0x010, 0);
    nvk5_put32(e, 0x014, srcH); nvk5_put32(e, 0x018, srcW);
    // NonAtomicApplicationPeriod: the frame period in milliseconds, IEEE-754 binary32.
    if (refreshMilliHz) {
        union { float f; uint32_t u; } period;
        period.f = 1000000.0f / (float)refreshMilliHz;
        nvk5_put32(e, 0x008, period.u);
    }
}

#define NVK5_R_UNSUPPORTED  0
#define NVK5_R_LINK         1
#define NVK5_R_CAPS         2
#define NVK5_R_BADARG     (-1)
#define NVK5_R_NOTFOUND   (-2)
struct nvk5_head { const uint32_t *t; unsigned long tBytes; int verifiedScaledMode; uint16_t bitsPerColorComponent; };
static inline int nvk5_answer_heads(unsigned cmd, const void *in, unsigned long inSize, void *out, unsigned long outSize,
                                    const struct nvk5_head *h, unsigned nh, int *why, int32_t *idxOut)
{
    *idxOut = -1;
    if (cmd != NVK5_CMD_LINKCONFIG && cmd != NVK5_CMD_FBCAPEX) return NVK5_R_UNSUPPORTED;
    const int link = cmd == NVK5_CMD_LINKCONFIG;
    const unsigned long want = link ? sizeof(struct NVAGDCLinkConfig) : sizeof(struct NVAGDCFBExtCap);
    if (!out || outSize != want) { *why = link ? 0x10 : 0x20; return NVK5_R_BADARG; }
    if (!in || inSize != want) { *why = link ? 0x12 : 0x22; return NVK5_R_BADARG; }
    if (in != out) {
        const uint8_t *s = (const uint8_t *)in; uint8_t *d = (uint8_t *)out; unsigned long n = want;
        if (d < s) while (n--) *d++ = *s++; else while (n--) d[n] = s[n];
    }
    uint32_t idx = link ? (uint32_t)((struct NVAGDCLinkConfig *)out)->id : ((struct NVAGDCFBExtCap *)out)->fbIndex;
    *idxOut = (int32_t)idx;
    const uint32_t capType = link ? 0u : ((struct NVAGDCFBExtCap *)out)->type;
    if (!link && capType != NVK5_CAP_GAMMA && capType != NVK5_CAP_PLANESCALER)
        return NVK5_R_UNSUPPORTED;       // Candidate B: answer only Gamma 0x2 + PlaneScaler 0x10
    if (idx >= nh) { *why = link ? 0x11 : 0x21; return NVK5_R_BADARG; }
    const uint32_t *t = h[idx].t;
    int bad = t ? nvk5_timing_bad(t, h[idx].tBytes) : 0x31;
    if (bad) { *why = bad; return NVK5_R_NOTFOUND; }
    if (link) { nvk5_fill_link_port((struct NVAGDCLinkConfig *)out, t, 1u + idx,
                                    h[idx].bitsPerColorComponent ? h[idx].bitsPerColorComponent : NVK5_BPC_8);
                return NVK5_R_LINK; }
    struct NVAGDCFBExtCap *c = (struct NVAGDCFBExtCap *)out;
    switch (capType) {
    case NVK5_CAP_GAMMA:         nvk5_fill_gamma(c, h[idx].verifiedScaledMode); break;
    default:                     nvk5_fill_planescaler(c, t); break;
    }
    return NVK5_R_CAPS;
}
static inline int nvk5_answer(unsigned cmd, const void *in, unsigned long inSize, void *out, unsigned long outSize,
                              const uint32_t *t, unsigned long tBytes, int *why)
{
    struct nvk5_head h0 = { t, tBytes, 0, NVK5_BPC_8 }; int32_t idx;
    return nvk5_answer_heads(cmd, in, inSize, out, outSize, &h0, 1, why, &idx);
}
#endif
