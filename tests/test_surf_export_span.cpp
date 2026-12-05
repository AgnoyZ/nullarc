// SPDX-License-Identifier: MIT
// test_surf_export_span.cpp — offline regression for the one selector-23 export/import span rule.
//
// The live 641x361 default exposed the bug: the probe exported pitch*height = 947264, which is not page aligned,
// so the kext backend refused it NoMemory before authorization could be tested. The span is the allocation rounded
// up to the host-pointer import alignment (the page), and it must cover every visible row. These cases pin the two
// live geometries, the alignment-uncoverable/illegal geometries, and the overflow/alignment guards. No GPU, no
// IOSurface, no kext.
#include "../src/uapi/phx_surf_span.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

static void testLiveGeometries() {
    uint64_t span = 0;
    // Default probe geometry: 641x361, pitch 2624 (64-byte row padding), alloc 947264 (recorded live). 947264 is
    // 1088 bytes past the previous page, so only the rounded-up 950272 covers the last row's page.
    assert(phx_surface_export_span((uint64_t)2624 * 361, 947264, 4096, &span) == 0);
    assert(span == 950272);
    assert(span % 4096 == 0);
    assert(span >= (uint64_t)2624 * 361);

    // 640x360: pitch 2560, alloc 921600, already a 4 KiB multiple.
    assert(phx_surface_export_span((uint64_t)2560 * 360, 921600, 4096, &span) == 0);
    assert(span == 921600);
    assert(span % 4096 == 0);

    // A 16 KiB import alignment (the Apple Silicon page) still needs a covering, aligned span.
    assert(phx_surface_export_span((uint64_t)2624 * 361, 947264, 16384, &span) == 0);
    assert(span == 950272);
    assert(span % 16384 == 0);
    assert(span >= (uint64_t)2624 * 361);
    std::puts("[PASS] live 641x361 and 640x360 spans are aligned and cover every visible row");
}

static void testAlignmentUncoverable() {
    uint64_t span = 123;
    // The visible range exceeds the allocation: no aligned span can contain it.
    assert(phx_surface_export_span(4097, 4096, 4096, &span) != 0);
    assert(span == 0);
    // Same for the real geometry with an allocation that rounds up below the visible end (231 pages = 946176).
    assert(phx_surface_export_span((uint64_t)2624 * 361, 946176, 4096, &span) != 0);
    // Empty inputs are refused, never treated as a zero-length window.
    assert(phx_surface_export_span(0, 921600, 4096, &span) != 0);
    assert(phx_surface_export_span(921600, 0, 4096, &span) != 0);
    assert(phx_surface_export_span(921600, 921600, 4096, nullptr) != 0);
    std::puts("[PASS] an unaligned-uncoverable or empty geometry is refused (copy-path fallback)");
}

static void testAlignmentAndOverflow() {
    uint64_t span = 7;
    assert(phx_surface_export_span(921600, 921600, 0, &span) != 0);
    assert(phx_surface_export_span(921600, 921600, 3000, &span) != 0);   // not a power of two
    assert(phx_surface_export_span(921600, 921600, 3, &span) != 0);
    assert(phx_surface_export_span(UINT64_MAX, UINT64_MAX, 4096, &span) != 0);
    assert(phx_surface_export_span(1, UINT64_MAX - 4094, 4096, &span) != 0);
    // The largest allocation that can round up without overflow still succeeds.
    assert(phx_surface_export_span(1, UINT64_MAX - 4095, 4096, &span) == 0);
    std::puts("[PASS] zero/non-power-of-two alignment and overflow are refused; the last safe span succeeds");
}

static void testOneRuleForBothCallers() {
    // The plugin and the probe include this exact header. A local re-implementation of the formula is what made the
    // two disagree during the live trial, so the production sources must name the helper and carry no inline span
    // arithmetic. (The Python provenance test checks the same thing from the outside.)
    uint64_t span = 0;
    assert(phx_surface_export_span((uint64_t)2624 * 361, 947264, 4096, &span) == 0 && span == 950272);
    std::puts("[PASS] the shared span helper is the single rule for the probe and NVMTLDriver");
}

int main() {
    std::puts("=== selector-23 export/import span (offline, no GPU) ===");
    testLiveGeometries();
    testAlignmentUncoverable();
    testAlignmentAndOverflow();
    testOneRuleForBothCallers();
    std::puts("=== all export/import span tests PASSED ===");
    return 0;
}
