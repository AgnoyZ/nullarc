// SPDX-License-Identifier: MIT
// dcn_handoff_fixture.h — a fake registry backing + fake GPU write, for #29 to consume directly.
//
// The point of the fixture is identity, not simulation fidelity: it hands out a fixed page list for one layout,
// lets a "GPU submit" write a known pattern INTO THE PAGES THE BACKING OWNS, and then answers the same
// VerifiedBacking the kernel would. A test can therefore prove the DCN page table names exactly the pages the GPU
// wrote (not a same-sized copy), without a GPU, an IOSurface, or a kernel.
//
// What it deliberately does NOT model: real IOSurface authorization, real physical memory, real DSCL timing. Those
// belong to the two-process probe and the hardware trial. #29's scaled-transaction tests include this header for
// the backing half and keep their own MMIO/scaler doubles for everything else.
#pragma once
#include "../src/phxaccel/accel/phx_dcn_handoff.h"

#include <cstring>
#include <vector>

namespace phxdmltest {

using namespace phx::dcnzc;

// A canonical backing: one owner, one generation, a stable physical page list, and the bytes behind them.
class FakeCanonicalBacking {
public:
    struct Layout {
        uint32_t surfaceID = 0;
        uint32_t width = 0, height = 0, pitch = 0;
        uint32_t pixelFormat = kPixelFormatBgra;
        uint32_t backingRef = 0;
    };

    bool create(const Layout &layout, uint64_t physBase = 0x200000000ull) {
        if (!layout.surfaceID || !layout.width || !layout.height || !layout.pitch || !layout.backingRef)
            return false;
        const uint64_t span = static_cast<uint64_t>(layout.pitch) * layout.height;
        const uint32_t pages = spanPages(span);
        if (!pages || pages > kMaxScanoutPages) return false;
        layout_ = layout;
        span_ = span;
        pages_.resize(pages);
        bytes_.assign(static_cast<size_t>(pages) * kPageBytes, 0);
        for (uint32_t i = 0; i < pages; ++i) {
            // Not contiguous and never page 0: a fixture that handed out a linear run would hide a bug where the
            // code re-derives pages by adding 4 KiB instead of using the registry's list.
            pages_[i] = physBase + static_cast<uint64_t>(i) * 0x3000ull + 0x1000ull;
        }
        seq_ = 0;
        leaseToken_ = 0;
        pinned_ = false;
        return true;
    }

    // The producer's submit: a ticket writes `fill` into the backing's own bytes. The ticket is retired through
    // `retiredThrough` when the test says so; before that the pages exist but no frame may be read from them.
    uint64_t submit(uint8_t fill) {
        seq_ = ++lastSubmit_;
        std::memset(bytes_.data(), fill, bytes_.size());
        writtenBy_ = seq_;
        return seq_;
    }
    void retireThrough(uint64_t watermark) { retiredThrough_ = watermark; }
    uint64_t retirements() const { return retiredThrough_; }

    // The display's acquire: pins the backing and answers what the kernel would. `fbW/fbH/fbPitch` are the panel
    // raster's (the caller's own mode); `planVerified` admits the scaled layout, and without it the acquire of a
    // scaled backing fails because there is no plan to program.
    bool acquire(const Layout &requested, uint32_t fbW, uint32_t fbH, uint32_t fbPitch, bool planVerified,
                 VerifiedBacking *out) {
        if (!out) return false;
        *out = VerifiedBacking{};
        if (!pages_.size() || requested.surfaceID != layout_.surfaceID) return false;
        if (classifyLayout(requested.width, requested.height, requested.pitch, 0, requested.pixelFormat, fbW, fbH,
                           fbPitch, planVerified) == LayoutKind::None)
            return false;
        if (requested.width != layout_.width || requested.height != layout_.height ||
            requested.pitch != layout_.pitch || requested.pixelFormat != layout_.pixelFormat)
            return false;   // the caller disagrees with the canonical layout: refuse, never remap
        pinned_ = true;
        out->surfaceID = layout_.surfaceID;
        out->plane = 0;
        out->backingRef = layout_.backingRef;
        out->pixelFormat = layout_.pixelFormat;
        out->width = layout_.width;
        out->height = layout_.height;
        out->pitch = layout_.pitch;
        out->offset = 0;
        out->length = span_;
        out->seq = seq_;
        out->lease = ++leaseToken_;
        out->identity = this;
        return true;
    }

    // A released pin refuses further use, so a test can prove the DCN side stops naming it after HOME.
    void release(uint64_t lease) {
        if (lease == leaseToken_) pinned_ = false;
    }
    bool pinned() const { return pinned_; }

    const std::vector<uint64_t> &pages() const { return pages_; }
    const std::vector<uint8_t> &bytes() const { return bytes_; }
    uint64_t writtenBy() const { return writtenBy_; }
    uint64_t lastSubmit() const { return lastSubmit_; }

    // What a page-table entry would make the pipe read, without a GPU: the bytes at `phys`, or false when the
    // address is not part of this backing (the fixture's own integrity check, used by the tests).
    bool readPage(uint64_t phys, const uint8_t **bytesOut) const {
        for (size_t i = 0; i < pages_.size(); ++i) {
            if (pages_[i] == phys) {
                if (bytesOut) *bytesOut = bytes_.data() + i * kPageBytes;
                return true;
            }
        }
        return false;
    }

private:
    Layout layout_{};
    uint64_t span_ = 0;
    std::vector<uint64_t> pages_;
    std::vector<uint8_t> bytes_;
    uint64_t lastSubmit_ = 0;
    uint64_t writtenBy_ = 0;
    uint64_t seq_ = 0;
    uint64_t retiredThrough_ = 0;
    uint64_t leaseToken_ = 0;
    bool pinned_ = false;
};

} // namespace phxdmltest
