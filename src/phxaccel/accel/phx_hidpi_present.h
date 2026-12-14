// phx_hidpi_present.h: the presentation adapter between the DCN transaction
// (phx_hidpi_scanout.h) and #30's canonical-backing contract (phx_dcn_handoff.h, vendored
// verbatim from b8facd1). It is the ONLY production entry on this side of the seam:
//
//   phx::dcnzc::scaledHandoff  is installed at start() with Adapter::handoff(). #30's display
//   path calls it once per completed canonical 2880x1800 frame, with the verified backing and
//   a page table already built from the registry's own physical pages. Returning true means
//   #29 accepted the frame and now owns the latch result and the release point; returning
//   false means nothing was programmed and #30 still owns (and frees) the pin.
//
// Division of responsibility, fixed with #30 (entry b8facd1, release channel a16f8bd):
//   #30  which backing a frame may point at, the exact pages, the completed-frame ticket, the
//        DCN pin (lease), and retiring a superseded pin on its own side: a successful handoff
//        IS a newer frame's confirmed latch, so zcHandOffScaledLocked releases every older
//        scaled lease itself.
//   #29  the mode transaction, DSCL/DLG/OTG, the actual HUBP latch, HOME, and the one release
//        call #30 does not make: phx::dcnzc::scaledRelease(lease) after HOME is confirmed.
//        Never at NewLatch, never on a timeout, a failed latch or kTxHomeFailed.
//
// The frame-before-mode loop, and how this breaks it without faking a frame:
//   WindowServer renders into the backing a mode publishes, so a first frame cannot exist
//   before the mode is published; but pointing HUBP at memory needs a completed frame. So
//   admission is split in two, under an explicit supervised trial (default off):
//     requestMode(mode)  publish only. Records the pending geometry and a first-frame budget.
//                        No register is touched; the panel keeps scanning the firmware surface,
//                        so if no frame ever arrives the result is "mode published, picture
//                        unchanged", never a blank or a half-drawn frame.
//     handoff(...)       #30's frame-ready call. With a mode pending it latches the first
//                        frame (applyMode); with one bound it swaps (Session::swap). A refused
//                        frame, a failed transaction or an expired budget ends the attempt and
//                        the previous picture keeps scanning.
//     end()              operator/watchdog opt-out: HOME first, release the lease only after.
//                        kTxHomeFailed keeps the lease held (nothing is reclaimed under a pipe
//                        that may still read it) and the caller must not publish the native mode.
//
// After display wake the pipe may no longer hold what this file programmed (a display-engine
// reset clears the VM context words). resume() makes the next handoff try the full
// re-admission instead of a steady-state swap, so the first frame after wake re-establishes
// the mode and the old lease is released only once the new frame latched.
//
// Header-only, no IOKit, no allocation, no sleeping: source, time, MMIO and delay are function
// pointers, and the four page-table roots the transaction programs are buffers the kext hands
// in (TableSetBuffer), so the kext and the host tests run this exact code.
#pragma once
#include <stdint.h>
#include "phx_hidpi_modes.h"
#include "phx_hidpi_scanout.h"
#include "phx_dcn_handoff.h"

