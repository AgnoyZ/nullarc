// phx_dcn_handoff.h — the ONE versioned handoff contract between the shared-surface path (this branch, #30) and
// the DCN scaled transaction (#29, src/phxaccel/accel/phx_hidpi_scanout.h).
//
// #29 owns the DSCL/DML transaction and the OTG timing; #30 owns WHICH backing a transaction may point at and the
// exact pages behind it. Neither side re-implements the other's map/latch/reference logic: this header is the
// seam. #29 includes it for the backing half (layout admission, page-table fill, release points) and keeps its own
// scaler/DLG/OTG half. The display path (phxfb.cpp) uses the same predicates for its native flips.
//
// What the contract fixes, and why every field is needed:
//   * the IOSurface identity/plane the display transaction actually selected (not "newest composited");
//   * the exact submit ticket (seq) and the retirement watermark observed before any page is read -- a version the
//     scheduler has not retired is not readable for scanout, even if the fence would name it later;
//   * the SAME backing generation (backingRef) and the registry's authoritative offset/length/stride/format, so
//     the span mapped for DCN is the span the GPU wrote;
//   * a controlled DCN pin (lease) held until a newer frame's own latch, or a confirmed HOME, proves the pipe has
//     stopped reading it;
//   * the head/address/VMID read back from HUBP, so "presented" is only reported when the frame the driver
//     programmed is the frame the pipe is scanning;
//   * the one scaled layout that has a DML plan (packed BGRA 2880x1800, pitch 11520) on the fixed 2560x1600 panel
//     timing. Native 2560x1600 is unchanged; anything else is refused, never scaled on the CPU.
//
// Pure C++ (no IOKit, no allocation, no MMIO): the kext, #29's transaction and host tests all compile it.
#pragma once
#include <stdint.h>

#include "phx_dcn_zerocopy.h"

