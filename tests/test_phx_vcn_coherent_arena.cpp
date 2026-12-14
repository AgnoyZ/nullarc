//
//  test_phx_vcn_coherent_arena.cpp — pins the live-pool coherent-arena sizing model.
//
//  The planner in phx_vcn_coherent_arena.h mirrors two independent pieces of arithmetic:
//    * the kernel's Device::ctxArenaBytes charge (also mirrored by the fake kernel), and
//    * the client's real high-water allocation (surface geometry from the decoders' linear
//      NV12/P010 helpers, hw context from DecodeSession/Mesa's session sizing).
//  It also takes the live pool budget: PHXN_VCN_MAX_MC_ARENA (128 MiB, Stage 10A system pages) by
//  default, or the legacy 58 MiB BAR0 residual when a caller pins it. This test compares the
//  planner against those sources so a change on either side cannot silently make the plug-in
//  request an arena that does not match what the kernel charges or the decoder uses.
//
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "vcn/phx_h264_vcn.h"
#include "vcn/phx_hevc_vcn.h"
#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_session.h"

using namespace phx_vcn;

namespace {

struct Geometry {
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
    uint32_t align;
};

void testSurfaceSizingMatchesDecoders() {
    const Geometry cases[] = {
        {PHXN_VCN_CODEC_AVC1, 320, 240, 8, 32},
        {PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 32},
        {PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 32},
        {PHXN_VCN_CODEC_HVC1, 320, 240, 8, 32},
        {PHXN_VCN_CODEC_HVC1, 1920, 1080, 8, 32},
        {PHXN_VCN_CODEC_HVC1, 1920, 1080, 10, 64},
        {PHXN_VCN_CODEC_HVC1, 3840, 2160, 8, 32},
        {PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 64},
    };
    for (const Geometry &g : cases) {
        const uint64_t planned = coherentSurfaceBytes(g.width, g.height, g.bitDepth, g.align);
        const uint64_t decoder = (g.bitDepth == 10)
                                     ? linearP010SurfaceBytes(g.width, g.height, g.align)
                                     : linearNv12SurfaceBytes(g.width, g.height, g.align);
        assert(planned != 0);
        assert(planned == decoder);
        assert(coherentDpbAlignment(g.codec, g.bitDepth) == g.align);
    }
}

void testHwContextSizingMatchesSession() {
    struct RefCase {
        uint32_t codec;
        uint32_t width;
        uint32_t height;
        uint32_t bitDepth;
        uint32_t refs;
    };
    const RefCase cases[] = {
        {PHXN_VCN_CODEC_AVC1, 320, 240, 8, 2},
        {PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 4},
        {PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 1},
        {PHXN_VCN_CODEC_HVC1, 1920, 1080, 8, 4},
        {PHXN_VCN_CODEC_HVC1, 1920, 1080, 10, 2},
        {PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 1},
    };
    for (const RefCase &g : cases) {
        SessionParams params{};
        params.codec = (g.codec == PHXN_VCN_CODEC_AVC1) ? Codec::H264 : Codec::Hevc;
        params.maxWidth = g.width;
        params.maxHeight = g.height;
        params.maxNumRef = g.refs;
        params.maxBitDepth = static_cast<uint8_t>(g.bitDepth);
        const uint64_t planned =
            coherentHwContextBytes(g.codec, g.width, g.height, g.bitDepth, g.refs);
        assert(planned != 0);
        assert(planned == hwContextSize(params));
    }
}

void testKernelChargeMatchesDeviceFormula() {
    // Device::ctxArenaBytes (src/phxbringup/core/vcn/vcn_device.cpp), written out independently.
    struct SlotCase {
        uint32_t width;
        uint32_t height;
        uint32_t bitDepth;
        uint32_t slots;
    };
    const SlotCase cases[] = {
        {320, 240, 8, 4},
        {1920, 1080, 8, 8},
        {1920, 1080, 10, 4},
        {3840, 2160, 8, 3},
    };
    for (const SlotCase &g : cases) {
        uint64_t frame = (g.bitDepth == 10) ? static_cast<uint64_t>(g.width) * g.height * 3ull
                                           : static_cast<uint64_t>(g.width) * g.height * 3ull / 2ull;
        frame = (frame + 4095ull) & ~4095ull;
        const uint64_t expected = 128ull * 1024ull + 512ull * 1024ull + 4096ull + 4096ull +
                                  static_cast<uint64_t>(kCoherentArenaRingDwords) * 4ull +
                                  static_cast<uint64_t>(g.slots) * frame + frame;
        assert(coherentKernelArenaBytes(g.width, g.height, g.bitDepth, g.slots) == expected);
    }
}

struct Case {
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
    uint32_t refs;
};

// The Stage 7B cap is still available and still refuses everything that never fit the BAR0
// residual. A live kernel that reports 58 MiB keeps exactly this behaviour.
void testLegacyBar0PoolBoundary() {
    assert(kLegacyBar0CoherentPoolBytes == 0x03A00000ull);   // Stage 7A: 58 MiB above the windows

    const uint64_t pool = kLegacyBar0CoherentPoolBytes;
    const Case ok[] = {
        {PHXN_VCN_CODEC_AVC1, 320, 240, 8, 2},
        {PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 4},
        {PHXN_VCN_CODEC_HVC1, 1920, 1080, 8, 4},
        {PHXN_VCN_CODEC_HVC1, 1920, 1080, 10, 2},
        {PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 1},
        {PHXN_VCN_CODEC_HVC1, 3840, 2160, 8, 1},
    };
    for (const Case &c : ok) {
        const uint32_t slots =
            coherentDpbSlotsForStream(c.codec, c.width, c.height, c.bitDepth, c.refs, pool);
        assert(slots >= c.refs + 1u && slots <= PHXN_VCN_MAX_DPB);
        const uint64_t charge = coherentKernelArenaBytes(c.width, c.height, c.bitDepth, slots);
        assert(charge != 0 && charge <= pool);
    }

    // Streams the 58 MiB pool cannot hold stay refused when the budget is pinned to 58 MiB.
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 4, pool) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 2, pool) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 1920, 1080, 10, 8, pool) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 16, pool) == 0);
}