namespace phx {
namespace hidpi {
namespace present {

using phx::dcnzc::HandoffRefusal;
using phx::dcnzc::ScaledHandoffFn;
using phx::dcnzc::VerifiedBacking;

enum Admission : int {
    kAdmissionOk = 0,
    kAdmissionOff,           // trial not opted in (the default), or its error budget is spent
    kAdmissionNotScaled,     // the mode needs no DCN transaction
    kAdmissionUnwired,       // no table buffer / no transaction wired: nothing may be programmed
    kAdmissionNoFrame,       // nothing completed at or above the floor yet: retry later
    kAdmissionBacking,       // #30's frame failed the contract re-check (see HandoffRefusal)
    kAdmissionTransactional  // the DCN transaction refused (see scanout::Result)
};

struct Outcome {
    Admission admission = kAdmissionOff;
    HandoffRefusal backingRefusal = HandoffRefusal::None;
    scanout::Result tx{};
    bool modePublishable = false;   // the caller may now publish (or keep) the mode
    bool pending = false;           // published, waiting for the first completed frame
    bool frameBound = false;        // a frame is latched and its lease is held
};

// Consecutive failures after which the trial refuses further attempts until the operator
// restarts it. A single transient miss never disables the path.
inline constexpr uint32_t kMaxConsecutiveFailures = 3;
// A published mode whose first frame never arrives must not stay pending forever.
inline constexpr uint64_t kFirstFrameBudgetNs = 2000000000ull;   // 2 s at any refresh

// The 64 KiB flat page table the transaction programs, owned by the kext: physically
// contiguous, and the only table #29 ever points HUBP's VM context at. #30's table is copied
// into it entry by entry (see decodeTable), so the lifetime of #30's buffer never matters.
// One physically contiguous allocation divided into kSlotCount independent 64 KiB roots.
// Only a slot that is NOT scanning is ever written; its sibling roots hold the live and
// retired frames byte-for-byte until the new latch or a confirmed HOME.
struct TableSetBuffer {
    uint64_t *tables = nullptr;    // kSlotCount * kMaxPages entries
    uint64_t phys = 0;             // physical address of tables[0]
    uint32_t capacity = 0;         // entries per slot
    scanout::TableSet view;   // materialised once by setTableSet(), stable for the session
    void refreshView() {
        view = scanout::TableSet{};
        view.capacity = capacity;
        for (uint32_t slot = 0; slot < scanout::kSlotCount; ++slot) {
            view.slot[slot].table = tables ? tables + slot * scanout::kMaxPages : nullptr;
            view.slot[slot].phys = phys + slot * scanout::kPageTableBytes;
        }
    }
};

class Adapter {
public:
    // Wiring. The session must already have its panel, clock and scaler gate set by the caller.
    void wire(scanout::Session *session, uint64_t (*now)(void *) = nullptr, void *nowCtx = nullptr) {
        fSession = session; fNow = now; fNowCtx = nowCtx;
    }
    void unwire() { fSession = nullptr; fPending = false; }
    // The release channel is #30's (#30's a16f8bd): `phx::dcnzc::scaledRelease(lease)`, called
    // at exactly ONE point -- after HOME is confirmed (end()). A newer frame's own confirmed
    // latch is retired by #30 itself inside zcHandOffScaledLocked, so #29 makes no call there.
    // Never on a timeout, a failed latch or kTxHomeFailed. Until a hook is wired, a HOME release
    // keeps the pin with #30 (a leak, never a freed page under a scanning pipe) and counts it.
    void setRelease(void (*release)(void *ctx, uint64_t lease), void *ctx) { fRelease = release; fReleaseCtx = ctx; }
    // Only the four-slot set is a valid table: a single "shared" root is exactly the bug
    // this version fixes. There is deliberately no single-table compatibility entry.
    void setTableSet(const TableSetBuffer &t) { fTables = t; fTables.refreshView(); }
    const TableSetBuffer &tableSet() const { return fTables; }

    // The hardware cursor BO's PTEs, installed into every scaled slot's flat table (top 32
    // entries) and reachable only when the VM context spans the whole table. The array belongs
    // to the framebuffer and is copied synchronously by the transaction; pass {nullptr, 0, 0}
    // to advertise a cursor-less session. Must be set before handoff().
    void setCursorPtes(const uint64_t *ptes, uint32_t pageStart, uint32_t pageCount) {
        fCursorPtes = ptes; fCursorStart = pageStart; fCursorCount = pageCount;
    }

    bool wired() const { return fSession != nullptr; }
    bool ready() const { return fSession && fTables.tables && fTables.phys &&
                               fTables.capacity == scanout::kMaxPages &&
                               fTables.view.ready(); }

    // Trial admission is explicit and default off. The handoff is installed only when this is
    // on, so with the default off #30 keeps its fail-closed refusal and nothing is programmed.
    bool trialEnabled() const { return fTrial; }
    void beginTrial() { fTrial = true; fFailures = 0; }
    void endTrial() { fTrial = false; }
    uint32_t consecutiveFailures() const { return fFailures; }
    bool exhausted() const { return fFailures >= kMaxConsecutiveFailures; }

