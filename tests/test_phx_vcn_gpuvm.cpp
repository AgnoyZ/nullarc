// SPDX-License-Identifier: MIT
// test_phx_vcn_gpuvm.cpp — Stage 2 dynamic per-BO VCN GPUVM planner (host-only, pure arithmetic).
//
// Pins the 4K HEVC Main10 P010 acceptance in dynamic mode (refs=2/3/4/6/8, ~101.7-255.2 MiB)
// against the unchanged coherent 128 MiB rejections, 4K VP9/AV1 8/10-bit budgets, dynamic quota
// boundaries (512 MiB/BO, 1 GiB/context, 2 GiB/connection), pool overrides, multi-stream counts
// and invalid-geometry refusals.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_gpuvm_budget.h"

using namespace phx_vcn;

namespace {

void test4KHevcMain10ExactBytes() {
    assert(gpuVmSurfaceBytes(3840, 2160, 10, 64) == 25067520ull);
    struct Case {
        uint32_t refs;
        uint64_t bytes;
    };
    const Case cases[] = {
        {2, 101685248ull},
        {3, 127275008ull},
        {4, 152864768ull},
        {6, 204044288ull},
        {8, 255223808ull},
    };
    for (const Case &c : cases) {
        assert(gpuVmStreamBytes(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, c.refs) == c.bytes);
        // Dynamic mode accepts every SPS reference count with unknown pool (quota-bounded).
        assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, c.refs) == c.refs);
        assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, c.refs,
                                      kGpuVmConnCap) == c.refs);
        assert(gpuVmStreamFitsPool(c.bytes, 0));
        assert(gpuVmStreamFitsPool(c.bytes, 2ull << 30));
    }
    // The coherent 128 MiB ceiling still refuses refs >= 3 and only accepts refs=2 at slots=4.
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 2) == 4);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 3) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 4) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 6) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 8) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 2,
                                     kLegacyBar0CoherentPoolBytes) == 0);
}

void test4KVp9Av1Budgets() {
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 8) == 261868288ull);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8) == 287356672ull);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 8) == 136465152ull);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 8) == 162019072ull);
    // Dynamic accepts all four 4K VP9/AV1 streams (refs=8) with the full quotas.
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 8) == 8);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8) == 8);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 8) == 8);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 8) == 8);
    // Coherent 128 MiB still refuses every 4K VP9/AV1 stream with 8 references.
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 8) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 3840, 2160, 8, 8) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 8) == 0);
}

void testQuotasAndPoolBounds() {
    assert(kGpuVmMaxBoBytes == 512ull << 20);
    assert(kGpuVmCtxCap == 1ull << 30);
    assert(kGpuVmConnCap == 2ull << 30);

    // Unknown pool (0) plans against the 2 GiB connection quota; an explicit pool tightens it.
    assert(gpuVmEffectivePool(0) == kGpuVmConnCap);
    assert(gpuVmEffectivePool(8ull << 30) == kGpuVmConnCap);
    assert(gpuVmEffectivePool(256ull << 20) == 256ull << 20);

    const uint64_t m10_3 = 127275008ull;
    const uint64_t m10_8 = 255223808ull;
    // refs=3 fits a 128 MiB pool; refs=4 does not (152.86 MiB > 128 MiB).
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 3, 128ull << 20) == 3);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 4, 128ull << 20) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 8, 128ull << 20) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 8, 256ull << 20) == 8);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 8, 255223807ull) == 0);

    // Context cap (1 GiB) and connection cap (2 GiB) refuse an oversized per-stream budget.
    assert(gpuVmStreamFitsPool(kGpuVmCtxCap, 0));
    assert(!gpuVmStreamFitsPool(kGpuVmCtxCap + 1ull, 0));
    assert(!gpuVmStreamFitsPool(kGpuVmConnCap + 1ull, 0));
    assert(!gpuVmStreamFitsPool(0, 0));
    assert(gpuVmStreamFitsPool(m10_3, 0, kGpuVmConnCap, 1024ull) == false);   // ctxCap override
    assert(gpuVmStreamFitsPool(1024ull, 0, 2048ull, 4096ull) == true);

    // Multi-stream: equal streams against the connection quota (capped by 8 contexts/conn).
    assert(gpuVmStreamsForConnection(m10_8, 0) == 8);
    assert(gpuVmStreamsForConnection(m10_8, 1ull << 30) == 4);
    assert(gpuVmStreamsForConnection(287356672ull, 0) == 7);   // 4K AV1 10-bit refs=8
    assert(gpuVmStreamsForConnection(kGpuVmCtxCap, 0) == 2);
    assert(gpuVmStreamsForConnection(kGpuVmConnCap, 0) == 0);   // exceeds the 1 GiB per-context cap
    // Two 4K Main10 refs=8 streams fit the 2 GiB connection quota with headroom.
    assert(2ull * m10_8 < kGpuVmConnCap);
    assert(8ull * m10_8 < kGpuVmConnCap);
}

void testInvalidRefusals() {
    assert(gpuVmStreamBytes(0x00000000u, 3840, 2160, 10, 4) == 0);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_HVC1, 0, 2160, 10, 4) == 0);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_HVC1, 3840, 0, 10, 4) == 0);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_HVC1, 3840, 2160, 7, 4) == 0);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_AVC1, 3840, 2160, 10, 4) == 0);   // H.264 has no 10-bit
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_HVC1, PHXN_VCN_MAX_DIM + 2, 2160, 10, 4) == 0);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 0) == 0);
    assert(gpuVmStreamBytes(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, kGpuVmMaxRefs + 1) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 0) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 17) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 3840, 2160, 10, 9) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 9) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 4, 1ull << 20) == 0);
}

} // namespace

int main() {
    test4KHevcMain10ExactBytes();
    test4KVp9Av1Budgets();
    testQuotasAndPoolBounds();
    testInvalidRefusals();
    printf("test_phx_vcn_gpuvm: all checks passed\n");
    return 0;
}
