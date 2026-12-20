// SPDX-License-Identifier: MIT
//
//  phx_vcn_zerocopy.h — VCN 4.0.2 decode -> IOSurface / CVPixelBuffer zero-copy eligibility,
//  kill-switch (`PHX_VCN_ZEROCOPY_OUT`), telemetry counters, coherency barrier, and
//  `debug.phx_vcn_gpuvm=1` offline readiness validation.
//
//  Pure, platform-neutral C++ (no IOKit, CoreVideo or hardware calls) so the exact same rules are
//  exercised by offline ASan/UBSan unit tests and by `CvPixelBufferBackend` / `libphxvcnvt`.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace phx_vcn {

// VCN 4.0.2 linear NV12 / P010 output alignment contracts.
constexpr uint32_t kZeroCopyPitchAlignment = 256u;
constexpr uint32_t kZeroCopyAddrAlignment = 64u;

// CoreVideo pixel-format FourCCs eligible for zero-copy linear output.
constexpr uint32_t kZeroCopyCvFmt420v = 0x34323076u;  // '420v' NV12 8-bit video range
constexpr uint32_t kZeroCopyCvFmt420f = 0x34323066u;  // '420f' NV12 8-bit full range
constexpr uint32_t kZeroCopyCvFmtX420 = 0x78343230u;  // 'x420' P010 10-bit video range

enum class ZeroCopyLayout : uint32_t {
    None = 0,
    // Single contiguous region matching VCN's linear surface layout byte-for-byte
    // (`chroma == luma + surfaceLumaTotalSize`, `lumaRows >= alignedHeight`).
    Contiguous = 1,
    // Dual-plane IOSurface layout where luma and chroma have exact VCN 256B-aligned pitches and
    // non-overlapping linear backing, with chroma placed at IOSurface's plane-1 offset.
    DualPlane = 2,
};

enum class ZeroCopyFallbackReason : uint32_t {
    None = 0,
    KillSwitchDisabled = 1,
    UnsupportedFormat = 2,
    FormatBitDepthMismatch = 3,
    UnalignedStride = 4,
    StrideMismatch = 5,
    UnalignedBaseAddress = 6,
    InvalidGeometry = 7,
    PlaneOverlapOrOutOfBounds = 8,
    NotLinearOrTiled = 9,
    NotCpuCoherent = 10,
    NotDirectBacking = 11,
    TransportNotConsumed = 12,
};

struct ZeroCopyStats {
    uint64_t zerocopy_hits = 0;
    uint64_t zerocopy_direct_bo_hits = 0;        // true 0-memcpy shared/aliased backing
    uint64_t zerocopy_direct_readback_hits = 0;  // direct-to-IOSurface readback (0 shadow copy)
    uint64_t zerocopy_fallbacks_stride = 0;
    uint64_t zerocopy_fallbacks_format = 0;
    uint64_t zerocopy_fallbacks_other = 0;
    uint64_t bytes_saved_shadow_copy = 0;
    uint64_t cache_barriers = 0;
};

struct ZeroCopyCandidate {
    uint32_t codedWidth = 0;
    uint32_t codedHeight = 0;
    uint32_t alignedHeight = 0;
    uint8_t bitDepth = 8;
    uint32_t pixelFormat = 0;  // CoreVideo OSType ('420v', '420f', 'x420', ...)

    uint32_t surfaceLumaPitch = 0;
    uint32_t surfaceChromaPitch = 0;
    uint64_t surfaceLumaTotalSize = 0;
    uint32_t surfaceSwizzleMode = 0;  // 0 = linear; non-zero = tiled (ineligible)

    const uint8_t *luma = nullptr;
    size_t lumaStride = 0;
    size_t lumaRows = 0;
    const uint8_t *chroma = nullptr;
    size_t chromaStride = 0;
    size_t chromaRows = 0;
    uint32_t planeCount = 2;

    uint64_t backingSize = 0;  // IOSurfaceGetAllocSize() when > 0; 0 = skip total-alloc clamp
    bool isIOSurfaceBacked = false;
    bool requireIOSurface = false;
    bool isLinear = true;
    bool cpuCoherent = true;
    bool envEnabled = true;
};

struct ZeroCopyDecision {
    bool eligible = false;
    ZeroCopyLayout layout = ZeroCopyLayout::None;
    ZeroCopyFallbackReason reason = ZeroCopyFallbackReason::None;
    uint64_t lumaTransferBytes = 0;
    uint64_t chromaTransferBytes = 0;
};

// Reads the `PHX_VCN_ZEROCOPY_OUT` kill-switch / control environment variable.
// Unset or any non-"0" value enables the zero-copy path (subject to strict fail-closed checks);
// "0" forces every frame onto the proven copy path.
bool zeroCopyEnvEnabled();

// Test-only override: -1 = read `PHX_VCN_ZEROCOPY_OUT`, 0 = force disabled, 1 = force enabled.
void setZeroCopyEnvOverrideForTest(int overrideValue);

// Returns true when `cvFourcc` is one of {'420v', '420f', 'x420'} and matches `bitDepth` (8 vs 10).
bool isZeroCopyPixelFormatSupported(uint32_t cvFourcc, uint8_t bitDepth);

// Evaluates all VCN 4.0.2 pitch, alignment, format, geometry, bounds, linear, coherency and
// kill-switch prerequisites. Always fails closed (eligible=false) on any violation.
ZeroCopyDecision evaluateZeroCopyEligibility(const ZeroCopyCandidate &cand);

// Telemetry helpers.
void recordZeroCopyHit(ZeroCopyStats &stats, bool directBoZeroMemcpy, uint64_t bytesSaved);
void recordZeroCopyFallback(ZeroCopyStats &stats, ZeroCopyFallbackReason reason);
const char *zeroCopyFallbackReasonName(ZeroCopyFallbackReason reason);

// CPU/GPU coherency memory barrier executed after direct-target output completion.
void zeroCopyCoherencyBarrier();

// ---- `debug.phx_vcn_gpuvm=1` offline readiness validation (no kernel mutation) ----------------

struct GpuVmReadinessInput {
    uint32_t codecFourcc = 0;
    uint32_t codedWidth = 0;
    uint32_t codedHeight = 0;
    uint8_t bitDepth = 8;
    uint32_t refs = 1;
    bool helloGrantedGpuVmBo = false;
    bool infoAdvertisedGpuVmBo = false;
    bool envAllowed = true;
    uint64_t gpuVmPoolBytes = 0;
    uint32_t gpuVmFaults = 0;
    uint32_t kextBuild = 36;
};

struct GpuVmReadinessReport {
    bool ready = false;
    uint32_t dpbSlots = 0;
    uint64_t requiredStreamBytes = 0;
    uint64_t singleSurfaceBytes = 0;
    bool singleCallReadbackFits = false;
    bool coherentWouldFit = false;
    const char *reason = "";
};

GpuVmReadinessReport evaluateGpuVmReadiness(const GpuVmReadinessInput &in);

} // namespace phx_vcn