    bool scalerGateOpen() const { return fSession && fSession->scalerVerified(); }
    bool framePending() const { return fPending; }
    bool resumed() const { return fResumePending; }
    const ModeEntry &boundMode() const { return fBoundMode; }
    uint64_t boundLease() const { return fLease; }
    uint32_t leasesHeld() const { return fLeasesHeld; }
    uint64_t releasedLeases() const { return fReleased; }
    uint64_t leakedLeases() const { return fLeaked; }   // released points reached with no hook wired

    // Phase 1: publish a scaled mode without programming anything. A later handoff() is what
    // puts it on the glass; end() is safe at any point in between.
    Outcome requestMode(const ModeEntry &mode) {
        Outcome o;
        if (!mode.scaled) { o.admission = kAdmissionNotScaled; o.modePublishable = true; return o; }
        if (!fTrial || exhausted()) { o.admission = kAdmissionOff; return o; }
        if (!ready()) { o.admission = kAdmissionUnwired; return o; }
        if (fLease) {
            // A scaled mode is already scanning: this is a mode change, not a first frame.
            // Only the same geometry may continue; anything else must end() first.
            if (mode.backingW != fBoundMode.backingW || mode.backingH != fBoundMode.backingH ||
                mode.pitch != fBoundMode.pitch) {
                o.admission = kAdmissionTransactional;
                return o;
            }
        }
        fPendingMode = mode;
        fPending = true;
        fPendingNs = fNow ? fNow(fNowCtx) : 0;
        fPendingClock = fNow != nullptr;
        o.admission = kAdmissionOk;
        o.modePublishable = true;
        o.pending = true;
        return o;
    }

    // The production entry: what phx::dcnzc::scaledHandoff points at. `backing` and `pageTable`
    // are #30's; `rasterW/rasterH` are the panel's; `planVerified` must be true for a scaled
    // layout (the caller has already refused otherwise). true = accepted and latched (or a
    // steady-state swap latched); false = nothing programmed, the caller frees the pin.
    bool handoff(const VerifiedBacking *backing, const uint64_t *pageTable, uint32_t pageCount,
                 uint32_t rasterW, uint32_t rasterH, bool planVerified) {
        Outcome o = admit(backing, pageTable, pageCount, rasterW, rasterH, planVerified);
        fLast = o;
        const bool accepted = o.admission == kAdmissionOk && o.tx.status == scanout::kTxOk;
        // The per-CALL result #30 reads immediately after the callback returns. NotTouched is
        // only for refusals before any register write; once a flip may have been programmed a
        // failed latch/HOME is Uncertain and both leases must be retained.
        phx::dcnzc::HandoffResult result;
        if (accepted) result = phx::dcnzc::HandoffResult::NewLatch;
        else if (o.tx.started || o.tx.surfaceLatched || o.tx.homeConfirmed ||
                 o.tx.status == scanout::kTxHomeFailed || o.tx.status == scanout::kTxLatency ||
                 o.tx.status == scanout::kTxRollbackFailed)
            result = phx::dcnzc::HandoffResult::Uncertain;
        else result = phx::dcnzc::HandoffResult::NotTouched;
        phx::dcnzc::lastHandoffResult = result;
        fLastResult = result;
        return accepted;
    }
    phx::dcnzc::HandoffResult lastResult() const { return fLastResult; }
    const Outcome &last() const { return fLast; }

