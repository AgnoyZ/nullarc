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

#include "vcn/phx_av1_probs.h"
#include "vcn/phx_h264_vcn.h"
#include "vcn/phx_hevc_vcn.h"
#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_session.h"
#include "vcn/phx_vp9_probs.h"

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
        {PHXN_VCN_CODEC_VP9, 320, 240, 8, 64},
        {PHXN_VCN_CODEC_VP9, 1920, 1080, 8, 64},
        {PHXN_VCN_CODEC_VP9, 1920, 1080, 10, 64},
        {PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 64},
        {PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 64},
        {PHXN_VCN_CODEC_AV1, 320, 240, 8, 64},
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 64},
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 10, 64},
        {PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 64},
        {PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 64},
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
        {PHXN_VCN_CODEC_VP9, 1920, 1080, 8, 8},
        {PHXN_VCN_CODEC_VP9, 1920, 1080, 10, 8},
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 8},
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 10, 8},
    };
    for (const RefCase &g : cases) {
        SessionParams params{};
        params.codec = (g.codec == PHXN_VCN_CODEC_AVC1)
                           ? Codec::H264
                           : (g.codec == PHXN_VCN_CODEC_HVC1 ? Codec::Hevc
                              : (g.codec == PHXN_VCN_CODEC_VP9 ? Codec::Vp9 : Codec::Av1));
        params.maxWidth = g.width;
        params.maxHeight = g.height;
        params.maxNumRef = g.refs;
        params.maxBitDepth = static_cast<uint8_t>(g.bitDepth);
        const uint64_t planned =
            coherentHwContextBytes(g.codec, g.width, g.height, g.bitDepth, g.refs);
        assert(planned != 0);
        assert(planned == hwContextSize(params));
        if (g.codec == PHXN_VCN_CODEC_VP9)
            assert(planned == vp9HwContextSize(g.bitDepth));
        if (g.codec == PHXN_VCN_CODEC_AV1)
            assert(planned == av1HwContextSize(1));
    }
    assert(coherentVp9HwContextBytes(8) == 10857728ull);
    assert(coherentVp9HwContextBytes(10) == 10923264ull);
    assert(coherentAv1HwContextBytes(1) == 36389888ull);
    assert(coherentAv1HwContextBytes(0) == 36416512ull);
    assert(coherentAv1HwContextBytes(2) == 36688896ull);
    assert(coherentVp9HwContextBytes(7) == 0);
    assert(coherentAv1HwContextBytes(3) == 0);
    assert(coherentEmbeddedBytesForCodec(PHXN_VCN_CODEC_VP9) == 3584ull);
    assert(coherentEmbeddedBytesForCodec(PHXN_VCN_CODEC_AV1) == 25344ull);
    assert(coherentEmbeddedBytesForCodec(PHXN_VCN_CODEC_HVC1) == 4096ull);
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