namespace phx::dcnzc {

// ---- the selected-mode layout rule ------------------------------------------------------------------------------
// The panel's physical timing never changes; only the backing the compositor renders into may. The exact-HiDPI
// backing is 2880x1800 (logical 1440x900 at density 2), packed BGRA with a 11520-byte row pitch. That is the only
// scaled layout with a generated DML plan; there is no generic "any size" path (a wrong size would silently be
// CPU-scaled, which is what this file exists to refuse).
inline constexpr uint32_t kPanelRasterW = 2560;
inline constexpr uint32_t kPanelRasterH = 1600;
inline constexpr uint32_t kHidpiLogicalW = 1440;
inline constexpr uint32_t kHidpiLogicalH = 900;
inline constexpr uint32_t kHidpiBackingW = 2880;
inline constexpr uint32_t kHidpiBackingH = 1800;
inline constexpr uint32_t kHidpiPitchBytes = 11520;   // 2880 * 4, no padding
inline constexpr uint64_t kHidpiSpanBytes = static_cast<uint64_t>(kHidpiPitchBytes) * kHidpiBackingH;

enum class LayoutKind : uint8_t {
    None = 0,        // not a layout this display may program
    Native = 1,      // the backing equals the raster: the existing zero-copy path, no scaler
    ScaledExact = 2, // THE scaled HiDPI backing; requires a verified scale plan for this panel
};

// The layout admission rule. Native is exactly today's rule (width/height/pitch equal the framebuffer raster) and
// is never loosened. ScaledExact is admitted only for the one generated backing AND only when the caller holds a
// verified scale plan for this panel timing; otherwise the request is refused and the existing accurate path
// (copy-present, or the caller's own fallback) applies. No shadow backing and no CPU scale are ever produced here.
inline LayoutKind classifyLayout(uint32_t width, uint32_t height, uint32_t pitchBytes, uint64_t offset,
                                 uint32_t pixelFormat, uint32_t fbWidth, uint32_t fbHeight, uint32_t fbPitchBytes,
                                 bool scaledPlanVerified) {
    if (!width || !height || (pitchBytes & 3u) != 0 || offset != 0) return LayoutKind::None;
    if (width == fbWidth && height == fbHeight && pitchBytes == fbPitchBytes && pixelFormat == kPixelFormatBgra)
        return LayoutKind::Native;
    if (width == fbWidth && height == fbHeight && pitchBytes == fbPitchBytes && pixelFormat == kPixelFormatL10r)
        return LayoutKind::Native;
    // Item #47: the same 2880x1800 backing may be packed BGRA (8-bit) or l10r (ARGB2101010).
    // Both are 32 bpp and have the same pitch, so the generated DML plan is identical; the
    // scanout transaction maps the fourcc through dcnPixelFormatFor().
    if (scaledPlanVerified && (pixelFormat == kPixelFormatBgra || pixelFormat == kPixelFormatL10r) &&
        width == kHidpiBackingW && height == kHidpiBackingH && pitchBytes == kHidpiPitchBytes)
        return LayoutKind::ScaledExact;
    return LayoutKind::None;
}

// True for exactly the generated scaled backing, independent of whether a plan is verified. The native zero-copy
// path uses this to NAME a scaled desktop it must hand to #29 (rather than reporting it as a geometry mismatch and
// letting it reach a CPU scale); it never admits it.
inline bool isScaledHidpiBacking(uint32_t width, uint32_t height, uint32_t pitchBytes, uint32_t pixelFormat) {
    return (pixelFormat == kPixelFormatBgra || pixelFormat == kPixelFormatL10r) &&
           width == kHidpiBackingW && height == kHidpiBackingH && pitchBytes == kHidpiPitchBytes;
}

// A scaled HiDPI backing can never be CPU-copied onto the native raster: its geometry is
// deliberately different (2880x1800 over 2560x1600), so the IOAccelerator copy fallback would
// reject it as kIOReturnBadArgument (0xe00002c2) on every frame. When the display path declined
// such a frame because the panel is asleep (`kDisabled`), that is a deliberate no-op -- the frame
// is dark, not broken -- so the caller must treat it as handled and never run the copy fallback.
// Any other status (a genuine scaled refusal while awake) is NOT folded in here: it must still
// surface through the normal error path, so real bugs stay visible.
inline bool scaledAsleepNoOp(int status, uint32_t width, uint32_t height, uint32_t pitchBytes,
                             uint32_t pixelFormat) {
    return status == static_cast<int>(kDisabled) &&
           isScaledHidpiBacking(width, height, pitchBytes, pixelFormat);
}

inline uint32_t spanPages(uint64_t spanBytes) {
    return static_cast<uint32_t>((spanBytes + kPageBytes - 1ull) / kPageBytes);
}

// ---- the scaled transaction's entry point -----------------------------------------------------------------------
// #29 installs this once (at start) and owns everything past it: DSCL/DLG/OTG, the latch, and the release point.
// The display path calls it with the verified backing and a page table ALREADY built from the registry's pages.
// The callback returns true only when it accepted the frame; on false nothing was programmed and the caller still
// owns (and frees) the pin. Returning true transfers the pin's release to the transaction's own latch/HOME rule.
// A null callback means "no verified scale plan", so a scaled backing is refused, never shown by another means.
using ScaledHandoffFn = bool (*)(const struct VerifiedBacking *backing, const uint64_t *pageTable,
                                 uint32_t pageCount, uint32_t rasterW, uint32_t rasterH, bool planVerified);
inline ScaledHandoffFn scaledHandoff = nullptr;

// The precise result of a handoff. A bool cannot express "I refused before touching the pipe" versus "I wrote a
// flip whose latch never confirmed": both are false on the old signature, but only the former may release the pin.
// #29 stores the last result here at each call; phxfb reads it immediately after handoff() returns. When the
// extended channel is not installed (older #29), the bool is interpreted as the conservative result below.
enum class HandoffResult : uint8_t {
    None = 0,          // no handoff attempted; the caller owns the pin
    NotTouched = 1,    // refused before any register write; the new pages are provably unscanned -> release safe
    NewLatch = 2,      // accepted; a newer frame's own latch is confirmed -> release older pins, keep this one
    Uncertain = 3,     // a flip may have been written and no replacement latch/HOME confirmed -> RETAIN all leases
};
inline HandoffResult lastHandoffResult = HandoffResult::None;
using ScaledResultFn = void (*)(HandoffResult result);
inline ScaledResultFn scaledResult = nullptr;

// How phxfb interprets the legacy bool when no result channel was installed: true is NewLatch (the transaction
// accepted and latched); false is Uncertain -- a refused handoff may still have written a flip (kTxHomeFailed), and
// freeing pages on an unproven refusal would scan memory the pipe may still read. This is deliberately the safe
// direction; a #29 that installs scaledResult can report NotTouched to reclaim a pin it never used.
inline HandoffResult interpretHandoff(bool accepted) {
    if (scaledResult) return lastHandoffResult;
    return accepted ? HandoffResult::NewLatch : HandoffResult::Uncertain;
}

// ---- what the registry answered (phxSurfDcnAcquire v2) ----------------------------------------------------------
// The display fills this from the acquire reply and the values it read back; verifyHandoff() then answers whether
// every link is the same object/generation/span that the GPU wrote. Zero in any identifying field is "no evidence".
struct VerifiedBacking {
    uint32_t surfaceID = 0;
    uint32_t plane = 0;
    uint32_t backingRef = 0;   // SharedRef.raw of the live registry entry (the pin's generation)
    uint32_t pixelFormat = 0;  // the IOSurface fourcc the display path selected (kPixelFormatBgra/kPixelFormatL10r)
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0;        // bytes per row, authoritative
    uint64_t offset = 0;       // authoritative base offset (0 for the exported plane)
    uint64_t length = 0;       // authoritative span, bytes
    uint64_t seq = 0;          // the version the GPU produced this backing with
    uint64_t lease = 0;        // the DCN pin taken for this backing
    void    *identity = nullptr;   // the IOSurface object the transaction selected
};

enum class HandoffRefusal : uint8_t {
    None = 0,
    Identity,   // no surface object / plane != 0: nothing was actually selected
    Layout,     // not the selected mode's exact layout (would need a CPU/mismatched scan)
    Span,       // offset/length/pitch do not describe the verified page span
    Version,    // the ticket is not retired yet, or does not name the backing the pin holds
    Backing,    // the pin is over a different generation than the version was armed with
    Lease,      // no DCN pin: the pages are not held for scanout
};

// The one predicate both sides call before a page is read. `retiredThrough` is the scheduler watermark the caller
// observed (an exact ticket is retired iff seq <= retiredThrough and seq != 0); the fence only names versions whose
// own ticket the scheduler reported Ok, so a named seq is retired -- this re-check makes that explicit and refuses
// a caller that hands over an un-retired or foreign ticket.
//
// A backing with NO version at all (seq, watermark and expected seq all zero) is a SCAN-ONLY admission: the display
// may scan the registry's pinned pages, but the frame carries no Presented evidence. That is the state the
// registry's acquire already answers for an already-latched frame re-flipped by the compositor (or a surface with no
// newer Composited version): the native path has always scanned such a frame, and the scaled path must too, or a
// static desktop's repeated presents are refused while the pipe is healthy. It is NOT a version waver: every
// layout/span/pin/backing check below still applies, and any nonzero version input keeps the strict retired-ticket
// rule. A caller that names a seq the acquire could not confirm refuses as before.
inline HandoffRefusal checkHandoff(const VerifiedBacking &b, uint64_t retiredThrough, uint32_t expectedBackingRef,
                                   uint64_t expectedSeq, uint32_t fbWidth, uint32_t fbHeight, uint32_t fbPitchBytes,
                                   bool scaledPlanVerified) {
    if (!b.identity || b.plane != 0 || !b.surfaceID) return HandoffRefusal::Identity;
    const LayoutKind kind = classifyLayout(b.width, b.height, b.pitch, b.offset, b.pixelFormat, fbWidth, fbHeight,
                                           fbPitchBytes, scaledPlanVerified);
    if (kind == LayoutKind::None) return HandoffRefusal::Layout;
    if (!b.pitch || b.length != static_cast<uint64_t>(b.pitch) * b.height) return HandoffRefusal::Span;
    if (kind == LayoutKind::ScaledExact &&
        (b.width != kHidpiBackingW || b.height != kHidpiBackingH || b.pitch != kHidpiPitchBytes))
        return HandoffRefusal::Layout;
    const bool scanOnly = b.seq == 0 && retiredThrough == 0 && expectedSeq == 0;
    if (!scanOnly && (!b.seq || !retiredThrough || b.seq > retiredThrough)) return HandoffRefusal::Version;
    if (expectedBackingRef && b.backingRef != expectedBackingRef) return HandoffRefusal::Backing;
    if (expectedSeq && b.seq != expectedSeq) return HandoffRefusal::Version;
    if (!b.backingRef || !b.lease) return HandoffRefusal::Lease;
    return HandoffRefusal::None;
}

// ---- the page table #29 programs --------------------------------------------------------------------------------
// Fill the DCN flat page table from the REGISTRY's physical pages. The count is derived from the authoritative
// span, so a short list cannot leave stale PTEs and a long list cannot scan past the backing. All-or-nothing:
// either every entry is written from a nonzero, page-aligned, in-range page, or the table is left zero and false
// is returned.
inline bool buildPageTable(const VerifiedBacking &b, const uint64_t *pages, uint32_t pageCount, uint64_t *table,
                           uint32_t tableCapacity, uint32_t *pageCountOut) {
    if (pageCountOut) *pageCountOut = 0;
    if (!table || !pages || !tableCapacity || !b.length) return false;
    const uint32_t need = spanPages(b.length);
    if (!need || need > tableCapacity || need > kMaxScanoutPages || pageCount != need) return false;
    for (uint32_t page = 0; page < need; ++page)
        if (!validPhysPage(pages[page])) return false;
    uint64_t encoded = 0;
    for (uint32_t page = 0; page < need; ++page) {
        if (!encodeLeafPte(pages[page], encoded)) return false;
        table[page] = encoded;
    }
    for (uint32_t page = need; page < tableCapacity; ++page) table[page] = 0;
    if (pageCountOut) *pageCountOut = need;
    return true;
}

// ---- when a pin may be given back -------------------------------------------------------------------------------
// Only two events prove the pipe no longer reads a backing: a NEWER frame's own latch was confirmed (so this frame
// left the pipe), or the firmware surface is confirmed back on the pipe (HOME latched). Nothing else -- not a VBL
// edge, not a submit count, not a timeout -- releases a pin. A pin kept too long is a leak; pages freed under a
// scanning pipe are a corrupted screen, so the rule is deliberately one-sided.
enum class ReleasePoint : uint8_t { None = 0, NewLatch = 1, Home = 2 };

inline constexpr bool releasePermitted(ReleasePoint point) { return point != ReleasePoint::None; }

// ---- giving an accepted pin back (#29 -> #30) -------------------------------------------------------------------
// A pin whose handoff() returned true belongs to the transaction, but only #30 knows which head and which registry
// entry it names. #29 calls this at the ONE point its own latch rule permits: after HOME is confirmed (end()).
// A replacement frame's own confirmed latch needs no call: zcHandOffScaledLocked treats a successful handoff as
// NewLatch and releases every older scaled lease itself. Never called on a timeout, a failed latch or kTxHomeFailed
// -- those keep the pin, and a kept pin is a leak, which is the safe direction.
// `lease` is the value the callback received in VerifiedBacking::lease (0 is a no-op).
using ScaledReleaseFn = void (*)(uint64_t lease);
inline ScaledReleaseFn scaledRelease = nullptr;

// The display's own bookkeeping for leases it handed to the transaction: lease value -> the head it was pinned for.
// #29 never names a head, and phxfb never guesses one at release time. A replacement frame's own confirmed latch
// is what retires every older lease (supersede); HOME retires the last (take). When the ring is full the pin is
// kept and the caller counts it: evicting a live lease would free pages a pipe may still scan.
class LeaseRing {
public:
    static constexpr uint32_t kCapacity = 4;