    // Same decision, with the full outcome (tests and diagnostics).
    Outcome admit(const VerifiedBacking *backing, const uint64_t *pageTable, uint32_t pageCount,
                  uint32_t rasterW, uint32_t rasterH, bool planVerified) {
        Outcome o;
        if (!fTrial || exhausted()) { o.admission = kAdmissionOff; return o; }
        if (!ready() || !backing) { o.admission = kAdmissionUnwired; return o; }
        const scanout::PanelGeometry &panel = fSession->panel();
        if (!rasterW || !rasterH || rasterW != panel.rasterW || rasterH != panel.rasterH) {
            o.admission = kAdmissionBacking;
            o.backingRefusal = HandoffRefusal::Layout;
            ++fFailures;
            return o;
        }
        // The one predicate both sides call. `retiredThrough = backing->seq` states what #30
        // already established (the fence only names versions whose ticket the scheduler
        // reported retired); every identity/span/layout/lease link is re-checked here.
        const HandoffRefusal why = phx::dcnzc::checkHandoff(*backing, backing->seq, backing->backingRef,
                                                            backing->seq, panel.rasterW, panel.rasterH,
                                                            panel.rowBytes, planVerified);
        if (why != HandoffRefusal::None) {
            o.admission = kAdmissionBacking;
            o.backingRefusal = why;
            ++fFailures;
            return o;
        }
        if (phx::dcnzc::classifyLayout(backing->width, backing->height, backing->pitch, backing->offset,
                                       backing->pixelFormat, panel.rasterW, panel.rasterH, panel.rowBytes,
                                       planVerified) != phx::dcnzc::LayoutKind::ScaledExact) {
            o.admission = kAdmissionBacking;
            o.backingRefusal = HandoffRefusal::Layout;
            ++fFailures;
            return o;
        }
        // A version-less backing (checkHandoff's scan-only shape) is valid only as a STEADY-STATE re-present: the
        // compositor re-presents a frame that already latched once, so its pixels are complete and the exact
        // pages/lease are still verified. The FIRST frame of a scaled mode is different -- it is what puts the
        // mode on the glass -- so it must carry a completed composite; a repeat present before anything latched
        // is still a stale-ticket refusal.
        if (backing->seq == 0 && (fPending || !fLease)) {
            o.admission = kAdmissionBacking;
            o.backingRefusal = HandoffRefusal::Version;
            ++fFailures;
            return o;
        }
        // Which mode this frame belongs to: the one just published, or the one already bound.
        if (fPending) {
            if (fPendingClock && fNow(fNowCtx) - fPendingNs > kFirstFrameBudgetNs) {
                fail(o, kAdmissionNoFrame);
                return o;
            }
            if (!geometryMatches(fPendingMode, *backing)) {
                o.admission = kAdmissionBacking;
                o.backingRefusal = HandoffRefusal::Layout;
                fail(o, kAdmissionBacking);
                return o;
            }
        } else if (fLease) {
            if (!geometryMatches(fBoundMode, *backing)) {
                o.admission = kAdmissionBacking;
                o.backingRefusal = HandoffRefusal::Layout;
                ++fFailures;
                return o;
            }
        } else {
            // No scaled mode is published: a 2880x1800 desktop has nothing to scan yet. This is
            // not a failure of the producer, so the budget is untouched.
            o.admission = kAdmissionNoFrame;
            return o;
        }
        const uint32_t need = phx::dcnzc::spanPages(static_cast<uint64_t>(backing->pitch) * backing->height);
        uint32_t written = 0;
        if (pageCount != need || !decodeTable(pageTable, pageCount, written)) {
            o.admission = kAdmissionBacking;
            o.backingRefusal = HandoffRefusal::Span;
            fail(o, kAdmissionBacking);
            return o;
        }
        const scanout::Backing b = toScanout(*backing);
        if (fPending) {
            const ModeEntry mode = fPendingMode;
            o.tx = fSession->applyMode(mode, b);
            // Display wake re-publishes the mode (setDisplayMode -> requestMode) even when the
            // sleep was DPMS/backlight-only. In that case there was no display-engine reset:
            // HUBP still scans this session's scaled transaction, so applyMode's home preflight
            // (firmware surface, VMID 0) cannot pass. The pipe still holds this session, so the
            // first frame is an ordinary swap -- exactly the resume path below. A genuine reset
            // leaves the pipe at the firmware surface, where applyMode succeeds and this
            // fallback is not taken. This is the live P0 Step 4 R1 first-post-wake refusal.
            if (o.tx.status == scanout::kTxPreflight && fLease && fSession->armed())
                o.tx = fSession->swap(b);
            if (o.tx.status != scanout::kTxOk) {
                o.admission = kAdmissionTransactional;
                fail(o, kAdmissionTransactional);
                return o;
            }
            bind(mode, *backing);
            fPending = false;
            fPendingClock = false;
            fResumePending = false;
            fFailures = 0;
            o.admission = kAdmissionOk;
            o.modePublishable = true;
            o.frameBound = true;
            return o;
        }
        // Steady state (or the first frame after wake, which re-admits instead of swapping).
        if (!fResumePending) {
            o.tx = fSession->swap(b);
            if (o.tx.status == scanout::kTxOk) {
                const uint64_t previous = fLease;
                bind(fBoundMode, *backing);
                // NewLatch: #30's own zcHandOffScaledLocked sees its successful handoff and
                // supersedes/released every older scaled lease. #29 must not call scaledRelease
                // here; doing so would be a second release of a pin we do not own.
                (void)previous;
                fFailures = 0;
                o.admission = kAdmissionOk;
                o.modePublishable = true;
                o.frameBound = true;
                return o;
            }
            if (o.tx.status != scanout::kTxPreflight && o.tx.status != scanout::kTxBadArgs) {
                o.admission = kAdmissionTransactional;
                ++fFailures;
                return o;
            }
        }
        // The pipe no longer holds this file's transaction (the first frame after wake, or a
        // display-engine reset): re-admit the whole mode. The old lease is released only once
        // the new frame latched; a refusal keeps it.
        o.tx = fSession->applyMode(fBoundMode, b);
        // Display sleep can be DPMS/backlight-only, without a DCN reset: HUBP is still scanning
        // fBoundMode, so applyMode's home preflight (homeVmid == 0) cannot pass. The pipe still
        // holds this session, so the first frame after such a wake is an ordinary swap.
        if (o.tx.status == scanout::kTxPreflight && fSession->armed()) o.tx = fSession->swap(b);
        if (o.tx.status != scanout::kTxOk) {
            o.admission = kAdmissionTransactional;
            ++fFailures;
            return o;
        }
        bind(fBoundMode, *backing);
        // Re-admission after wake: the old frame's pin is retired by #30 on its own confirmed
        // latch (NewLatch), exactly as in the steady-state swap above. #29 calls scaledRelease
        // only after HOME.
        fResumePending = false;
        fFailures = 0;
        o.admission = kAdmissionOk;
        o.modePublishable = true;
        o.frameBound = true;
        return o;
    }