// Audit of the VP9/AV1 arena budgets against the live 58 MiB BAR0 residual and the 128 MiB Stage
// 10A system-page pool. Geometry matches the decoders: Mesa ac_vcn_dec_dpb_alignment is 64 for
// VP9/AV1 at both depths, and the hardware context is fixed per codec/depth (AV1 VER_1 on 4.0.2).
void testVp9Av1ArenaBudgets() {
    const uint64_t legacy = kLegacyBar0CoherentPoolBytes;
    const uint64_t maxPool = kMaxCoherentPoolBytes;
    assert(legacy == 60817408ull);
    assert(maxPool == 134217728ull);

    struct BudgetCase {
        uint32_t codec;
        uint32_t width;
        uint32_t height;
        uint32_t bitDepth;
        uint32_t refs;
        uint32_t slots58;
        uint32_t slots128;
    };
    const BudgetCase cases[] = {
        // 1080p VP9 (Mesa hardware context 10.36 / 10.42 MiB).
        {PHXN_VCN_CODEC_VP9, 1920, 1080, 8, 8, 14, 14},
        {PHXN_VCN_CODEC_VP9, 1920, 1080, 10, 8, 0, 11},
        {PHXN_VCN_CODEC_VP9, 1920, 1080, 10, 4, 7, 7},
        {PHXN_VCN_CODEC_VP9, 1920, 1080, 8, 2, 7, 7},
        // 1080p AV1 (Mesa VCN 4.0.2 VER_1 hardware context 36,389,888 bytes ~34.70 MiB).
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 8, 0, 22},
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 10, 8, 0, 15},
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 4, 18, 18},
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 2, 15, 15},
        {PHXN_VCN_CODEC_AV1, 1920, 1080, 10, 2, 0, 9},
        // 4K VP9 / AV1: some low-reference-depth 8-bit streams fit 128 MiB, none fit 58 MiB.
        {PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 2, 0, 4},
        {PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 4, 0, 6},
        {PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 2, 0, 4},
        {PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 2, 0, 6},
        {PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 4, 0, 8},
        {PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 8, 0, 0},
        {PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 4, 0, 0},
        {PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 8, 0, 0},
        {PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 2, 0, 0},
        {PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 4, 0, 0},
        {PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8, 0, 0},
    };
    for (const BudgetCase &c : cases) {
        const uint32_t s58 = coherentDpbSlotsForStream(c.codec, c.width, c.height, c.bitDepth,
                                                       c.refs, legacy);
        const uint32_t s128 = coherentDpbSlotsForStream(c.codec, c.width, c.height, c.bitDepth,
                                                        c.refs, maxPool);
        assert(s58 == c.slots58);
        assert(s128 == c.slots128);
        if (s128 != 0) {
            assert(s128 >= c.refs + 1u && s128 <= PHXN_VCN_MAX_DPB);
            const uint64_t charge128 =
                coherentKernelArenaBytes(c.width, c.height, c.bitDepth, s128);
            const uint64_t need =
                coherentClientArenaBytes(c.codec, c.width, c.height, c.bitDepth, c.refs);
            assert(charge128 <= maxPool && charge128 >= need);
        }
        if (s58 != 0) {
            assert(s58 >= c.refs + 1u && s58 <= PHXN_VCN_MAX_DPB);
            const uint64_t charge58 =
                coherentKernelArenaBytes(c.width, c.height, c.bitDepth, s58);
            const uint64_t need =
                coherentClientArenaBytes(c.codec, c.width, c.height, c.bitDepth, c.refs);
            assert(charge58 <= legacy && charge58 >= need);
        }
    }

    // Exact client high-water marks for the 1080p VP9/AV1 audit (session + hw ctx + embedded +
    // 64 KiB bitstream + 4 KiB IB + (refs+2) linear surfaces + 64 KiB margin).
    assert(coherentClientArenaBytes(PHXN_VCN_CODEC_VP9, 1920, 1080, 8, 8) == 44550912ull);
    assert(coherentClientArenaBytes(PHXN_VCN_CODEC_VP9, 1920, 1080, 10, 8) == 73861888ull);
    assert(coherentClientArenaBytes(PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 8) == 70104832ull);
    assert(coherentClientArenaBytes(PHXN_VCN_CODEC_AV1, 1920, 1080, 10, 8) == 99350272ull);
    assert(coherentClientArenaBytes(PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 8) == 136465152ull);
    assert(coherentClientArenaBytes(PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 8) == 162019072ull);

    // Refuse a ninth reference slot on the VP9/AV1 eight-slot path rather than mis-planning it.
    assert(coherentClientArenaBytes(PHXN_VCN_CODEC_VP9, 1920, 1080, 8, 9) == 0);
    assert(coherentClientArenaBytes(PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 9) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 9, maxPool) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 1920, 1080, 8, 9, maxPool) == 0);

    // A 58 MiB pool refuses an AV1 1080p stream that needs 66.86 MiB for 8 refs (fallback), while
    // the same stream fits the 128 MiB live pool; 4K VP9/AV1 with the full 8-reference map need
    // ~130/155 MiB and are refused on both pools, so VT fails closed to software before CREATE.
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 8, legacy) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 8, maxPool) != 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 8, maxPool) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 8, maxPool) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 8, maxPool) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8, maxPool) == 0);
}

} // namespace

int main() {
    testSurfaceSizingMatchesDecoders();
    testHwContextSizingMatchesSession();
    testKernelChargeMatchesDeviceFormula();
    testLegacyBar0PoolBoundary();
    testMaxPoolFits4KMain();
    testMaxPoolRefusesOversized();
    testVp9Av1ArenaBudgets();
    printf("test_phx_vcn_coherent_arena: all checks passed\n");
    return 0;
}
