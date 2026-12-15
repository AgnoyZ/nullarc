// phx_hidpi_modes.h: the finite HiDPI mode set for a fixed internal panel, and the macOS
// IOFramebuffer mode contract it has to satisfy.
//
// The panel's physical timing never changes: the DCN pipe keeps scanning the timing the firmware
// lit (2560x1600 on this machine). What changes per mode is the desktop the compositor renders
// into -- the "backing" -- and the logical "looks like" size macOS derives from it. Three sizes
// must not be conflated (NVIDIA NVKMS separates the first two the same way):
//
//   logical points      what System Settings/AppKit call the size (e.g. 1280x800)
//   desktop backing     pixels WindowServer renders (e.g. 2560x1600), getPixelInformation
//   physical scanout    pixels the display engine fetches per line = the panel raster (2560x1600)
//
// On macOS a mode is HiDPI when its IODisplayModeInformation carries
// kDisplayModeValidForHiResFlag: the system then treats the mode at density 2.0, so the logical
// size is half the backing (NullMoth nvrm-fb.cpp getInformationForDisplayMode, GitHub issue #354:
// without the flag "the system treats the mode as density 1, so logical size equals backing
// size"). nominalWidth/Height therefore carry the *backing* size, not the point size, exactly as
// NullMoth reports horizontalScaled/horizontalActive.
//
// A mode whose backing equals the raster (exact 2x) needs no scaling and is presented by the
// existing copy/zero-copy path unchanged. A mode whose backing differs from the raster needs the
// DCN 3.1.4 DSCL scaler; until that path is programmed and verified on hardware such candidates
// are refused with a reason and never registered ("do not register a mode we cannot present").
//
// No IOKit, no allocation, no MMIO: this header is pure and is exercised by host tests.
#pragma once
#include <stdint.h>
#include "phx_drr_refresh.h"