    // Back to the firmware surface. HOME must confirm before the lease is released; when it
    // does not, the lease stays held (kTxHomeFailed) so nothing is reclaimed under a pipe that
    // may still read it, and the caller must not publish the native mode yet. Safe when only a
    // mode was published and no frame ever latched.
    Outcome end() {
        Outcome o;
        if (!fSession) { o.admission = kAdmissionOff; return o; }
        if (!fSession->armed() && !fLease) {
            fPending = false;
            fResumePending = false;
            // The operator's trial opt-in stays armed: a clean native return is not an opt-out.
            // Only endTrial() (or a teardown) closes admission.
            fFailures = 0;
            o.admission = kAdmissionOk;
            o.modePublishable = true;
            return o;
        }
        o.tx = fSession->restoreNative();
        const bool home = o.tx.status == scanout::kTxModeRestored || o.tx.status == scanout::kTxOk;
        if (!home) {
            o.admission = kAdmissionTransactional;
            return o;   // kTxHomeFailed: the lease stays held; the caller must not publish
        }
        releaseLease(fLease);                     // Home: the pipe is back on the firmware surface
        fLease = 0;
        fBoundMode = ModeEntry{};
        fPending = false;
        fPendingClock = false;
        fResumePending = false;
        // A confirmed HOME ends this scaled session, not the trial: the next requestMode() must
        // be admitted (the live P0 bug was that one native round trip closed admission for the
        // life of the boot). Exhaustion is still reachable inside an armed trial through
        // consecutive admit() failures; endTrial() is the explicit opt-out.
        fFailures = 0;
        o.admission = kAdmissionOk;
        o.modePublishable = true;
        return o;
    }

    // Display sleep/wake. suspend() is bookkeeping; resume() makes the next handoff re-admit
    // the mode instead of assuming the pipe still scans it.
    void suspend() { fSuspended = true; }
    void resume() {
        if (!fSuspended) return;
        fSuspended = false;
        if (fLease) fResumePending = true;
    }
    bool suspended() const { return fSuspended; }