// Stage 10A: the live pool is up to PHXN_VCN_MAX_MC_ARENA (128 MiB). 4K H.264 / HEVC Main with four
// references and 4K HEVC Main10 P010 with two references now fit, each with a CREATE charge inside
// the pool.
void testMaxPoolFits4KMain() {
    assert(kMaxCoherentPoolBytes == PHXN_VCN_MAX_MC_ARENA);
    assert(PHXN_VCN_MAX_MC_ARENA == 128ull << 20);

    const Case ok[] = {
        {PHXN_VCN_CODEC_AVC1, 320, 240, 8, 2},
        {PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 4},
        {PHXN_VCN_CODEC_HVC1, 1920, 1080, 8, 4},
        {PHXN_VCN_CODEC_HVC1, 1920, 1080, 10, 2},
        {PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 4},    // 4K H.264 High, 4 refs, ~96 MiB client
        {PHXN_VCN_CODEC_HVC1, 3840, 2160, 8, 4},    // 4K HEVC Main, 4 refs, ~74 MiB client
        {PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 2},   // 4K HEVC Main10 P010, 2 refs, ~97 MiB client
    };
    for (const Case &c : ok) {
        const uint32_t slots = coherentDpbSlotsForStream(c.codec, c.width, c.height, c.bitDepth,
                                                         c.refs);   // default 128 MiB
        assert(slots >= c.refs + 1u && slots <= PHXN_VCN_MAX_DPB);
        const uint64_t charge = coherentKernelArenaBytes(c.width, c.height, c.bitDepth, slots);
        assert(charge != 0 && charge <= kMaxCoherentPoolBytes);
        // The planner's charge must also cover the client's real high-water allocation.
        const uint64_t need =
            coherentClientArenaBytes(c.codec, c.width, c.height, c.bitDepth, c.refs);
        assert(need != 0 && charge >= need);
    }
}

// Above 128 MiB the planner still refuses cleanly. 4K HEVC Main10 with three references is the
// subtle case: the client needs ~121 MiB but the kernel charges whole frame-sized slots, and the
// next slot (5 x ~24.9 MiB + one output frame) already exceeds the pool, so there is no valid count.
// 8K and 4K with sixteen references are far past the pool outright.
void testMaxPoolRefusesOversized() {
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 3) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 7680, 4320, 8, 1) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 16) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 0, 1080, 8, 1) == 0);

    // A budget below 1 MiB is invalid, not a tiny arena.
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 320, 240, 8, 2, 0) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 320, 240, 8, 2, (1ull << 20) - 1) == 0);
    // A budget above the wire bound is clamped, never used to plan a larger-than-ABI arena.
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 320, 240, 8, 2, 1ull << 40) != 0);
}

} // namespace

int main() {
    testSurfaceSizingMatchesDecoders();
    testHwContextSizingMatchesSession();
    testKernelChargeMatchesDeviceFormula();
    testLegacyBar0PoolBoundary();
    testMaxPoolFits4KMain();
    testMaxPoolRefusesOversized();
    printf("test_phx_vcn_coherent_arena: all checks passed\n");
    return 0;
}