    bool add(uint64_t lease, uint32_t head) {
        if (!lease) return false;
        for (uint32_t i = 0; i < kCapacity; ++i)
            if (slot_[i] == lease) { head_[i] = head; return true; }
        for (uint32_t i = 0; i < kCapacity; ++i)
            if (!slot_[i]) { slot_[i] = lease; head_[i] = head; return true; }
        return false;
    }

    bool find(uint64_t lease, uint32_t *headOut) const {
        for (uint32_t i = 0; i < kCapacity; ++i)
            if (slot_[i] && slot_[i] == lease) { if (headOut) *headOut = head_[i]; return true; }
        return false;
    }

    // Remove one lease and answer the head it was pinned for. False when it was never recorded (already retired, or
    // an overflow): a release the ring cannot name is not performed here.
    bool take(uint64_t lease, uint32_t *headOut) {
        for (uint32_t i = 0; i < kCapacity; ++i)
            if (slot_[i] && slot_[i] == lease) {
                if (headOut) *headOut = head_[i];
                slot_[i] = 0;
                head_[i] = 0;
                return true;
            }
        return false;
    }

    // A newer frame's own latch is confirmed: every OTHER recorded lease may be given back now. `release` is called
    // once per retired lease with (lease, head). Returns how many were retired.
    template <typename Fn>
    uint32_t supersede(uint64_t keep, Fn release) {
        uint32_t retired = 0;
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (!slot_[i] || slot_[i] == keep) continue;
            const uint64_t lease = slot_[i];
            const uint32_t head = head_[i];
            slot_[i] = 0;
            head_[i] = 0;
            release(lease, head);
            ++retired;
        }
        return retired;
    }