    // The page-table source handed to the transaction during one handoff call: entry i is the
    // i-th page of the canonical backing, exactly as #30 built it. The transaction copies every
    // entry into its own (physically contiguous) table before it programs anything, so this
    // pointer never outlives the call -- HUBP only ever reads the kext's table.
    static bool physPage(void *ctx, uint32_t index, uint64_t &phys) {
        const Adapter *a = static_cast<const Adapter *>(ctx);
        if (!a || !a->fSrc || index >= a->fSrcCount) return false;
        const uint64_t entry = a->fSrc[index];
        const uint64_t page = entry & phx::dcnzc::kPhysPageMask;
        if (entry != (page | phx::dcnzc::kPteLeafFlags) || !phx::dcnzc::validPhysPage(page)) return false;
        phys = page;
        return true;
    }

private:
    static bool geometryMatches(const ModeEntry &m, const VerifiedBacking &b) {
        return m.backingW == b.width && m.backingH == b.height && m.pitch == b.pitch;
    }

    scanout::Backing toScanout(const VerifiedBacking &b) {
        scanout::Backing s;
        s.present = true;
        s.surfaceID = b.surfaceID;
        s.pixelFormat = b.pixelFormat;
        s.width = b.width;
        s.height = b.height;
        s.pitchBytes = b.pitch;
        s.tables = &fTables.view;
        s.physPage = &Adapter::physPage;
        s.physCtx = this;
        s.reservedPtes = fCursorPtes;
        s.reservedPageStart = fCursorStart;
        s.reservedPageCount = fCursorCount;
        return s;
    }

    // Validate #30's table before the transaction copies it: every entry must be exactly one
    // valid page with this build's leaf flags. All-or-nothing; the count must be the span.
    bool decodeTable(const uint64_t *src, uint32_t count, uint32_t &written) {
        written = 0;
        fSrc = nullptr;
        fSrcCount = 0;
        if (!src || !count || count > scanout::kMaxPages ||
            count > phx::dcnzc::kMaxScanoutPages)
            return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t page = src[i] & phx::dcnzc::kPhysPageMask;
            if (src[i] != (page | phx::dcnzc::kPteLeafFlags) || !phx::dcnzc::validPhysPage(page))
                return false;
        }
        fSrc = src;
        fSrcCount = count;
        written = count;
        return true;
    }

    void bind(const ModeEntry &mode, const VerifiedBacking &b) {
        fBoundMode = mode;
        fBoundMode.backingW = b.width;
        fBoundMode.backingH = b.height;
        fBoundMode.pitch = b.pitch;
        fLease = b.lease;
        if (fRelease) return;          // a hook frees it at a proven release point; nothing to track here
        ++fLeasesHeld;                 // no hook yet: held, never guessed at
    }
    void releaseLease(uint64_t lease) {
        if (!lease) return;
        if (fRelease) { fRelease(fReleaseCtx, lease); ++fReleased; return; }
        // No hook yet: the release point arrived but nothing can free the pin. It stays with #30
        // (a leak is safe; freeing pages under a scanning pipe is not), and is counted as such.
        if (fLeasesHeld) --fLeasesHeld;
        ++fLeaked;
    }

    void fail(Outcome &o, Admission why) {
        o.admission = why;
        fPending = false;
        fPendingClock = false;
        ++fFailures;
    }

    scanout::Session *fSession = nullptr;
    uint64_t (*fNow)(void *) = nullptr;
    void *fNowCtx = nullptr;
    void (*fRelease)(void *, uint64_t) = nullptr;
    void *fReleaseCtx = nullptr;
    TableSetBuffer fTables{};
    const uint64_t *fSrc = nullptr;   // #30's table for the duration of one handoff call
    uint32_t fSrcCount = 0;
    const uint64_t *fCursorPtes = nullptr;
    uint32_t fCursorStart = 0;
    uint32_t fCursorCount = 0;
    Outcome fLast{};
    phx::dcnzc::HandoffResult fLastResult = phx::dcnzc::HandoffResult::None;
    ModeEntry fPendingMode{}, fBoundMode{};
    uint64_t fLease = 0, fPendingNs = 0, fReleased = 0;
    uint32_t fFailures = 0, fLeasesHeld = 0;
    uint64_t fLeaked = 0;
    bool fTrial = false, fPending = false, fPendingClock = false;
    bool fResumePending = false, fSuspended = false;
};

}  // namespace present
}  // namespace hidpi
}  // namespace phx
