// SPDX-License-Identifier: MIT
//
//  phx_vcn_zerocopy.cpp — VCN 4.0.2 decode -> IOSurface zero-copy eligibility & readiness logic.
//
#include "phx_vcn_zerocopy.h"

#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <limits>

#include "phx_vcn_coherent_arena.h"
#include "phx_vcn_gpuvm_budget.h"

namespace phx_vcn {
namespace {

std::atomic<int> gZeroCopyEnvOverride{-1};

bool mulOverflowU64(uint64_t a, uint64_t b, uint64_t &out) {
    if (a != 0 && b > (std::numeric_limits<uint64_t>::max() / a))
        return true;
    out = a * b;
    return false;
}

bool addOverflowU64(uint64_t a, uint64_t b, uint64_t &out) {
    if (b > (std::numeric_limits<uint64_t>::max() - a))
        return true;
    out = a + b;
    return false;
}

bool rangesOverlap(uintptr_t aStart, uint64_t aLen, uintptr_t bStart, uint64_t bLen) {
    if (aLen == 0 || bLen == 0)
        return false;
    uint64_t aEnd = 0;
    uint64_t bEnd = 0;
    if (addOverflowU64(static_cast<uint64_t>(aStart), aLen, aEnd) ||
        addOverflowU64(static_cast<uint64_t>(bStart), bLen, bEnd))
        return true;
    return static_cast<uint64_t>(aStart) < bEnd && static_cast<uint64_t>(bStart) < aEnd;
}

} // namespace

bool zeroCopyEnvEnabled() {
    const int ov = gZeroCopyEnvOverride.load(std::memory_order_acquire);
    if (ov >= 0)
        return ov != 0;
    const char *v = getenv("PHX_VCN_ZEROCOPY_OUT");
    if (!v || !*v)
        return true;  // default enabled, fail-closed on every precondition
    return strcmp(v, "0") != 0;
}

void setZeroCopyEnvOverrideForTest(int overrideValue) {
    if (overrideValue < 0)
        gZeroCopyEnvOverride.store(-1, std::memory_order_release);
    else
        gZeroCopyEnvOverride.store(overrideValue ? 1 : 0, std::memory_order_release);
}

bool isZeroCopyPixelFormatSupported(uint32_t cvFourcc, uint8_t bitDepth) {
    if (bitDepth == 8)
        return cvFourcc == kZeroCopyCvFmt420v || cvFourcc == kZeroCopyCvFmt420f;
    if (bitDepth == 10)
        return cvFourcc == kZeroCopyCvFmtX420;
    return false;
}

ZeroCopyDecision evaluateZeroCopyEligibility(const ZeroCopyCandidate &c) {
    ZeroCopyDecision out{};

    // 1. Explicit kill-switch gate.
    if (!c.envEnabled) {
        out.reason = ZeroCopyFallbackReason::KillSwitchDisabled;
        return out;
    }

    // 2. Pixel format & bit-depth contract ('420v' / '420f' for 8-bit, 'x420' for 10-bit).
    if (c.pixelFormat != kZeroCopyCvFmt420v && c.pixelFormat != kZeroCopyCvFmt420f &&
        c.pixelFormat != kZeroCopyCvFmtX420) {
        out.reason = ZeroCopyFallbackReason::UnsupportedFormat;
        return out;
    }
    if (!isZeroCopyPixelFormatSupported(c.pixelFormat, c.bitDepth)) {
        out.reason = ZeroCopyFallbackReason::FormatBitDepthMismatch;
        return out;
    }

    // 3. Linear / coherency / IOSurface backing prerequisites.
    if (!c.isLinear || c.surfaceSwizzleMode != 0) {
        out.reason = ZeroCopyFallbackReason::NotLinearOrTiled;
        return out;
    }
    if (!c.cpuCoherent) {
        out.reason = ZeroCopyFallbackReason::NotCpuCoherent;
        return out;
    }
    if (c.requireIOSurface && !c.isIOSurfaceBacked) {
        out.reason = ZeroCopyFallbackReason::NotDirectBacking;
        return out;
    }

    // 4. Geometry & plane count sanity (4:2:0 requires even coded dimensions & 2 planes).
    if (c.planeCount != 2u || c.codedWidth == 0 || c.codedHeight == 0 ||
        (c.codedWidth & 1u) != 0 || (c.codedHeight & 1u) != 0 ||
        c.alignedHeight < c.codedHeight || (c.alignedHeight & 1u) != 0) {
        out.reason = ZeroCopyFallbackReason::InvalidGeometry;
        return out;
    }
    if (!c.luma || !c.chroma) {
        out.reason = ZeroCopyFallbackReason::InvalidGeometry;
        return out;
    }

    // 5. VCN 4.0.2 hardware pitch & stride alignment (256B linear pitch match).
    const uint32_t bytesPerSample = (c.bitDepth == 10) ? 2u : 1u;
    uint64_t minRowBytes = 0;
    if (mulOverflowU64(c.codedWidth, bytesPerSample, minRowBytes) || minRowBytes == 0) {
        out.reason = ZeroCopyFallbackReason::InvalidGeometry;
        return out;
    }
    if (c.lumaStride == 0 || c.chromaStride == 0 ||
        (c.lumaStride % kZeroCopyPitchAlignment) != 0 ||
        (c.chromaStride % kZeroCopyPitchAlignment) != 0 ||
        c.lumaStride < minRowBytes || c.chromaStride < minRowBytes) {
        out.reason = ZeroCopyFallbackReason::UnalignedStride;
        return out;
    }
    if (c.surfaceLumaPitch == 0 || c.surfaceChromaPitch == 0 ||
        (c.surfaceLumaPitch % kZeroCopyPitchAlignment) != 0 ||
        (c.surfaceChromaPitch % kZeroCopyPitchAlignment) != 0 ||
        c.lumaStride != c.surfaceLumaPitch || c.chromaStride != c.surfaceChromaPitch) {
        out.reason = ZeroCopyFallbackReason::StrideMismatch;
        return out;
    }

    // 6. Base address alignment (64B cacheline alignment for direct DMA/coherency).
    const uintptr_t lumaAddr = reinterpret_cast<uintptr_t>(c.luma);
    const uintptr_t chromaAddr = reinterpret_cast<uintptr_t>(c.chroma);
    if ((lumaAddr % kZeroCopyAddrAlignment) != 0 || (chromaAddr % kZeroCopyAddrAlignment) != 0) {
        out.reason = ZeroCopyFallbackReason::UnalignedBaseAddress;
        return out;
    }

    // 7. Row counts and strict non-overlap / backing-size bounds checks.
    const uint32_t codedChromaRows = c.codedHeight / 2u;
    if (c.lumaRows < c.codedHeight || c.chromaRows < codedChromaRows) {
        out.reason = ZeroCopyFallbackReason::InvalidGeometry;
        return out;
    }

    uint64_t expectedLumaTotal = 0;
    if (mulOverflowU64(c.surfaceLumaPitch, c.alignedHeight, expectedLumaTotal) ||
        expectedLumaTotal == 0) {
        out.reason = ZeroCopyFallbackReason::InvalidGeometry;
        return out;
    }
    if (c.surfaceLumaTotalSize < expectedLumaTotal) {
        out.reason = ZeroCopyFallbackReason::InvalidGeometry;
        return out;
    }

    // Determine whether the output backing matches the VCN surface as one contiguous region
    // (`chroma == luma + surfaceLumaTotalSize` with full alignedHeight rows) or as two separate
    // stride-matched linear planes (the standard macOS CoreVideo IOSurface layout).
    const uint32_t alignedChromaRows = c.alignedHeight / 2u;
    const bool exactContiguousPtr =
        (chromaAddr >= lumaAddr) &&
        (static_cast<uint64_t>(chromaAddr - lumaAddr) == c.surfaceLumaTotalSize);
    const bool isContiguous =
        exactContiguousPtr && c.lumaRows >= c.alignedHeight && c.chromaRows >= alignedChromaRows;

    const uint64_t lumaCopyRows = isContiguous ? c.alignedHeight : c.codedHeight;
    const uint64_t chromaCopyRows = isContiguous ? alignedChromaRows : codedChromaRows;
    uint64_t lumaBytes = 0;
    uint64_t chromaBytes = 0;
    if (mulOverflowU64(lumaCopyRows, c.lumaStride, lumaBytes) ||
        mulOverflowU64(chromaCopyRows, c.chromaStride, chromaBytes) ||
        lumaBytes == 0 || chromaBytes == 0) {
        out.reason = ZeroCopyFallbackReason::PlaneOverlapOrOutOfBounds;
        return out;
    }

    if (rangesOverlap(lumaAddr, lumaBytes, chromaAddr, chromaBytes)) {
        out.reason = ZeroCopyFallbackReason::PlaneOverlapOrOutOfBounds;
        return out;
    }

    // When IOSurface alloc size is reported, verify both planes fit strictly inside the backing.
    if (c.backingSize > 0) {
        uint64_t totalCopy = 0;
        if (addOverflowU64(lumaBytes, chromaBytes, totalCopy) || totalCopy > c.backingSize) {
            out.reason = ZeroCopyFallbackReason::PlaneOverlapOrOutOfBounds;
            return out;
        }
        // If chroma follows luma in the same IOSurface allocation, verify end-of-chroma <= base+backingSize.
        if (chromaAddr >= lumaAddr) {
            const uint64_t chromaRel = static_cast<uint64_t>(chromaAddr - lumaAddr);
            uint64_t spanEnd = 0;
            if (addOverflowU64(chromaRel, chromaBytes, spanEnd) || spanEnd > c.backingSize) {
                out.reason = ZeroCopyFallbackReason::PlaneOverlapOrOutOfBounds;
                return out;
            }
        }
    }

    out.eligible = true;
    out.layout = isContiguous ? ZeroCopyLayout::Contiguous : ZeroCopyLayout::DualPlane;
    out.reason = ZeroCopyFallbackReason::None;
    out.lumaTransferBytes = lumaBytes;
    out.chromaTransferBytes = chromaBytes;
    return out;
}

void recordZeroCopyHit(ZeroCopyStats &stats, bool directBoZeroMemcpy, uint64_t bytesSaved) {
    stats.zerocopy_hits++;
    if (directBoZeroMemcpy)
        stats.zerocopy_direct_bo_hits++;
    else
        stats.zerocopy_direct_readback_hits++;
    stats.bytes_saved_shadow_copy += bytesSaved;
    stats.cache_barriers++;
}

void recordZeroCopyFallback(ZeroCopyStats &stats, ZeroCopyFallbackReason reason) {
    switch (reason) {
    case ZeroCopyFallbackReason::UnalignedStride:
    case ZeroCopyFallbackReason::StrideMismatch:
        stats.zerocopy_fallbacks_stride++;
        break;
    case ZeroCopyFallbackReason::UnsupportedFormat:
    case ZeroCopyFallbackReason::FormatBitDepthMismatch:
        stats.zerocopy_fallbacks_format++;
        break;
    case ZeroCopyFallbackReason::None:
        break;
    default:
        stats.zerocopy_fallbacks_other++;
        break;
    }
}

const char *zeroCopyFallbackReasonName(ZeroCopyFallbackReason reason) {
    switch (reason) {
    case ZeroCopyFallbackReason::None:
        return "none";
    case ZeroCopyFallbackReason::KillSwitchDisabled:
        return "kill-switch-disabled";
    case ZeroCopyFallbackReason::UnsupportedFormat:
        return "unsupported-format";
    case ZeroCopyFallbackReason::FormatBitDepthMismatch:
        return "format-bitdepth-mismatch";
    case ZeroCopyFallbackReason::UnalignedStride:
        return "unaligned-stride";
    case ZeroCopyFallbackReason::StrideMismatch:
        return "stride-mismatch";
    case ZeroCopyFallbackReason::UnalignedBaseAddress:
        return "unaligned-base-address";
    case ZeroCopyFallbackReason::InvalidGeometry:
        return "invalid-geometry";
    case ZeroCopyFallbackReason::PlaneOverlapOrOutOfBounds:
        return "plane-overlap-or-oob";
    case ZeroCopyFallbackReason::NotLinearOrTiled:
        return "not-linear-or-tiled";
    case ZeroCopyFallbackReason::NotCpuCoherent:
        return "not-cpu-coherent";
    case ZeroCopyFallbackReason::NotDirectBacking:
        return "not-direct-backing";
    case ZeroCopyFallbackReason::TransportNotConsumed:
        return "transport-not-consumed";
    }
    return "unknown";
}

void zeroCopyCoherencyBarrier() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

GpuVmReadinessReport evaluateGpuVmReadiness(const GpuVmReadinessInput &in) {
    GpuVmReadinessReport rep{};

    if (in.kextBuild != 36u) {
        rep.reason = "kext-build-mismatch";
        return rep;
    }
    if (in.gpuVmFaults != 0u) {
        rep.reason = "nonzero-gpuvm-faults";
        return rep;
    }
    if (!in.envAllowed) {
        rep.reason = "env-opt-out";
        return rep;
    }
    if (!in.helloGrantedGpuVmBo) {
        rep.reason = "hello-missing-gpuvm-bo";
        return rep;
    }
    if (!in.infoAdvertisedGpuVmBo) {
        rep.reason = "info-missing-gpuvm-bo";
        return rep;
    }

    const uint32_t align = gpuVmDpbAlignment(in.codecFourcc, in.bitDepth);
    rep.singleSurfaceBytes = gpuVmSurfaceBytes(in.codedWidth, in.codedHeight, in.bitDepth, align);
    rep.requiredStreamBytes =
        gpuVmStreamBytes(in.codecFourcc, in.codedWidth, in.codedHeight, in.bitDepth, in.refs);
    rep.coherentWouldFit =
        coherentDpbSlotsForStream(in.codecFourcc, in.codedWidth, in.codedHeight, in.bitDepth,
                                  in.refs, kMaxCoherentPoolBytes) > 0;
    if (rep.singleSurfaceBytes == 0 || rep.requiredStreamBytes == 0) {
        rep.reason = "invalid-stream-geometry";
        return rep;
    }

    rep.dpbSlots = gpuVmDpbSlotsForStream(in.codecFourcc, in.codedWidth, in.codedHeight,
                                          in.bitDepth, in.refs, in.gpuVmPoolBytes);
    if (rep.dpbSlots == 0) {
        rep.reason = "exceeds-gpuvm-quota-or-pool";
        return rep;
    }

    rep.singleCallReadbackFits = rep.singleSurfaceBytes <= PHXN_VCN_BO_IO_MAX;
    rep.ready = true;
    rep.reason = "ready";
    return rep;
}

} // namespace phx_vcn