namespace phx {
namespace hidpi {

inline constexpr uint32_t kMaxModes = 16;
inline constexpr uint32_t kMaxDimension = 16384;   // DCN 3.1.4 active extents are 14 bits
inline constexpr uint32_t kPitchAlignment = 256;   // NullMoth fPitchAlign for scalable desktops
// Mode IDs live in the driver-defined range 1..0x7fffffff (IOFramebuffer.h getDisplayModes).
inline constexpr int32_t kNativeModeId = 1;          // IODisplayModeID is SInt32
inline constexpr int32_t kExact2xModeId = 2;
inline constexpr int32_t kCandidateModeIdBase = 0x100;   // mode IDs for scaled desktops
// Item #81: when debug.phxfb_drr is enabled, every legacy mode has a deterministic 60 Hz
// twin in the same ID space with bit 30 set (e.g. 0x1 -> 0x40000001, 0x102 -> 0x40000102).
// With the gate off no twin exists and the legacy mode table is unchanged.
inline constexpr int32_t kSecondaryRefreshIdFlag = 0x40000000;
inline constexpr uint32_t kMaxRefreshOptions = 2;

// DCN 3.1.4 DSCL architectural ratio range (dcn_3_1_4_offset.h DSCL0_*). The exact tap and
// bandwidth limits are set by the line-buffer/tap calculation that has not been hardware-verified
// here, so the model only rejects ratios outside this wide architectural bound.
inline constexpr uint32_t kMaxDownscaleNum = 4;   // backing >= raster / 4
inline constexpr uint32_t kMaxUpscaleNum = 4;     // backing <= raster * 4

// IOGraphicsTypes.h values used by validateDetailedTiming. Kept here so the model stays
// IOKit-free and the production callback maps its struct into these fields.
inline constexpr uint32_t kDigitalSignal = 0x00000001;        // kIODigitalSignal
inline constexpr uint32_t kSyncPositivePolarity = 0x00000001; // kIOSyncPositivePolarity
inline constexpr uint32_t kScaleStretchToFit = 0x00000001;    // kIOScaleStretchToFit
inline constexpr uint32_t kScaleRotateMask = 0x000000f0;      // kIOScaleRotateFlags
inline constexpr uint32_t kScaleSwapAxes = 0x00000010;        // kIOScaleSwapAxes
inline constexpr uint32_t kScaleInvertX = 0x00000020;         // kIOScaleInvertX
inline constexpr uint32_t kScaleInvertY = 0x00000040;         // kIOScaleInvertY

// The candidates are 16:10, matching this panel. Each entry is the logical point size; the
// backing is twice it at density 2.0. Only presentable ones are registered.
struct Candidate { uint32_t pointsW, pointsH; };
inline constexpr Candidate kHiDpiCandidates[] = {
    { 1440, 900 },    // backing 2880x1800 -- the above-native case the task asks to prove
    { 1600, 1000 },   // backing 3200x2000
    { 1152, 720 },    // backing 2304x1440
    { 1024, 640 },    // backing 2048x1280
};
inline constexpr uint32_t kHiDpiCandidateCount = sizeof(kHiDpiCandidates) / sizeof(kHiDpiCandidates[0]);
inline constexpr uint32_t kHiDpiScale = 2;   // density 2.0

enum Refusal : int {
    kNone = 0,
    kNoPanel,
    kBadRaster,
    kBadDescriptor,
    kBackingTooLarge,
    kPitchTooLarge,
    kOverflow,
    kNonUniformAspect,
    kUnsupportedRatio,
    kScalerUnavailable,
    kNotRegistered,
    kDepth,
    kAperture,
    // validateDetailedTiming refusals
    kEmptyTiming,
    kSingleAxis,
    kInset,
    kBorder,
    kScalerFlag,
    kSignal,
    kClock,
    kRefreshMismatch,
    kTimingMismatch,
};

struct PanelInfo {
    uint32_t rasterW = 0, rasterH = 0;   // physical timing active area
    uint32_t rowBytes = 0;               // firmware scanout row pitch (what the pipe fetches)
    uint32_t refreshMilliHz = 0;
    uint64_t pixelClock = 0;             // panel timing clock in Hz, 0 = unknown
    bool detailedTiming = false;         // decodePanelTiming validated the OTG registers
    // Full panel timing, from the OTG registers when detailedTiming is true (totals are also
    // known from measureRefresh when the sync details are not). A detailed timing that differs
    // here would need the display pipe reprogrammed, which this framebuffer never does.
    uint32_t hTotal = 0, vTotal = 0;
    uint32_t hSyncOffset = 0, hSyncWidth = 0, vSyncOffset = 0, vSyncWidth = 0;
    bool hPositive = false, vPositive = false;
    // Item #81: additional vertical totals the same fixed pixel clock/hTotal/sync structure
    // may be switched to through OTG0 DRR (60 Hz -> vTotal 3388 on this panel). Populated
    // only while debug.phxfb_drr is enabled and the panel timing supports the exact rate.
    phx::drr::RefreshOption refreshOptions[kMaxRefreshOptions] = {};
    uint32_t refreshOptionCount = 0;
};

struct Limits {
    uint32_t maxDimension = kMaxDimension;
    uint32_t maxPitchBytes = kMaxDimension * 4u;
    // Largest backing the presentation path can scan out: the zero-copy aperture and the
    // accelerator's VRAM budget are both bounded, so a backing that does not fit is refused.
    uint64_t maxBackingBytes = 0;
    bool scalerAvailable = false;        // true only with a programmed, hardware-verified DSCL path
    // The one scaled backing whose DCN DSCL plan is verified end to end (2880x1800 on this
    // panel). A detailed timing for any other scaled geometry is refused in validateTiming so
    // the OS keeps compositor scaling for those modes instead of handing the pipe a surface the
    // transaction cannot scan. 0 = no frozen geometry (registered modes are unaffected; they
    // are filtered by the scaler availability and ratio bounds above).
    uint32_t provenScaledW = 0, provenScaledH = 0;
};

struct ModeEntry {
    int32_t id = 0;
    uint32_t backingW = 0, backingH = 0;   // desktop pixels (WindowServer renders these)
    uint32_t rasterW = 0, rasterH = 0;     // physical timing active pixels
    uint32_t pitch = 0;                    // backing row pitch in bytes
    bool hiRes = false;                    // kDisplayModeValidForHiResFlag: macOS density 2.0
    bool scaled = false;                   // backing != raster: needs the display scaler
    bool native = false;                   // kDisplayModeNativeFlag
    bool preferred = false;                // kDisplayModeDefaultFlag
    bool presentable = false;              // this build can actually scan it out
    // Item #81: per-mode refresh and OTG vertical total. Both stay 0 with debug.phxfb_drr
    // off, so the legacy mode table is byte-identical; with it on, primary modes carry the
    // measured panel rate/total and the 60 Hz twins carry 60000/corresponding vTotal.
    uint32_t refreshMilliHz = 0;
    uint32_t vTotal = 0;
};

struct ModeSet {
    ModeEntry mode[kMaxModes] = {};
    uint32_t count = 0;
    uint32_t current = 0;      // index into mode[] of the mode on the head
    uint32_t startup = 0;      // index of the mode requested for startup
    bool scalerAvailable = false;
    uint32_t refused = 0;      // candidates examined but not registered
    Refusal lastRefusal = kNone;
};

inline uint64_t mulSat(uint64_t a, uint64_t b) {
    return (a && b > UINT64_MAX / a) ? UINT64_MAX : a * b;
}

inline bool alignPitch(uint32_t width, uint32_t &pitchOut) {
    if (!width) return false;
    const uint64_t bytes = static_cast<uint64_t>(width) * 4ull;
    const uint64_t aligned = (bytes + kPitchAlignment - 1ull) & ~static_cast<uint64_t>(kPitchAlignment - 1ull);
    if (aligned > UINT32_MAX) return false;
    pitchOut = static_cast<uint32_t>(aligned);
    return true;
}

// --- Scaled aperture placement (BAR-relative) ------------------------------------------------
//
// The firmware owns the low part of the GPU's BAR window: the console framebuffer [0,0xFA0000),
// the PSP ring at 0x1100000, the SMU DPM table page at 0x1200000 and the PSP TMR
// [0x1400000,0x2400000). A scaled desktop (a 2880x1800 or 3200x2000 backing) does NOT fit the
// console aperture, and extending it from offset 0 would map the PSP ring, the SMU table and the
// TMR as writable framebuffer memory. The scaled backing therefore lives in the one high window
// nothing in the live bring-up owns: [0x05000000,0x08000000), between fw_buf
// [0x04000000,0x05000000) and the build34 TMR [0x08000000,0x0C000000).
//
// The slice is one fixed size (the largest registered backing, 1600x1000@2x pitch 12800) so
// IOFBMemorySize is identical for every scaled mode; 0x100's 20,736,000 bytes fit inside it.
inline constexpr uint64_t kScaledApertureOffset = 0x05000000ull;
inline constexpr uint64_t kScaledApertureEnd    = 0x08000000ull;   // exclusive window bound
inline constexpr uint64_t kScaledApertureBytes  = 25600000ull;     // 3200x2000, pitch 12800

struct MemRange { uint64_t first, last; };   // inclusive, BAR-relative

// Everything the live bring-up or a userspace decode tool owns inside the BAR. Kept here so the
// aperture choice is checked against the same table the tests assert, not against a comment.
inline constexpr MemRange kFirmwareRanges[] = {
    { 0x0000000, 0x0FA0000 - 1 },   // console framebuffer (phx-fb-phys)
    { 0x1100000, 0x110D400 - 1 },   // PSP ring + cmd + fence
    { 0x1200000, 0x1201000 - 1 },   // SMU DPM table page
    { 0x1400000, 0x2400000 - 1 },   // PSP TMR (mesboot's SDMA ring sits inside)
    { 0x2400000, 0x2441000 - 1 },   // GART PTE table + zero page
    { 0x2500000, 0x2580500 - 1 },   // KIQ/MES/MEC/compute/gfx rings, WB, MQD, EOP, fences
    { 0x4000000, 0x5000000 - 1 },   // fw_buf
    { 0x8000000, 0xC000000 - 1 },   // build34 TMR
    { 0xC400000, 0xC4A2000 - 1 },   // VCN windows
    { 0xC500000, 0xE500000 - 1 },   // VCN decode arena (32 MiB default)
    { 0x10000000, 0x14000000 - 1 }, // PhxUmaPool pilot window
};

// True when [offset, offset+bytes) lies strictly inside the BAR and touches nothing in
// kFirmwareRanges. Saturating: an empty, wrapped or zero-length span is never clear.
inline bool apertureClear(uint64_t offset, uint64_t bytes) {
    if (!bytes) return false;
    const uint64_t last = offset + bytes - 1;
    if (last < offset) return false;
    for (const MemRange &r : kFirmwareRanges)
        if (offset <= r.last && r.first <= last) return false;
    return true;
}

struct ApertureSpan {
    uint64_t offset = 0;    // BAR-relative byte offset (0 = the console aperture)
    uint64_t bytes = 0;     // length handed to IOFramebuffer as getApertureRange/getVRAMRange
    bool scaled = false;    // true only for the disjoint scaled slice
    bool refused = false;   // a scaled slice was wanted but the BAR/window could not hold it
};

// Choose the system aperture for the selected mode.
//   rasterBytes   the console/raster span (fRowBytes * fHeight), 16,384,000 on this panel
//   backingBytes  pitch * backingH of the mode being reported
//   scaledArmed   the opt-in gate (trial + verified scaler path + a ready producer)
//   barBytes      length of the BAR that holds the console
// A backing that fits the raster span keeps the live aperture byte for byte. Only a larger
// backing with the trial armed gets the disjoint slice, and only when the slice is entirely
// inside the safe window and the BAR; otherwise the raster aperture is returned and `refused`
// records that the scaled request could not be honoured.
inline ApertureSpan apertureSpan(uint64_t rasterBytes, uint64_t backingBytes, bool scaledArmed,
                                 uint64_t barBytes) {
    ApertureSpan s;
    if (!rasterBytes) { s.refused = true; return s; }
    if (!scaledArmed || backingBytes <= rasterBytes) { s.bytes = rasterBytes; return s; }
    if (!backingBytes || backingBytes > kScaledApertureBytes ||
        kScaledApertureBytes > kScaledApertureEnd - kScaledApertureOffset ||
        !apertureClear(kScaledApertureOffset, kScaledApertureBytes)) {
        s.bytes = rasterBytes; s.refused = true; return s;
    }
    const uint64_t end = kScaledApertureOffset + kScaledApertureBytes;
    if (!barBytes || end > barBytes) { s.bytes = rasterBytes; s.refused = true; return s; }
    s.offset = kScaledApertureOffset; s.bytes = kScaledApertureBytes; s.scaled = true;
    return s;
}

// Cross-multiplied exact aspect comparison: both axes must scale by the same rational factor, so
// a mismatched pair (e.g. 1440x810 over a 16:10 panel) never reaches the scaler.
inline bool uniformAspect(uint32_t backingW, uint32_t backingH, uint32_t rasterW, uint32_t rasterH) {
    if (!backingW || !backingH || !rasterW || !rasterH) return false;
    return static_cast<uint64_t>(backingW) * rasterH == static_cast<uint64_t>(backingH) * rasterW;
}

inline bool ratioSupported(uint32_t backingW, uint32_t backingH, uint32_t rasterW, uint32_t rasterH) {
    if (backingW == rasterW && backingH == rasterH) return true;   // exact 2x / native: no scaling
    if (!backingW || !backingH || !rasterW || !rasterH) return false;
    // backing >= raster / kMaxDownscaleNum and backing <= raster * kMaxUpscaleNum
    if (static_cast<uint64_t>(backingW) * kMaxDownscaleNum < rasterW) return false;
    if (static_cast<uint64_t>(backingH) * kMaxDownscaleNum < rasterH) return false;
    if (static_cast<uint64_t>(backingW) > static_cast<uint64_t>(rasterW) * kMaxUpscaleNum) return false;
    if (static_cast<uint64_t>(backingH) > static_cast<uint64_t>(rasterH) * kMaxUpscaleNum) return false;
    return true;
}

inline bool validBacking(uint32_t backingW, uint32_t backingH, uint32_t pitch,
                         const Limits &limits, Refusal &why) {
    why = kNone;
    if (!backingW || !backingH) { why = kBadRaster; return false; }
    if (backingW > limits.maxDimension || backingH > limits.maxDimension) { why = kBackingTooLarge; return false; }
    if (pitch < static_cast<uint64_t>(backingW) * 4ull) { why = kPitchTooLarge; return false; }
    if (limits.maxPitchBytes && pitch > limits.maxPitchBytes) { why = kPitchTooLarge; return false; }
    const uint64_t bytes = mulSat(pitch, backingH);
    if (!bytes || bytes == UINT64_MAX) { why = kOverflow; return false; }
    if (limits.maxBackingBytes && bytes > limits.maxBackingBytes) { why = kBackingTooLarge; return false; }
    return true;
}

// Decide whether the presentation path can put this entry on the panel.
inline bool presentable(const ModeEntry &e, const Limits &limits, Refusal &why) {
    why = kNone;
    if (!e.id) { why = kNotRegistered; return false; }
    if (e.scaled) {
        if (!limits.scalerAvailable) { why = kScalerUnavailable; return false; }
        if (!uniformAspect(e.backingW, e.backingH, e.rasterW, e.rasterH)) { why = kNonUniformAspect; return false; }
        if (!ratioSupported(e.backingW, e.backingH, e.rasterW, e.rasterH)) { why = kUnsupportedRatio; return false; }
    } else if (e.backingW != e.rasterW || e.backingH != e.rasterH) {
        // Only exact-equal backing may skip the scaler.
        why = kUnsupportedRatio; return false;
    }
    return validBacking(e.backingW, e.backingH, e.pitch, limits, why);
}

inline bool addMode(ModeSet &set, const Limits &limits, const ModeEntry &candidate) {
    if (set.count >= kMaxModes) return false;
    Refusal why = kNone;
    if (!presentable(candidate, limits, why)) {
        ++set.refused;
        set.lastRefusal = why;
        return false;
    }
    ModeEntry e = candidate;
    e.presentable = true;
    set.mode[set.count++] = e;
    return true;
}

inline int indexOf(const ModeSet &set, int32_t id) {
    for (uint32_t i = 0; i < set.count; ++i)
        if (set.mode[i].id == id) return static_cast<int>(i);
    return -1;
}

inline const ModeEntry *find(const ModeSet &set, int32_t id) {
    const int index = indexOf(set, id);
    return index < 0 ? nullptr : &set.mode[index];
}

// Switch to a mode by ID. On refusal the last good mode stays current.
inline bool select(ModeSet &set, int32_t id, const Limits &limits, Refusal &why) {
    const int index = indexOf(set, id);
    if (index < 0) { why = kNotRegistered; return false; }
    if (!presentable(set.mode[index], limits, why)) return false;
    set.current = static_cast<uint32_t>(index);
    why = kNone;
    return true;
}

// Build the finite set. Native first; the exact-2x HiDPI mode next; scaled desktops last, each
// kept only if the presentation path can scan it out. With multiRefreshRequested (Item #81
// debug.phxfb_drr) the same set also gets deterministic 60 Hz twins; the legacy call keeps
// every pre-existing field exactly as it was.
inline void addSecondaryRefreshModes(const PanelInfo &panel, const Limits &limits, ModeSet &set) {
    const uint32_t altRefresh = phx::drr::kSecondaryRefreshMilliHz;
    if (!panel.refreshMilliHz || panel.refreshMilliHz == altRefresh) return;
    uint32_t altVTotal = 0;
    for (uint32_t i = 0; i < panel.refreshOptionCount && i < kMaxRefreshOptions; ++i) {
        if (panel.refreshOptions[i].refreshMilliHz == altRefresh) {
            altVTotal = panel.refreshOptions[i].vTotal;
            break;
        }
    }
    if (!altVTotal) {
        if (!phx::drr::vTotalForRefresh(panel.pixelClock, panel.hTotal, altRefresh, altVTotal) ||
            !phx::drr::vTotalValid(altVTotal, panel.rasterH))
            return;
    }
    const uint32_t primaryCount = set.count;
    for (uint32_t i = 0; i < primaryCount; ++i) {
        if (set.mode[i].id & kSecondaryRefreshIdFlag) continue;
        set.mode[i].refreshMilliHz = panel.refreshMilliHz;
        set.mode[i].vTotal = panel.vTotal;
    }
    for (uint32_t i = 0; i < primaryCount; ++i) {
        if (set.mode[i].id & kSecondaryRefreshIdFlag) continue;
        ModeEntry m = set.mode[i];
        m.id = set.mode[i].id | kSecondaryRefreshIdFlag;
        m.refreshMilliHz = altRefresh;
        m.vTotal = altVTotal;
        m.native = false;
        m.preferred = false;
        (void)addMode(set, limits, m);   // a refusal is counted in set.refused/lastRefusal
    }
}

inline bool build(const PanelInfo &panel, const Limits &limits, bool hiResRequested,
                  bool multiRefreshRequested, ModeSet &set) {
    set = ModeSet{};
    set.scalerAvailable = limits.scalerAvailable;
    if (!panel.rasterW || !panel.rasterH || !panel.rowBytes) {
        set.lastRefusal = kNoPanel;
        return false;
    }
    ModeEntry native{};
    native.id = kNativeModeId;
    native.backingW = native.rasterW = panel.rasterW;
    native.backingH = native.rasterH = panel.rasterH;
    native.pitch = panel.rowBytes;
    native.hiRes = false;
    native.scaled = false;
    native.native = !hiResRequested;
    native.preferred = !hiResRequested;
    if (!addMode(set, limits, native)) {
        set.count = 0;
        return false;
    }
    if (!hiResRequested) {
        set.current = set.startup = 0;
        if (multiRefreshRequested) addSecondaryRefreshModes(panel, limits, set);
        return true;
    }
    // Exact 2x: the panel raster is the backing, so the existing copy path presents it with no
    // scaler. macOS derives the logical 1280x800 from the HiRes flag and half the backing.
    ModeEntry exact{};
    exact.id = kExact2xModeId;
    exact.backingW = exact.rasterW = panel.rasterW;
    exact.backingH = exact.rasterH = panel.rasterH;
    exact.pitch = panel.rowBytes;
    exact.hiRes = true;
    exact.scaled = false;
    exact.native = true;
    exact.preferred = true;
    if (!addMode(set, limits, exact)) {
        set.current = set.startup = 0;
        if (multiRefreshRequested) addSecondaryRefreshModes(panel, limits, set);
        return true;   // the native mode alone remains a usable set
    }
    set.mode[0].native = set.mode[0].preferred = false;
    // Both modes scan the same backing, so the pipe is already showing this mode's pixels. The
    // HiDPI interpretation is the default while opted in: the live panel is a 1280x800-point
    // desktop at density 2.0, not a 2560x1600-point one. A switch to the 1x mode stays possible.
    set.current = set.startup = 1;
    int32_t nextId = kCandidateModeIdBase;
    for (uint32_t i = 0; i < kHiDpiCandidateCount && set.count < kMaxModes; ++i) {
        uint32_t bw = 0, bh = 0;
        if (kHiDpiCandidates[i].pointsW > UINT32_MAX / kHiDpiScale ||
            kHiDpiCandidates[i].pointsH > UINT32_MAX / kHiDpiScale) { ++set.refused; set.lastRefusal = kOverflow; continue; }
        bw = kHiDpiCandidates[i].pointsW * kHiDpiScale;
        bh = kHiDpiCandidates[i].pointsH * kHiDpiScale;
        uint32_t pitch = 0;
        ModeEntry e{};
        e.id = nextId++;
        e.rasterW = panel.rasterW; e.rasterH = panel.rasterH;
        e.backingW = bw; e.backingH = bh;
        e.hiRes = true;
        e.scaled = !(bw == panel.rasterW && bh == panel.rasterH);
        if (!alignPitch(bw, pitch)) { ++set.refused; set.lastRefusal = kPitchTooLarge; continue; }
        e.pitch = pitch;
        (void)addMode(set, limits, e);   // a refusal is counted in set.refused/lastRefusal
    }
    if (multiRefreshRequested) addSecondaryRefreshModes(panel, limits, set);
    return true;
}

inline bool build(const PanelInfo &panel, const Limits &limits, bool hiResRequested, ModeSet &set) {
    return build(panel, limits, hiResRequested, false, set);
}

// A detailed timing offered by macOS through validateDetailedTiming. This framebuffer never
// reprograms the display pipe: the panel keeps the timing the firmware lit, so a timing is
// acceptable only when it describes exactly that raster and blanking/sync structure, with a
// backing the presentation path can scan out. A single non-zero scaled axis is malformed
// (NullMoth's NMIntelFB rejects it the same way); insets, borders and rotation are not
// implemented at all.
struct TimingDescriptor {
    uint32_t hActive = 0, vActive = 0;
    uint32_t hBlank = 0, vBlank = 0;
    uint32_t hSyncOffset = 0, hSyncWidth = 0, vSyncOffset = 0, vSyncWidth = 0;
    uint32_t hScaled = 0, vScaled = 0;           // 0 = not scaled
    uint32_t hScaledInset = 0, vScaledInset = 0;
    uint32_t hBorder = 0, vBorder = 0;           // widest of left/right, top/bottom
    uint32_t scalerFlags = 0;
    uint32_t signalConfig = 0, hSyncConfig = 0, vSyncConfig = 0;
    uint64_t pixelClock = 0;                     // Hz
};

inline bool timingTotals(const TimingDescriptor &t, uint32_t &hTotal, uint32_t &vTotal) {
    hTotal = vTotal = 0;
    if (!t.hActive || !t.vActive) return false;
    if (t.hActive > kMaxDimension || t.vActive > kMaxDimension) return false;
    if (t.hBlank > kMaxDimension || t.vBlank > kMaxDimension) return false;
    hTotal = t.hActive + t.hBlank;
    vTotal = t.vActive + t.vBlank;
    return hTotal <= kMaxDimension * 2u && vTotal <= kMaxDimension * 2u;
}

// Frame rate a timing implies, in milli-Hz. The largest panel totals DCN accepts keep the
// product well inside 64 bits.
inline bool refreshFromClock(const TimingDescriptor &t, uint64_t &milliHz) {
    uint32_t hTotal = 0, vTotal = 0;
    if (!timingTotals(t, hTotal, vTotal) || !t.pixelClock) return false;
    milliHz = t.pixelClock * 1000ull / ((uint64_t)hTotal * vTotal);
    return true;
}

inline bool validateTiming(const TimingDescriptor &t, const PanelInfo &panel, const Limits &limits,
                           Refusal &why) {
    why = kNone;
    if (!t.hActive || !t.vActive) { why = kEmptyTiming; return false; }
    uint32_t hTotal = 0, vTotal = 0;
    if (!timingTotals(t, hTotal, vTotal)) { why = kBadDescriptor; return false; }
    if (t.hScaledInset || t.vScaledInset) { why = kInset; return false; }
    if (t.hBorder || t.vBorder) { why = kBorder; return false; }
    // Rotation, axis swap and mirroring are known scaler flags this display pipe cannot do;
    // anything outside stretch-to-fit is unknown and refused the same way.
    if (t.scalerFlags & kScaleRotateMask) { why = kScalerFlag; return false; }
    if (t.scalerFlags & ~(kScaleStretchToFit | kScaleRotateMask)) { why = kScalerFlag; return false; }
    const bool hScaled = t.hScaled != 0, vScaled = t.vScaled != 0;
    if (hScaled != vScaled) { why = kSingleAxis; return false; }
    if (t.hActive != panel.rasterW || t.vActive != panel.rasterH) { why = kBadRaster; return false; }
    if (t.signalConfig != kDigitalSignal) { why = kSignal; return false; }
    if ((t.hSyncConfig & ~kSyncPositivePolarity) || (t.vSyncConfig & ~kSyncPositivePolarity)) {
        why = kSignal; return false;
    }
    // The pipe scans the firmware timing and cannot be given a new one. With the OTG registers
    // decoded, the whole blanking/sync structure must match; without them, at least the totals
    // measured from the frame counter must. With Item #81 DRR enabled the vertical total may
    // alternatively be one of the panel's registered refresh options (60 Hz -> vTotal 3388),
    // whose sync/blanking structure is identical and whose rate must match that option.
    const bool hasPanelTotals = panel.detailedTiming || (panel.hTotal && panel.vTotal);
    if (panel.detailedTiming) {
        if (panel.hTotal < panel.rasterW || panel.vTotal < panel.rasterH ||
            hTotal != panel.hTotal ||
            t.hSyncOffset != panel.hSyncOffset || t.hSyncWidth != panel.hSyncWidth ||
            t.vSyncOffset != panel.vSyncOffset || t.vSyncWidth != panel.vSyncWidth ||
            (t.hSyncConfig == kSyncPositivePolarity) != panel.hPositive ||
            (t.vSyncConfig == kSyncPositivePolarity) != panel.vPositive) {
            why = kTimingMismatch; return false;
        }
    } else if (panel.hTotal && panel.vTotal) {
        if (hTotal != panel.hTotal) { why = kTimingMismatch; return false; }
    }
    uint32_t allowedRefresh = panel.refreshMilliHz;
    if (hasPanelTotals) {
        bool totalFound = false;
        if (vTotal == panel.vTotal) {
            totalFound = true;
            allowedRefresh = panel.refreshMilliHz;
        }
        for (uint32_t i = 0; i < panel.refreshOptionCount && i < kMaxRefreshOptions; ++i) {
            const phx::drr::RefreshOption &option = panel.refreshOptions[i];
            if (!option.vTotal || vTotal != option.vTotal) continue;
            totalFound = true;
            allowedRefresh = option.refreshMilliHz ? option.refreshMilliHz : panel.refreshMilliHz;
            break;
        }
        if (!totalFound) { why = kTimingMismatch; return false; }
    }
    if (!t.pixelClock) { why = kClock; return false; }
    uint64_t milliHz = 0;
    if (!refreshFromClock(t, milliHz)) { why = kClock; return false; }
    if (allowedRefresh) {
        const uint64_t diff = milliHz > allowedRefresh ? milliHz - allowedRefresh
                                                       : allowedRefresh - milliHz;
        if (diff * 100ull > (uint64_t)allowedRefresh) { why = kRefreshMismatch; return false; }
    }
    ModeEntry e{};
    e.id = 1;
    e.rasterW = t.hActive; e.rasterH = t.vActive;
    e.backingW = hScaled ? t.hScaled : t.hActive;
    e.backingH = vScaled ? t.vScaled : t.vActive;
    e.scaled = e.backingW != e.rasterW || e.backingH != e.rasterH;
    if (!e.scaled && t.scalerFlags) { why = kScalerFlag; return false; }
    if (e.backingW > kMaxDimension || e.backingH > kMaxDimension) { why = kBackingTooLarge; return false; }
    if (e.scaled) {
        if (!alignPitch(e.backingW, e.pitch)) { why = kPitchTooLarge; return false; }
        // Only the geometry the DCN transaction was verified for may be programmed as a
        // framebuffer-scaled detailed timing. Anything else stays on the compositor path.
        if (limits.provenScaledW &&
            (e.backingW != limits.provenScaledW || e.backingH != limits.provenScaledH)) {
            why = kUnsupportedRatio; return false;
        }
    } else {
        e.pitch = panel.rowBytes;
    }
    return presentable(e, limits, why);
}

// A caller-supplied detailed timing (macOS validateDetailedTiming): accept only what this panel
// and this presentation path can actually produce.
inline bool validateDescriptor(uint32_t rasterW, uint32_t rasterH,
                               uint32_t backingW, uint32_t backingH, uint32_t pitch,
                               const PanelInfo &panel, const Limits &limits, Refusal &why) {
    why = kNone;
    if (!rasterW || !rasterH) { why = kBadDescriptor; return false; }
    if (rasterW != panel.rasterW || rasterH != panel.rasterH) { why = kBadRaster; return false; }
    ModeEntry e{};
    e.id = 1;
    e.rasterW = rasterW; e.rasterH = rasterH;
    e.backingW = backingW ? backingW : rasterW;
    e.backingH = backingH ? backingH : rasterH;
    e.scaled = e.backingW != e.rasterW || e.backingH != e.rasterH;
    if (pitch) e.pitch = pitch;
    else if (!e.scaled) e.pitch = panel.rowBytes;
    else if (!alignPitch(e.backingW, e.pitch)) { why = kPitchTooLarge; return false; }
    return presentable(e, limits, why);
}

} // namespace hidpi
} // namespace phx
