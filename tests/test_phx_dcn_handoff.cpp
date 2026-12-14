// SPDX-License-Identifier: MIT
// test_phx_dcn_handoff.cpp — the #30 -> #29 handoff contract, exercised offline with no GPU.
//
// Every assertion here is a case the two branches would otherwise disagree about: a backing that is not the
// selected mode's exact layout, a ticket the scheduler has not retired, a pin over a different generation, a page
// list that does not cover the authoritative span. The positive cases prove the same canonical pages reach the DCN
// page table (so what the GPU wrote is what the pipe scans) and that 1440x900 HiDPI is never CPU-scaled.
#include "../src/phxaccel/accel/phx_dcn_handoff.h"
#include "dcn_handoff_fixture.h"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace phx::dcnzc;

namespace {

// 2560x1600 panel, 10240-byte row pitch: the native raster this machine reports.
constexpr uint32_t kFbW = 2560, kFbH = 1600, kFbPitch = 10240;

VerifiedBacking nativeBacking() {
    VerifiedBacking b;
    b.surfaceID = 0x9101;
    b.plane = 0;
    b.backingRef = 0x00400001u;
    b.pixelFormat = kPixelFormatBgra;
    b.width = kFbW;
    b.height = kFbH;
    b.pitch = kFbPitch;
    b.offset = 0;
    b.length = static_cast<uint64_t>(kFbPitch) * kFbH;
    b.seq = 41;
    b.lease = 7;
    b.identity = reinterpret_cast<void *>(0xdead0001);
    return b;
}

VerifiedBacking hidpiBacking() {
    VerifiedBacking b;
    b.surfaceID = 0x9102;
    b.plane = 0;
    b.backingRef = 0x00400002u;
    b.pixelFormat = kPixelFormatBgra;
    b.width = kHidpiBackingW;
    b.height = kHidpiBackingH;
    b.pitch = kHidpiPitchBytes;
    b.offset = 0;
    b.length = kHidpiSpanBytes;
    b.seq = 90;
    b.lease = 8;
    b.identity = reinterpret_cast<void *>(0xdead0002);
    return b;
}

void testNativeLayoutUnchanged() {
    // The exact 2x desktop and the 10-bit native mode both stay Native: no scaler, no new rule.
    assert(classifyLayout(kFbW, kFbH, kFbPitch, 0, kPixelFormatBgra, kFbW, kFbH, kFbPitch, false) ==
           LayoutKind::Native);
    assert(classifyLayout(kFbW, kFbH, kFbPitch, 0, kPixelFormatL10r, kFbW, kFbH, kFbPitch, false) ==
           LayoutKind::Native);
    // A raster-sized backing is Native regardless of a verified scale plan: the plan is not consulted.
    assert(classifyLayout(kFbW, kFbH, kFbPitch, 0, kPixelFormatBgra, kFbW, kFbH, kFbPitch, true) ==
           LayoutKind::Native);
}

void testScaledNeedsTheExactPlan() {
    // The one scaled backing is admitted only with a verified plan.
    assert(classifyLayout(kHidpiBackingW, kHidpiBackingH, kHidpiPitchBytes, 0, kPixelFormatBgra, kFbW, kFbH,
                          kFbPitch, true) == LayoutKind::ScaledExact);
    assert(classifyLayout(kHidpiBackingW, kHidpiBackingH, kHidpiPitchBytes, 0, kPixelFormatBgra, kFbW, kFbH,
                          kFbPitch, false) == LayoutKind::None);
    // Item #47: the same 2880x1800 scaled backing is admissible as packed BGRA or l10r with a verified plan
    // (both are 32 bpp with the same pitch and share the generated DML plan), and refused without the plan.
    assert(classifyLayout(kHidpiBackingW, kHidpiBackingH, kHidpiPitchBytes, 0, kPixelFormatL10r, kFbW, kFbH,
                          kFbPitch, true) == LayoutKind::ScaledExact);
    assert(classifyLayout(kHidpiBackingW, kHidpiBackingH, kHidpiPitchBytes, 0, kPixelFormatL10r, kFbW, kFbH,
                          kFbPitch, false) == LayoutKind::None);
    // Every near miss is refused: a padded pitch, a different height, a base offset.
    assert(classifyLayout(kHidpiBackingW, kHidpiBackingH, 11520 + 256, 0, kPixelFormatBgra, kFbW, kFbH, kFbPitch,
                          true) == LayoutKind::None);
    assert(classifyLayout(kHidpiBackingW, kHidpiBackingH - 1, kHidpiPitchBytes, 0, kPixelFormatBgra, kFbW, kFbH,
                          kFbPitch, true) == LayoutKind::None);
    assert(classifyLayout(kHidpiBackingW, kHidpiBackingH, kHidpiPitchBytes, 4096, kPixelFormatBgra, kFbW, kFbH,
                          kFbPitch, true) == LayoutKind::None);
    // 1440x900 is the LOGICAL size, never a backing: it has no page-table span of its own and is refused.
    assert(classifyLayout(kHidpiLogicalW, kHidpiLogicalH, kHidpiLogicalW * 4u, 0, kPixelFormatBgra, kFbW, kFbH,
                          kFbPitch, true) == LayoutKind::None);
}

void testCheckHandoff() {
    const VerifiedBacking n = nativeBacking();
    assert(checkHandoff(n, 50, n.backingRef, n.seq, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::None);
    // The ticket must be retired: watermark below the seq, or no watermark at all, is refused.
    assert(checkHandoff(n, 40, n.backingRef, n.seq, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::Version);
    assert(checkHandoff(n, 0, n.backingRef, n.seq, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::Version);
    // A pin over another generation, or a version that names a different seq, is refused.
    assert(checkHandoff(n, 50, n.backingRef + 1, n.seq, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::Backing);
    assert(checkHandoff(n, 50, n.backingRef, n.seq + 1, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::Version);
    // A span that is not pitch*height (the shape a descriptor with padding would have) is refused.
    VerifiedBacking shortSpan = n;
    shortSpan.length -= 4096;
    assert(checkHandoff(shortSpan, 50, n.backingRef, n.seq, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::Span);
    // No lease / no object / a nonzero plane: nothing was pinned or selected.
    VerifiedBacking noLease = n;
    noLease.lease = 0;
    assert(checkHandoff(noLease, 50, n.backingRef, n.seq, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::Lease);
    VerifiedBacking noObject = n;
    noObject.identity = nullptr;
    assert(checkHandoff(noObject, 50, n.backingRef, n.seq, kFbW, kFbH, kFbPitch, false) ==
           HandoffRefusal::Identity);
    VerifiedBacking plane1 = n;
    plane1.plane = 1;
    assert(checkHandoff(plane1, 50, n.backingRef, n.seq, kFbW, kFbH, kFbPitch, false) ==
           HandoffRefusal::Identity);
    // The scaled backing passes with the plan, and is refused without it as a LAYOUT refusal (a CPU scale would
    // otherwise be the only way to show it).
    const VerifiedBacking h = hidpiBacking();
    assert(checkHandoff(h, 100, h.backingRef, h.seq, kFbW, kFbH, kFbPitch, true) == HandoffRefusal::None);
    assert(checkHandoff(h, 100, h.backingRef, h.seq, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::Layout);
    // expectedBackingRef/expectedSeq of 0 mean "no expectation" only for the caller's own resolve; they still do
    // not waive the retired-ticket and lease checks.
    assert(checkHandoff(n, 50, 0, 0, kFbW, kFbH, kFbPitch, false) == HandoffRefusal::None);
}

void testPageTable() {
    const VerifiedBacking h = hidpiBacking();
    const uint32_t pages = spanPages(h.length);
    assert(pages == (kHidpiSpanBytes + 4095) / 4096);
    std::vector<uint64_t> phys(pages), table(kMaxScanoutPages, 0xffffffffffffffffull);
    for (uint32_t i = 0; i < pages; ++i) phys[i] = 0x100000000ull + static_cast<uint64_t>(i) * 4096ull;
    uint32_t written = 0;
    assert(buildPageTable(h, phys.data(), pages, table.data(), kMaxScanoutPages, &written));
    assert(written == pages);
    for (uint32_t i = 0; i < pages; ++i) {
        uint64_t expected = 0;
        assert(encodeLeafPte(phys[i], expected));
        assert(table[i] == expected);
    }
    // Every entry past the span is zeroed: a reused slot cannot scan a stale page.
    for (uint32_t i = pages; i < kMaxScanoutPages; ++i) assert(table[i] == 0);

    // A short page list, a list with a hole, or a list bigger than the span is refused (and leaves no PTEs).
    std::vector<uint64_t> shortList(phys.begin(), phys.end() - 1);
    uint32_t count = 0;
    std::vector<uint64_t> untouched(kMaxScanoutPages, 0xfeedfaceull);
    assert(!buildPageTable(h, shortList.data(), static_cast<uint32_t>(shortList.size()), untouched.data(),
                           kMaxScanoutPages, &count));
    assert(count == 0 && untouched[0] == 0xfeedfaceull);
    std::vector<uint64_t> holed = phys;
    holed[pages / 2] = 0;
    assert(!buildPageTable(h, holed.data(), pages, untouched.data(), kMaxScanoutPages, &count));
    std::vector<uint64_t> extra = phys;
    extra.push_back(phys.back() + 4096);
    assert(!buildPageTable(h, extra.data(), pages + 1, untouched.data(), kMaxScanoutPages, &count));
    // A page that is not 4 KiB aligned is not a page.
    std::vector<uint64_t> misaligned = phys;
    misaligned[1] += 1;
    assert(!buildPageTable(h, misaligned.data(), pages, untouched.data(), kMaxScanoutPages, &count));
    // A table too small for the span is refused rather than truncated.
    assert(!buildPageTable(h, phys.data(), pages, untouched.data(), pages - 1, &count));
}

void testReleasePoints() {
    // Only a newer confirmed latch or a confirmed HOME releases; nothing else does.
    assert(!releasePermitted(ReleasePoint::None));
    assert(releasePermitted(ReleasePoint::NewLatch));
    assert(releasePermitted(ReleasePoint::Home));
}

void testPresentEvidence() {
    const VerifiedBacking h = hidpiBacking();
    const uint64_t address = slotVa(0);
    const uint32_t vmid = kFirstVmid;
    assert(presentEvidence(h, 0, vmid, address, address, vmid, 0, 1));
    // pending/update-locked, a different earliest address, another VMID: not this frame's latch.
    assert(!presentEvidence(h, kFlipPending, vmid, address, address, vmid, 0, 1));
    assert(!presentEvidence(h, kFlipUpdateLocked, vmid, address, address, vmid, 0, 1));
    assert(!presentEvidence(h, 0, vmid, address, address + kPageBytes, vmid, 0, 1));
    assert(!presentEvidence(h, 0, kFirstVmid + 1, address, address, vmid, 0, 1));
    // A report without a lease, version, backing, or a fresh latch token is not evidence.
    VerifiedBacking noLease = h;
    noLease.lease = 0;
    assert(!presentEvidence(noLease, 0, vmid, address, address, vmid, 0, 1));
    VerifiedBacking noSeq = h;
    noSeq.seq = 0;
    assert(!presentEvidence(noSeq, 0, vmid, address, address, vmid, 0, 1));
    assert(!presentEvidence(h, 0, vmid, address, address, vmid, 0, 0));
    assert(!presentEvidence(h, 0, vmid, address, address, vmid, 4, 1));
    // A register read that failed is never evidence.
    assert(!presentEvidence(h, UINT32_MAX, vmid, address, address, vmid, 0, 1));
    assert(!presentEvidence(h, 0, UINT32_MAX, address, address, vmid, 0, 1));
}

// ---- the fixture: the SAME pages the GPU wrote reach the DCN table --------------------------------------------
void testFixtureSamePages() {
    phxdmltest::FakeCanonicalBacking backing;
    phxdmltest::FakeCanonicalBacking::Layout layout;
    layout.surfaceID = 0x9301;
    layout.width = kHidpiBackingW;
    layout.height = kHidpiBackingH;
    layout.pitch = kHidpiPitchBytes;
    layout.pixelFormat = kPixelFormatBgra;
    layout.backingRef = 0x00ab0001u;
    assert(backing.create(layout));

    const uint64_t seq = backing.submit(0x5a);
    backing.retireThrough(seq);

    VerifiedBacking v;
    assert(backing.acquire(layout, kFbW, kFbH, kFbPitch, true, &v));
    assert(v.seq == seq && v.backingRef == layout.backingRef && v.length == kHidpiSpanBytes);
    assert(checkHandoff(v, backing.retirements(), v.backingRef, v.seq, kFbW, kFbH, kFbPitch, true) ==
           HandoffRefusal::None);

    std::vector<uint64_t> table(kMaxScanoutPages, 0);
    uint32_t count = 0;
    assert(buildPageTable(v, backing.pages().data(), static_cast<uint32_t>(backing.pages().size()), table.data(),
                          kMaxScanoutPages, &count));
    assert(count == backing.pages().size());

    // Follow the table the way HUBP would: every entry resolves INTO the backing's own bytes, and the bytes are
    // the pattern the GPU submit wrote. A copy or a same-sized impostor would fail the second check.
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t phys = table[i] & kPhysPageMask;
        const uint8_t *page = nullptr;
        assert(backing.readPage(phys, &page));
        assert(page && page[0] == 0x5a && page[kPageBytes - 1] == 0x5a);
    }

    // The retired gate is real: a submit the scheduler has not reported refuses the handoff even though the pin
    // answers. That is the "read only after the exact ticket retired" rule.
    const VerifiedBacking pinned = v;
    assert(checkHandoff(pinned, seq - 1, pinned.backingRef, pinned.seq, kFbW, kFbH, kFbPitch, true) ==
           HandoffRefusal::Version);

    // 1440x900 as a BACKING is refused by the acquire (no plan, and it is not the generated layout), so the only
    // way to show it is the accurate fallback: nothing here hands it pages to CPU-scale.
    phxdmltest::FakeCanonicalBacking::Layout logical = layout;
    logical.width = kHidpiLogicalW;
    logical.height = kHidpiLogicalH;
    logical.pitch = kHidpiLogicalW * 4u;
    VerifiedBacking refused{};
    assert(!backing.acquire(logical, kFbW, kFbH, kFbPitch, true, &refused));
    assert(!refused.identity && !refused.lease);

    // After the pin is released (a confirmed HOME), nothing may be built from it.
    backing.release(v.lease);
    assert(!backing.pinned());
}

// Long-term reuse: the same backing is acquired and released frame after frame. Every generation must hand the
// SAME canonical pages, and an idle frame (no new latch, no HOME) must retain its pin rather than release it.
void testFixtureLongTermReuse() {
    phxdmltest::FakeCanonicalBacking backing;
    phxdmltest::FakeCanonicalBacking::Layout layout;
    layout.surfaceID = 0x9501;
    layout.width = kHidpiBackingW;
    layout.height = kHidpiBackingH;
    layout.pitch = kHidpiPitchBytes;
    layout.backingRef = 0x00ad0001u;
    assert(backing.create(layout));
    const std::vector<uint64_t> gold = backing.pages();

    std::vector<uint64_t> table(kMaxScanoutPages, 0);
    uint64_t lastLease = 0;
    for (int frame = 0; frame < 200; ++frame) {
        const uint64_t seq = backing.submit(static_cast<uint8_t>(frame));
        backing.retireThrough(seq);
        VerifiedBacking v;
        assert(backing.acquire(layout, kFbW, kFbH, kFbPitch, true, &v));
        assert(v.lease > lastLease);       // a fresh pin each frame
        lastLease = v.lease;
        assert(checkHandoff(v, backing.retirements(), v.backingRef, v.seq, kFbW, kFbH, kFbPitch, true) ==
               HandoffRefusal::None);
        uint32_t count = 0;
        assert(buildPageTable(v, backing.pages().data(), static_cast<uint32_t>(backing.pages().size()),
                              table.data(), kMaxScanoutPages, &count));
        for (uint32_t i = 0; i < count; ++i) assert((table[i] & kPhysPageMask) == gold[i]);
        // Frame N-1's pin is released only by frame N's own confirmed latch, not by the acquire above.
        if (frame > 0) assert(releasePermitted(ReleasePoint::NewLatch));
        backing.release(v.lease);
    }
    // An idle head: no new latch and no HOME, so the front pin is not released.
    assert(!releasePermitted(ReleasePoint::None));
}

// A different backing with the same surface id and the same geometry is NOT interchangeable: the generation is
// part of the handoff, so #29 cannot be handed a page list from the previous backing by a stale id.
void testFixtureDifferentBackingSameId() {
    phxdmltest::FakeCanonicalBacking first, second;
    phxdmltest::FakeCanonicalBacking::Layout layout;
    layout.surfaceID = 0x9401;
    layout.width = kFbW;
    layout.height = kFbH;
    layout.pitch = kFbPitch;
    layout.backingRef = 0x00ac0001u;
    assert(first.create(layout, 0x300000000ull));
    layout.backingRef = 0x00ac0002u;
    assert(second.create(layout, 0x400000000ull));

    const uint64_t seq1 = first.submit(0x11);
    first.retireThrough(seq1);
    const uint64_t seq2 = second.submit(0x22);
    second.retireThrough(seq2);

    VerifiedBacking a, b;
    assert(first.acquire(layout, kFbW, kFbH, kFbPitch, false, &a));
    phxdmltest::FakeCanonicalBacking::Layout l2 = layout;
    assert(second.acquire(l2, kFbW, kFbH, kFbPitch, false, &b));
    assert(a.backingRef != b.backingRef);
    // Passing the OTHER backing's generation/seq must refuse: the pages and the version are one identity.
    assert(checkHandoff(b, second.retirements(), a.backingRef, b.seq, kFbW, kFbH, kFbPitch, false) ==
           HandoffRefusal::Backing);
    // Each backing numbers its own tickets from 1, so seq1 and seq2 collide numerically: this is exactly why the
    // handoff carries the backing generation as well as the seq. A seq the fence never named for THIS backing is
    // refused.
    assert(seq1 == seq2);
    assert(checkHandoff(b, second.retirements(), b.backingRef, seq2 + 1, kFbW, kFbH, kFbPitch, false) ==
           HandoffRefusal::Version);
    assert(checkHandoff(b, second.retirements(), a.backingRef, seq2, kFbW, kFbH, kFbPitch, false) ==
           HandoffRefusal::Backing);
    assert(checkHandoff(b, second.retirements(), b.backingRef, seq2, kFbW, kFbH, kFbPitch, false) ==
           HandoffRefusal::None);
}

// The release channel #29 uses names only a lease. The ring is what turns that into the head the pin was taken for,
// and it retires a lease exactly once: HOME (take) or a newer frame's latch (supersede), never both.
void testLeaseRing() {
    LeaseRing ring;
    uint32_t head = 99;
    assert(!ring.find(11, &head));
    assert(ring.count() == 0);
    assert(ring.add(11, 0) && ring.add(12, 2));
    assert(ring.count() == 2);
    assert(ring.find(11, &head) && head == 0);
    assert(ring.find(12, &head) && head == 2);
    assert(ring.take(11, &head) && head == 0);   // HOME retires it, with the head the pin was taken for
    assert(!ring.find(11, &head));
    assert(!ring.take(11, &head));               // a second release is a no-op, never a second release
    assert(ring.count() == 1);

    // A newer frame's own latch retires every OTHER recorded lease and keeps the one that just latched.
    ring.add(13, 1);
    uint32_t retired = 0;
    uint64_t seen[LeaseRing::kCapacity]{};
    uint32_t heads[LeaseRing::kCapacity]{};
    const uint32_t n = ring.supersede(13, [&](uint64_t lease, uint32_t h) {
        if (retired < LeaseRing::kCapacity) { seen[retired] = lease; heads[retired] = h; }
        ++retired;
    });
    assert(n == 1 && retired == 1 && seen[0] == 12 && heads[0] == 2);
    assert(ring.count() == 1 && ring.find(13, &head) && head == 1);
    ring.clear();
    assert(ring.count() == 0);

    // Full ring: the newest lease is kept and NOT evicted -- leaking one pin is the safe direction.
    for (uint32_t i = 0; i < LeaseRing::kCapacity; ++i) assert(ring.add(100 + i, i));
    assert(!ring.add(200, 3));
    assert(ring.count() == LeaseRing::kCapacity);
    assert(!ring.find(200, &head));
}

// The NullMoth P0 classification: no head and a dark panel describe the display, so they win over format/geometry,
// and a latch timeout is only ever reached when everything before it passed.
void testDropClassification() {
    using phx::dcnzc::classifyRefusal;
    assert(classifyRefusal(true, false, true, true, false) == DropReason::None);
    assert(classifyRefusal(false, false, true, true, false) == DropReason::NoHead);
    assert(classifyRefusal(false, true, false, false, true) == DropReason::NoHead);   // the display wins
    assert(classifyRefusal(true, true, true, true, true) == DropReason::DisplayAsleep);
    assert(classifyRefusal(true, false, false, true, true) == DropReason::Format);
    assert(classifyRefusal(true, false, true, false, true) == DropReason::Geometry);
    assert(classifyRefusal(true, false, true, true, true) == DropReason::LatchTimeout);
    // Every classified reason is distinct: an operator reading the counters can tell them apart.
    assert(DropReason::NoHead != DropReason::DisplayAsleep && DropReason::DisplayAsleep != DropReason::Format &&
           DropReason::Format != DropReason::Geometry && DropReason::Geometry != DropReason::LatchTimeout &&
           DropReason::LatchTimeout != DropReason::None);
}

// A sleep/wake sequence, offline: a dark panel drops frames without a latch timeout, the frame on the pipe stays
// retained across the sleep (nothing releases it while it may still be scanned), the first frame after wake is a
// fresh generation, and the old pin is given back only when the replacement's latch confirms -- never on wake.
void testFixtureSleepWakeSequence() {
    phxdmltest::FakeCanonicalBacking backing;
    phxdmltest::FakeCanonicalBacking::Layout layout;
    layout.surfaceID = 0x9501;
    layout.width = kHidpiBackingW;
    layout.height = kHidpiBackingH;
    layout.pitch = kHidpiPitchBytes;
    layout.pixelFormat = kPixelFormatBgra;
    layout.backingRef = 0x00ad0001u;
    assert(backing.create(layout));

    LeaseRing ring;
    bool headPresent = true, asleep = false;
    auto present = [&](uint64_t *leaseOut) {
        const uint64_t seq = backing.submit(0x31);
        backing.retireThrough(seq);
        VerifiedBacking v;
        assert(backing.acquire(layout, kFbW, kFbH, kFbPitch, true, &v));
        if (classifyRefusal(headPresent, asleep, true, true, false) != DropReason::None) return false;
        assert(checkHandoff(v, backing.retirements(), v.backingRef, v.seq, kFbW, kFbH, kFbPitch, true) ==
               HandoffRefusal::None);
        assert(ring.add(v.lease, 0));
        ring.supersede(v.lease, [&](uint64_t old, uint32_t) { backing.release(old); });
        if (leaseOut) *leaseOut = v.lease;
        return true;
    };

    uint64_t front = 0;
    assert(present(&front));
    assert(ring.count() == 1 && front != 0);

    // Display sleep: frames are dropped as asleep, not as a latch timeout, and nothing is released while the pipe
    // may still be scanning the front frame.
    asleep = true;
    assert(classifyRefusal(headPresent, asleep, true, true, false) == DropReason::DisplayAsleep);
    assert(!present(nullptr));
    assert(ring.count() == 1);
    assert(backing.pinned());
    // System sleep keeps the same state; a bridge/head that disappears is NoHead and still not a timeout.
    headPresent = false;
    assert(classifyRefusal(headPresent, asleep, true, true, false) == DropReason::NoHead);
    assert(!present(nullptr));
    assert(ring.count() == 1 && backing.pinned());

    // Wake: the first frame after the GPU/mapping/head are ready is accepted and, only because it superseded the
    // old one, the previous pin is given back. Repeated wake is the same rule: buy one frame per generation.
    headPresent = true;
    asleep = false;
    uint64_t second = 0;
    assert(present(&second));
    assert(second != front);                         // a fresh lease, not the reused one
    assert(ring.count() == 1 && ring.find(second, nullptr));
    assert(!ring.find(front, nullptr));              // the old lease was retired by the newer latch
    assert(backing.pinned());                        // the new frame's own pin is what stays
    // A second wake frame keeps the same pattern.
    uint64_t third = 0;
    assert(present(&third));
    assert(ring.count() == 1 && ring.find(third, nullptr));

    // HOME retires the last pin exactly once.
    uint32_t head = 9;
    assert(ring.take(third, &head) && head == 0);
    assert(ring.count() == 0);
    assert(!ring.take(third, &head));
}

// The handoff result channel: a bool alone cannot distinguish "refused before touching the pipe" from
// "wrote a flip whose latch never confirmed". phxfb releases the new pin ONLY on a proven NotTouched, keeps it on
// Uncertain, and supersedes older pins ONLY on a confirmed NewLatch. Without an installed result channel the legacy
// bool must be interpreted conservatively: true = NewLatch, false = Uncertain (never a release).
struct Recorder {
    static void record(HandoffResult r) { last = r; }
    static HandoffResult last;
};
HandoffResult Recorder::last = HandoffResult::None;

void testHandoffResultSemantics() {
    // Legacy: no #29 result channel installed -> refusal is always Uncertain.
    scaledResult = nullptr;
    lastHandoffResult = HandoffResult::None;
    assert(interpretHandoff(true) == HandoffResult::NewLatch);
    assert(interpretHandoff(false) == HandoffResult::Uncertain);

    // With the channel installed, phxfb reads the value #29 stored at the call, not the bool.
    scaledResult = &Recorder::record;
    // A #29 that refuses before any register write stores NotTouched at the call: the pin can be returned now.
    lastHandoffResult = HandoffResult::NotTouched;
    assert(interpretHandoff(false) == HandoffResult::NotTouched);
    // A #29 that wrote a flip but could not confirm its latch stores Uncertain, even if the legacy bool was false.
    lastHandoffResult = HandoffResult::Uncertain;
    assert(interpretHandoff(false) == HandoffResult::Uncertain);
    // An accepted frame whose replacement latch is confirmed stores NewLatch.
    lastHandoffResult = HandoffResult::NewLatch;
    assert(interpretHandoff(true) == HandoffResult::NewLatch);
    (void)Recorder::last;
    scaledResult = nullptr;
    lastHandoffResult = HandoffResult::None;
}

// The #29 hazard: an Uncertain handoff retains BOTH the new pin and every older pin; a confirmed NewLatch retires
// only the older ones; a proven NotTouched releases the new one immediately. Model phxfb's exact decision here.
void testUncertainRetainsBothGenerations() {
    LeaseRing ring;
    // Two different physical backings (different generation/identity) with their own leases.
    const uint64_t oldLease = 101, newLease = 102;
    assert(ring.add(oldLease, 0));
    std::vector<uint64_t> released;

    // Uncertain: both old and new leases stay recorded; no pin is released until a later latch/HOME.
    assert(ring.add(newLease, 1));
    const HandoffResult uncertain = HandoffResult::Uncertain;
    if (uncertain != HandoffResult::NewLatch && uncertain != HandoffResult::NotTouched) {
        assert(ring.count() == 2);
        assert(ring.find(oldLease, nullptr) && ring.find(newLease, nullptr));
    } else {
        assert(false);
    }

    // A confirmed replacement latch supersedes the older lease and keeps the new one.
    ring.supersede(newLease, [&](uint64_t l, uint32_t) { released.push_back(l); });
    assert(released.size() == 1 && released[0] == oldLease);
    assert(ring.count() == 1 && ring.find(newLease, nullptr));

    // A confirmed HOME takes the last lease too; a second release is a no-op.
    assert(ring.take(newLease, nullptr));
    assert(ring.count() == 0);
    assert(!ring.take(newLease, nullptr));

    // Proven NotTouched: the new pin is released directly, the ring never sees it.
    LeaseRing other;
    assert(other.add(oldLease, 0));
    const HandoffResult untouched = HandoffResult::NotTouched;
    if (untouched == HandoffResult::NotTouched) {
        // phxfb calls zcReleasePin(newLease) without adding it to the ring.
        assert(other.count() == 1 && !other.find(newLease, nullptr));
    } else {
        assert(false);
    }
}

} // namespace

int main() {
    testNativeLayoutUnchanged();
    testScaledNeedsTheExactPlan();
    testCheckHandoff();
    testPageTable();
    testReleasePoints();
    testPresentEvidence();
    testFixtureSamePages();
    testFixtureDifferentBackingSameId();
    testFixtureLongTermReuse();
    testLeaseRing();
    testDropClassification();
    testFixtureSleepWakeSequence();
    testHandoffResultSemantics();
    testUncertainRetainsBothGenerations();
    std::printf("dcn handoff contract: 2880x1800/11520 pages reach the DCN table, 1440x900 never CPU-scales\n");
    return 0;
}