    uint32_t count() const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kCapacity; ++i)
            if (slot_[i]) ++n;
        return n;
    }

    void clear() {
        for (uint32_t i = 0; i < kCapacity; ++i) { slot_[i] = 0; head_[i] = 0; }
    }

private:
    uint64_t slot_[kCapacity]{};
    uint32_t head_[kCapacity]{};
};

// ---- why a frame was not programmed (NullMoth P0) ---------------------------------------------------------------
// Classified SEPARATELY so an operator can tell a dark/asleep panel from an unsupported format from a latch that
// never came; folding them into one "fallback" counter is what hides a broken scaler behind a sleeping display.
// Order matters: no head and a dark panel describe the display, not the backing, so they win over format/geometry.
enum class DropReason : uint8_t {
    None = 0,
    NoHead,         // the head is not attached/present: nothing to scan into
    DisplayAsleep,  // display sleep / backlight dark: frames are dropped, not refused as bad
    Format,         // the backing's pixel format cannot be scanned (never CPU-converted here)
    Geometry,       // width/height/pitch are not this mode's (a scaled layout is neither: it has its own kind)
    LatchTimeout,   // a flip was programmed and its own latch never confirmed within the budget
};

inline DropReason classifyRefusal(bool headPresent, bool displayAsleep, bool formatSupported, bool geometryValid,
                                  bool timedOut) {
    if (!headPresent) return DropReason::NoHead;
    if (displayAsleep) return DropReason::DisplayAsleep;
    if (!formatSupported) return DropReason::Format;
    if (!geometryValid) return DropReason::Geometry;
    if (timedOut) return DropReason::LatchTimeout;
    return DropReason::None;
}

// ---- presented evidence -----------------------------------------------------------------------------------------
// A frame is presented only when the address/VMID the driver programmed for THIS frame are the ones HUBP reports
// as current (pending and update-locked clear, programmed == EARLIEST_INUSE, VMID nibble equal). This wraps the
// shared latchConfirmed() so #29 and phxfb reach the same verdict, and names the exact version/backing/lease the
// report must carry. `programmedAddress` is the slot VA the caller actually wrote for this frame -- a later flip
// to another slot is not this frame's latch, so the caller must pass its own address, not re-read a "current" one.
// `latchToken` must be freshly minted for this observation (never reused, never a VBL count).
inline bool presentEvidence(const VerifiedBacking &b, uint32_t flipCtl, uint32_t vmidReg, uint64_t programmedAddress,
                            uint64_t earliest, uint32_t vmid, uint32_t head, uint64_t latchToken) {
    if (!b.identity || !b.backingRef || !b.seq || !b.lease || !latchToken || head > 3) return false;
    if (!programmedAddress) return false;
    return latchConfirmed(flipCtl, vmidReg, programmedAddress, earliest, vmid);
}

} // namespace phx::dcnzc
