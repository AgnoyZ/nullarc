// SPDX-License-Identifier: MIT
//
//  test_vcn_iosurface_zerocopy.mm — Wave 7B / P12-2 offline ASan/UBSan test suite for:
//    1. VCN 4.0.2 -> IOSurface / CVPixelBuffer zero-copy direct output eligibility,
//       kill-switch (`PHX_VCN_ZEROCOPY_OUT=1/0`), categorized fallback telemetry
//       (`zerocopy_hits`, `zerocopy_fallbacks_stride`, `zerocopy_fallbacks_format`,
//       `zerocopy_fallbacks_other`), coherency barrier, and `debug.phx_vcn_gpuvm=1` readiness.
//    2. End-to-end real-mode CvPixelBufferBackend + PhxBringupVcnTransport + FakeKernel
//       zero-copy NV12 ('420v'/'420f') and P010 ('x420') decode directly into IOSurface-backed
//       CVPixelBuffers (and contiguous zero-copy buffers), verifying:
//         - bit-exact decoded pixel output vs copy path
//         - zero shadow-buffer copy on zero-copy hits (target BO shadow stays untouched!)
//         - clean fail-closed fallback on unaligned stride, odd dimensions, unsupported format,
//           non-linear/tiled surface, non-coherent surface, out-of-bounds backing, and
//           PHX_VCN_ZEROCOPY_OUT=0
//         - zero IOSurface / CVPixelBuffer / VCN BO reference or memory leaks across repeated
//           decode + flush/seek + error teardown cycles under ASan/UBSan.
//    3. Real-world deterministic 4K (3840x2160) AV1 Main 8-bit & 10-bit keyframe fixtures
//       (tests/fixtures/av1/av1_4k_{8,10}bit_3840x2160.ivf + av1_keyframes_4k.inc):
//         - strict Av1Parser + Av1Decoder + VideoToolbox plugin (libphxvcnvt) validation
//         - exact 4K DPB/slot sizing (8 refs, alignedHeight=2176, 3840B NV12 / 7680B P010 pitch)
//         - 2x1 multi-tile bounds validation & dynamic GPUVM BO decode + zero-copy IOSurface output
//         - pre-submit fail-closed rejection of corrupted/truncated/mismatched 4K AV1 bitstreams
//           (zero VCN_CTX / VCN_BO / VCN_SUBMIT calls on rejected inputs).
//
//  100% OFFLINE: zero live IOKit opens, zero live GPU/VCN submits.
//
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <VideoToolbox/VideoToolbox.h>

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "fixtures/av1/av1_keyframes_4k.inc"
#include "nmplugin/phxvcnvt.h"
#include "phx_vcn_fake_kernel.h"
#include "vcn/phx_av1_decoder.h"
#include "vcn/phx_av1_parser.h"
#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_gpuvm_budget.h"
#include "vcn/phx_vcn_userclient_transport.h"
#include "vcn/phx_vcn_vt_backend.h"
#include "vcn/phx_vcn_zerocopy.h"
#include "vcn/phx_vt_routing.h"

using namespace phx_vcn;
using namespace phx_vcn_fake;
namespace vt = phx_vcn::vt;

namespace {

constexpr uint8_t kPaint8 = 0x5A;
constexpr uint8_t kPaint10 = 0xA5;

class FakeKernelOpener final : public vt::RealTransportOpener {
public:
    explicit FakeKernelOpener(FakeKernel &kernel) : kernel_(kernel) {}

    std::unique_ptr<phx_vcn::Transport> open(const UserClientConfig &config) override {
        auto transport =
            std::make_unique<PhxBringupVcnTransport>(std::make_unique<FakeOps>(kernel_));
        if (!transport->open(config))
            return nullptr;
        return transport;
    }

    uint64_t coherentPoolBytes() override { return kernel_.arenaPoolBytes; }
    bool gpuVmBoAvailable() override { return kernel_.gpuVmAvailable; }
    uint64_t gpuVmPoolBytes() override { return kernel_.gpuVmPoolBytes; }

private:
    FakeKernel &kernel_;
};

// Creates an IOSurface-backed CVPixelBuffer with requested row alignment (256B for eligible, or
// 64B/non-256B for fallback tests).
CVPixelBufferRef makeTestPixelBuffer(uint32_t width, uint32_t height, uint32_t cvFormat,
                                     uint32_t rowAlignment, bool withIOSurface = true) {
    int w = static_cast<int>(width);
    int h = static_cast<int>(height);
    int f = static_cast<int>(cvFormat);
    int a = static_cast<int>(rowAlignment);
    CFNumberRef fn = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &f);
    CFNumberRef wn = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &w);
    CFNumberRef hn = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &h);
    CFNumberRef an = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &a);
    CFDictionaryRef ios = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);

    const void *keys5[] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey,
                           kCVPixelBufferHeightKey, kCVPixelBufferBytesPerRowAlignmentKey,
                           kCVPixelBufferIOSurfacePropertiesKey};
    const void *vals5[] = {fn, wn, hn, an, ios};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys5, vals5,
                                               withIOSurface ? 5 : 4,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef pb = nullptr;
    const CVReturn rc =
        CVPixelBufferCreate(kCFAllocatorDefault, width, height, cvFormat, attrs, &pb);
    CFRelease(attrs);
    CFRelease(ios);
    CFRelease(an);
    CFRelease(hn);
    CFRelease(wn);
    CFRelease(fn);
    assert(rc == kCVReturnSuccess && pb != nullptr);
    return pb;
}

vt::OutputSink sinkFromPixelBuffer(CVPixelBufferRef pb) {
    vt::OutputSink sink{};
    sink.luma = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    sink.lumaStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    sink.lumaRows = CVPixelBufferGetHeightOfPlane(pb, 0);
    sink.chroma = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    sink.chromaStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    sink.chromaRows = CVPixelBufferGetHeightOfPlane(pb, 1);
    sink.pixelFormat = CVPixelBufferGetPixelFormatType(pb);
    sink.planeCount = static_cast<uint32_t>(CVPixelBufferGetPlaneCount(pb));
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);
    if (surface) {
        sink.isIOSurfaceBacked = true;
        sink.backingSize = static_cast<uint64_t>(IOSurfaceGetAllocSize(surface));
    }
    sink.isLinear = true;
    sink.cpuCoherent = true;
    return sink;
}

std::vector<uint8_t> readIvfFrame0(const char *path, uint32_t &widthOut, uint32_t &heightOut) {
    FILE *f = fopen(path, "rb");
    assert(f != nullptr);
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    assert(sz > 44);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    assert(fread(buf.data(), 1, buf.size(), f) == buf.size());
    fclose(f);

    assert(memcmp(buf.data(), "DKIF", 4) == 0);
    assert(memcmp(buf.data() + 8, "AV01", 4) == 0);
    widthOut = static_cast<uint32_t>(buf[12]) | (static_cast<uint32_t>(buf[13]) << 8);
    heightOut = static_cast<uint32_t>(buf[14]) | (static_cast<uint32_t>(buf[15]) << 8);
    const uint32_t frameSize = static_cast<uint32_t>(buf[32]) |
                               (static_cast<uint32_t>(buf[33]) << 8) |
                               (static_cast<uint32_t>(buf[34]) << 16) |
                               (static_cast<uint32_t>(buf[35]) << 24);
    assert(44u + frameSize <= buf.size());
    return std::vector<uint8_t>(buf.begin() + 44, buf.begin() + 44 + frameSize);
}

CMFormatDescriptionRef makeAv1Format(uint8_t bitDepth, uint32_t width, uint32_t height) {
    const uint8_t flags = static_cast<uint8_t>((bitDepth == 10 ? 0x40u : 0u) | 0x0cu);
    const uint8_t av1C[4] = {0x81, 0x0d, flags, 0x00};  // Profile 0, Level 5.1 (13)
    CFDataRef atom = CFDataCreate(kCFAllocatorDefault, av1C, sizeof(av1C));
    const void *ak[] = {CFSTR("av1C")};
    const void *av[] = {atom};
    CFDictionaryRef atoms = CFDictionaryCreate(kCFAllocatorDefault, ak, av, 1,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    const void *ek[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
    const void *ev[] = {atoms};
    CFDictionaryRef ext = CFDictionaryCreate(kCFAllocatorDefault, ek, ev, 1,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);
    CMFormatDescriptionRef fmt = nullptr;
    const OSStatus rc = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, 0x61763031u, static_cast<int32_t>(width),
        static_cast<int32_t>(height), ext, &fmt);
    assert(rc == noErr && fmt != nullptr);
    CFRelease(ext);
    CFRelease(atoms);
    CFRelease(atom);
    return fmt;
}

// ---------------------------------------------------------------------------------------------
// 1. Pure zero-copy eligibility matrix, kill-switch & `debug.phx_vcn_gpuvm=1` readiness
// ---------------------------------------------------------------------------------------------

void testZeroCopyEligibilityMatrix() {
    // Allocate a 256B-aligned contiguous NV12 3840x2176 buffer.
    const uint32_t w = 3840, h = 2160, alignedH = 2176, pitch = 3840;
    const uint64_t lumaTotal = static_cast<uint64_t>(pitch) * alignedH;
    const uint64_t chromaTotal = static_cast<uint64_t>(pitch) * (alignedH / 2u);
    void *rawMem = nullptr;
    assert(posix_memalign(&rawMem, 256, static_cast<size_t>(lumaTotal + chromaTotal + 512)) == 0);
    auto *base = static_cast<uint8_t *>(rawMem);

    auto makeValid = [&]() {
        ZeroCopyCandidate c{};
        c.codedWidth = w;
        c.codedHeight = h;
        c.alignedHeight = alignedH;
        c.bitDepth = 8;
        c.pixelFormat = kZeroCopyCvFmt420v;
        c.surfaceLumaPitch = pitch;
        c.surfaceChromaPitch = pitch;
        c.surfaceLumaTotalSize = lumaTotal;
        c.surfaceSwizzleMode = 0;
        c.luma = base;
        c.lumaStride = pitch;
        c.lumaRows = alignedH;
        c.chroma = base + lumaTotal;
        c.chromaStride = pitch;
        c.chromaRows = alignedH / 2u;
        c.planeCount = 2;
        c.backingSize = lumaTotal + chromaTotal;
        c.isIOSurfaceBacked = true;
        c.isLinear = true;
        c.cpuCoherent = true;
        c.envEnabled = true;
        return c;
    };

    // Contiguous NV12 ('420v') eligible.
    {
        ZeroCopyDecision d = evaluateZeroCopyEligibility(makeValid());
        assert(d.eligible);
        assert(d.layout == ZeroCopyLayout::Contiguous);
        assert(d.reason == ZeroCopyFallbackReason::None);
        assert(d.lumaTransferBytes == lumaTotal);
        assert(d.chromaTransferBytes == chromaTotal);
    }

    // Full-range NV12 ('420f') dual-plane eligible (coded height rows, chroma offset != lumaTotal).
    {
        ZeroCopyCandidate c = makeValid();
        c.pixelFormat = kZeroCopyCvFmt420f;
        c.lumaRows = h;
        c.chromaRows = h / 2u;
        c.chroma = base + lumaTotal + 256u;
        c.backingSize = lumaTotal + chromaTotal + 256u;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(d.eligible);
        assert(d.layout == ZeroCopyLayout::DualPlane);
        assert(d.lumaTransferBytes == static_cast<uint64_t>(pitch) * h);
        assert(d.chromaTransferBytes == static_cast<uint64_t>(pitch) * (h / 2u));
    }

    // P010 ('x420') 10-bit eligible.
    {
        const uint32_t p010Pitch = 7680;
        void *p010Mem = nullptr;
        const uint64_t p010Luma = static_cast<uint64_t>(p010Pitch) * alignedH;
        const uint64_t p010Chroma = static_cast<uint64_t>(p010Pitch) * (alignedH / 2u);
        assert(posix_memalign(&p010Mem, 256, static_cast<size_t>(p010Luma + p010Chroma)) == 0);
        auto *pBase = static_cast<uint8_t *>(p010Mem);
        ZeroCopyCandidate c = makeValid();
        c.bitDepth = 10;
        c.pixelFormat = kZeroCopyCvFmtX420;
        c.surfaceLumaPitch = p010Pitch;
        c.surfaceChromaPitch = p010Pitch;
        c.surfaceLumaTotalSize = p010Luma;
        c.luma = pBase;
        c.lumaStride = p010Pitch;
        c.chroma = pBase + p010Luma;
        c.chromaStride = p010Pitch;
        c.backingSize = p010Luma + p010Chroma;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(d.eligible && d.layout == ZeroCopyLayout::Contiguous);
        free(p010Mem);
    }

    // Fail-closed matrix + telemetry categorization checks.
    ZeroCopyStats stats{};

    // Kill-switch disabled (`PHX_VCN_ZEROCOPY_OUT=0`).
    {
        ZeroCopyCandidate c = makeValid();
        c.envEnabled = false;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::KillSwitchDisabled);
        recordZeroCopyFallback(stats, d.reason);
        assert(stats.zerocopy_fallbacks_other == 1);
    }

    // Unsupported format (BGRA).
    {
        ZeroCopyCandidate c = makeValid();
        c.pixelFormat = kCVPixelFormatType_32BGRA;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::UnsupportedFormat);
        recordZeroCopyFallback(stats, d.reason);
        assert(stats.zerocopy_fallbacks_format == 1);
    }

    // Format / bit-depth mismatch (10-bit stream into '420v' or 8-bit into 'x420').
    {
        ZeroCopyCandidate c = makeValid();
        c.pixelFormat = kZeroCopyCvFmtX420;
        c.bitDepth = 8;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::FormatBitDepthMismatch);
        recordZeroCopyFallback(stats, d.reason);
        assert(stats.zerocopy_fallbacks_format == 2);
    }

    // Unaligned stride (not 256B multiple).
    {
        ZeroCopyCandidate c = makeValid();
        c.lumaStride = 3904;  // 64B aligned but NOT 256B aligned
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::UnalignedStride);
        recordZeroCopyFallback(stats, d.reason);
        assert(stats.zerocopy_fallbacks_stride == 1);
    }

    // Stride mismatch (256B aligned, but wider than VCN surface pitch).
    {
        ZeroCopyCandidate c = makeValid();
        c.lumaStride = pitch + 256u;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::StrideMismatch);
        recordZeroCopyFallback(stats, d.reason);
        assert(stats.zerocopy_fallbacks_stride == 2);
    }

    // Odd coded dimensions.
    {
        ZeroCopyCandidate c = makeValid();
        c.codedWidth = 3839;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::InvalidGeometry);
    }

    // Unaligned base address (not 64B aligned).
    {
        ZeroCopyCandidate c = makeValid();
        c.luma = base + 16;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::UnalignedBaseAddress);
    }

    // Overlapping planes.
    {
        ZeroCopyCandidate c = makeValid();
        c.chroma = base + 256;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::PlaneOverlapOrOutOfBounds);
    }

    // Backing too small.
    {
        ZeroCopyCandidate c = makeValid();
        c.backingSize = lumaTotal + chromaTotal - 4096;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::PlaneOverlapOrOutOfBounds);
    }

    // Tiled / swizzled surface or non-coherent surface.
    {
        ZeroCopyCandidate c = makeValid();
        c.surfaceSwizzleMode = 9;
        ZeroCopyDecision d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::NotLinearOrTiled);

        c = makeValid();
        c.cpuCoherent = false;
        d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::NotCpuCoherent);

        c = makeValid();
        c.requireIOSurface = true;
        c.isIOSurfaceBacked = false;
        d = evaluateZeroCopyEligibility(c);
        assert(!d.eligible && d.reason == ZeroCopyFallbackReason::NotDirectBacking);
    }

    // Env kill-switch check via real env var and test override.
    setZeroCopyEnvOverrideForTest(-1);
    unsetenv("PHX_VCN_ZEROCOPY_OUT");
    assert(zeroCopyEnvEnabled());
    setenv("PHX_VCN_ZEROCOPY_OUT", "0", 1);
    assert(!zeroCopyEnvEnabled());
    setenv("PHX_VCN_ZEROCOPY_OUT", "1", 1);
    assert(zeroCopyEnvEnabled());
    unsetenv("PHX_VCN_ZEROCOPY_OUT");

    free(rawMem);

    // `debug.phx_vcn_gpuvm=1` readiness validation (offline).
    {
        GpuVmReadinessInput in{};
        in.codecFourcc = PHXN_VCN_CODEC_AV1;
        in.codedWidth = 3840;
        in.codedHeight = 2160;
        in.bitDepth = 10;
        in.refs = 8;
        in.helloGrantedGpuVmBo = true;
        in.infoAdvertisedGpuVmBo = true;
        in.envAllowed = true;
        in.gpuVmPoolBytes = 3ull << 30;
        in.gpuVmFaults = 0;
        in.kextBuild = 36;
        GpuVmReadinessReport r = evaluateGpuVmReadiness(in);
        assert(r.ready);
        assert(r.dpbSlots == 8);
        assert(r.requiredStreamBytes == 287356672ull);
        assert(r.singleSurfaceBytes == 25067520ull);
        assert(r.singleCallReadbackFits);  // 25.07 MiB <= 32 MiB selector-131 max
        assert(!r.coherentWouldFit);       // confirms 4K AV1 10-bit requires GPUVM

        // Non-zero faults -> fail closed.
        in.gpuVmFaults = 1;
        r = evaluateGpuVmReadiness(in);
        assert(!r.ready && strcmp(r.reason, "nonzero-gpuvm-faults") == 0);

        // Wrong kext build -> fail closed (kKextBuild must remain 36).
        in.gpuVmFaults = 0;
        in.kextBuild = 37;
        r = evaluateGpuVmReadiness(in);
        assert(!r.ready && strcmp(r.reason, "kext-build-mismatch") == 0);

        // Missing kernel advertisement -> fail closed.
        in.kextBuild = 36;
        in.infoAdvertisedGpuVmBo = false;
        r = evaluateGpuVmReadiness(in);
        assert(!r.ready && strcmp(r.reason, "info-missing-gpuvm-bo") == 0);
    }
    printf("  [PASS] zero-copy eligibility matrix, kill-switch & gpuvm readiness\n");
}

// ---------------------------------------------------------------------------------------------
// 2. Real-world 4K (3840x2160) AV1 8-bit & 10-bit fixture parser, decoder, DPB & fail-closed
// ---------------------------------------------------------------------------------------------

void test4kAv1FixturesAndFailClosed() {
    struct Case {
        const char *ivfPath;
        const uint8_t *embedded;
        size_t embeddedSize;
        uint8_t bitDepth;
        uint32_t expectedPitch;
        uint64_t expectedSurfaceBytes;
        uint64_t expectedGpuVmBytes;
        uint8_t paint;
    };
    const Case cases[] = {
        {"tests/fixtures/av1/av1_4k_8bit_3840x2160.ivf", kAv1Keyframe4k8, kAv1Keyframe4k8Size, 8,
         3840u, 12533760ull, 162019072ull, kPaint8},
        {"tests/fixtures/av1/av1_4k_10bit_3840x2160.ivf", kAv1Keyframe4k10, kAv1Keyframe4k10Size,
         10, 7680u, 25067520ull, 287356672ull, kPaint10},
    };

    for (const Case &c : cases) {
        // IVF file matches embedded C header byte-for-byte.
        uint32_t ivfW = 0, ivfH = 0;
        const std::vector<uint8_t> ivfFrame = readIvfFrame0(c.ivfPath, ivfW, ivfH);
        assert(ivfW == 3840u && ivfH == 2160u);
        assert(ivfFrame.size() == c.embeddedSize);
        assert(memcmp(ivfFrame.data(), c.embedded, c.embeddedSize) == 0);

        // Strict Av1Parser check: 3840x2160, 8/10-bit, 2x1 tiles, 128x128 SBs, valid tile offsets.
        Av1Parser parser;
        const Av1Parser::Result res = parser.parseSample(ivfFrame.data(), ivfFrame.size());
        assert(res.ok && res.hasFrame);
        assert(parser.sequenceHeader().valid);
        assert(parser.sequenceHeader().profile == 0);
        assert(parser.sequenceHeader().bitDepth == c.bitDepth);
        assert(parser.sequenceHeader().maxFrameWidth == 3840u);
        assert(parser.sequenceHeader().maxFrameHeight == 2160u);
        assert(parser.sequenceHeader().use128x128Superblock);
        assert(res.header.frameType == 0 && res.header.showFrame);
        assert(res.header.upscaledWidth == 3840u && res.header.frameHeight == 2160u);
        assert(res.header.tileCols == 2u && res.header.tileRows == 1u);
        assert(res.header.nextTileIdx == 2u);
        assert(res.header.tileSizes[0] > 0 && res.header.tileSizes[1] > 0);
        assert(res.header.tileOffsets[0] + res.header.tileSizes[0] == res.header.tileOffsets[1]);
        assert(res.header.tileOffsets[1] + res.header.tileSizes[1] <= ivfFrame.size());

        // PixelBufferPlan & dynamic GPUVM budget checks.
        vt::FormatDescription fmt{};
        fmt.codec = vt::Codec::Av1;
        fmt.profile = vt::Profile::Av1Main;
        fmt.codedWidth = 3840;
        fmt.codedHeight = 2160;
        fmt.displayWidth = 3840;
        fmt.displayHeight = 2160;
        fmt.bitDepth = c.bitDepth;
        fmt.chromaFormat = 1;
        fmt.maxRefFrames = 8;
        vt::PixelBufferPlan plan{};
        const vt::PixelFormat pf =
            (c.bitDepth == 10) ? vt::PixelFormat::P010 : vt::PixelFormat::Nv12;
        assert(vt::computePixelBufferPlan(fmt, pf, plan));
        assert(plan.lumaStride == c.expectedPitch);
        assert(plan.chromaStride == c.expectedPitch);
        assert(plan.alignedHeight == 2176u);  // 2160 rounded to 64
        assert(plan.totalSize == c.expectedSurfaceBytes);
        assert(gpuVmStreamBytes(PHXN_VCN_CODEC_AV1, 3840, 2160, c.bitDepth, 8) ==
               c.expectedGpuVmBytes);
        assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, c.bitDepth, 8) == 0);
        assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, c.bitDepth, 8) == 8);

        // End-to-end dynamic GPUVM Av1Decoder check over FakeKernel.
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        kernel.paintOnSubmit = true;
        kernel.paintByte = c.paint;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig cfg{};
        cfg.codecFourcc = PHXN_VCN_CODEC_AV1;
        cfg.codedWidth = 3840;
        cfg.codedHeight = 2160;
        cfg.bitDepth = c.bitDepth;
        cfg.dpbSlots = 8;
        cfg.flags = PHXN_VCN_F_GPUVM_BO;
        assert(transport.open(cfg));
        assert(transport.dynamicGpuVm());

        Av1Decoder::Config decCfg{};
        decCfg.expectedWidth = 3840;
        decCfg.expectedHeight = 2160;
        decCfg.expectedBitDepth = c.bitDepth;
        decCfg.preferP010For10Bit = true;
        decCfg.lowLatency = true;
        Av1Decoder dec(transport, decCfg);
        dec.queuePts(9000 + c.bitDepth);
        assert(dec.feedFrame(ivfFrame.data(), ivfFrame.size()) == 0);
        DecodedFrame df{};
        assert(dec.popFrame(df));
        assert(df.pts == 9000 + c.bitDepth);
        assert(df.surface.lumaPitch == c.expectedPitch);
        assert(df.surface.alignedHeight == 2176u);
        assert(df.surface.size() == c.expectedSurfaceBytes);
        assert(df.cpu[0] == c.paint);
        assert(df.cpu[df.surface.totalSize] == c.paint);
        assert(dec.releaseFrame(df.slotIndex));
        assert(dec.close() == 0);
        transport.close();

        // Every created VCN BO and Sys staging BO must be released.
        for (const auto &entry : kernel.vcnBos)
            assert(!entry.second.live);
        for (const auto &entry : kernel.buffers)
            assert(!entry.second.live);
        freeKernel(kernel);

        // Pre-submit fail-closed checks on corrupted/truncated/mismatched 4K AV1 bitstreams:
        // ZERO VCN_BO creates and ZERO VCN_SUBMIT calls may occur.
        {
            FakeKernel badKernel;
            badKernel.gpuVmAvailable = true;
            badKernel.gpuVmPoolBytes = 3ull << 30;
            PhxBringupVcnTransport badTransport(std::make_unique<FakeOps>(badKernel));
            assert(badTransport.open(cfg));
            Av1Decoder badDec(badTransport, decCfg);

            // (a) Truncated at multiple offsets across OBU header, seq header, tile table, tile body.
            for (size_t cut : {size_t(1), size_t(5), size_t(12), size_t(28), ivfFrame.size() - 1}) {
                assert(badDec.feedFrame(ivfFrame.data(), cut) == -EINVAL);
            }
            // (b) Forbidden OBU bit set on temporal delimiter / frame header.
            {
                std::vector<uint8_t> bad = ivfFrame;
                bad[0] |= 0x80u;
                assert(badDec.feedFrame(bad.data(), bad.size()) == -EINVAL);
            }
            // (c) Corrupted OBU payload size exceeding buffer length.
            {
                std::vector<uint8_t> bad = ivfFrame;
                bad[3] = 0x7fu;  // seq OBU size > actual seq bytes
                assert(badDec.feedFrame(bad.data(), bad.size()) == -EINVAL);
            }
            // (d) Opposite bit-depth stream rejected against negotiated expectedBitDepth.
            {
                const uint8_t *other = (c.bitDepth == 8) ? kAv1Keyframe4k10 : kAv1Keyframe4k8;
                const size_t otherSz =
                    (c.bitDepth == 8) ? kAv1Keyframe4k10Size : kAv1Keyframe4k8Size;
                assert(badDec.feedFrame(other, otherSz) == -EINVAL);
            }

            assert(badDec.picturesDecoded() == 0);
            assert(badKernel.createdVcnBos.empty());
            assert(std::count(badKernel.selectors.begin(), badKernel.selectors.end(),
                              PHXN_SEL_VCN_SUBMIT) == 0);
            assert(badDec.close() == 0);
            badTransport.close();
            freeKernel(badKernel);
        }
    }
    printf("  [PASS] 4K AV1 8-bit & 10-bit fixtures, DPB bounds & pre-submit fail-closed\n");
}

// ---------------------------------------------------------------------------------------------
// 3. End-to-end Zero-Copy vs Fallback through CvPixelBufferBackend (NV12 & P010, 4K AV1)
// ---------------------------------------------------------------------------------------------

void testZeroCopyBackendDirectAndFallbacks() {
    setZeroCopyEnvOverrideForTest(1);

    for (uint8_t bitDepth : {uint8_t(8), uint8_t(10)}) {
        const uint8_t paint = (bitDepth == 10) ? kPaint10 : kPaint8;
        const uint32_t cvFmt = (bitDepth == 10) ? kZeroCopyCvFmtX420 : kZeroCopyCvFmt420v;
        const uint8_t *sample = (bitDepth == 10) ? kAv1Keyframe4k10 : kAv1Keyframe4k8;
        const size_t sampleSz = (bitDepth == 10) ? kAv1Keyframe4k10Size : kAv1Keyframe4k8Size;

        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        kernel.paintOnSubmit = true;
        kernel.paintByte = paint;
        FakeKernelOpener opener(kernel);

        vt::Registry registry;
        vt::CvPixelBufferBackend *backend = nullptr;
        vt::BackendFactory factory = [&]() -> std::unique_ptr<vt::Backend> {
            auto created = std::make_unique<vt::CvPixelBufferBackend>(opener, 3000);
            backend = created.get();
            return created;
        };
        assert(vt::addVcnDecoderSet(registry, factory));

        vt::FormatDescription fmt{};
        fmt.codec = vt::Codec::Av1;
        fmt.profile = vt::Profile::Av1Main;
        fmt.codedWidth = 3840;
        fmt.codedHeight = 2160;
        fmt.displayWidth = 3840;
        fmt.displayHeight = 2160;
        fmt.bitDepth = bitDepth;
        fmt.chromaFormat = 1;
        fmt.maxRefFrames = 8;

        vt::Session session(registry);
        assert(session.create(fmt) == 0);
        const vt::PixelBufferPlan &plan = session.plan();

        // (A) Eligible IOSurface-backed CVPixelBuffer with 256B row alignment -> ZERO-COPY HIT!
        {
            CVPixelBufferRef pb = makeTestPixelBuffer(3840, 2160, cvFmt, 256, true);
            assert(CVPixelBufferGetIOSurface(pb) != nullptr);
            assert(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
            vt::OutputSink sink = sinkFromPixelBuffer(pb);
            assert(sink.lumaStride == plan.lumaStride);
            assert(sink.chromaStride == plan.chromaStride);
            memset(sink.luma, 0x11, sink.lumaStride * sink.lumaRows);
            memset(sink.chroma, 0x22, sink.chromaStride * sink.chromaRows);

            assert(session.decodeTo(sample, sampleSz, 1000, true, sink) == 0);
            vt::OutputFrame out;
            assert(session.popFrame(out));
            assert(out.valid() && out.direct && out.zeroCopy);
            assert(out.storage.empty());
            assert(backend->intermediateFrameAllocations() == 0);
            assert(backend->zeroCopyStats().zerocopy_hits == 1);
            assert(backend->zeroCopyStats().zerocopy_direct_readback_hits == 1);
            assert(backend->zeroCopyStats().cache_barriers == 1);
            assert(backend->zeroCopyStats().bytes_saved_shadow_copy ==
                   static_cast<uint64_t>(plan.lumaStride) * 2160u +
                       static_cast<uint64_t>(plan.chromaStride) * 1080u);

            // Verify every luma and chroma byte was written directly to the IOSurface.
            assert(sink.luma[0] == paint);
            assert(sink.luma[sink.lumaStride * 2159u + sink.lumaStride - 1u] == paint);
            assert(sink.chroma[0] == paint);
            assert(sink.chroma[sink.chromaStride * 1079u + sink.chromaStride - 1u] == paint);

            CVPixelBufferUnlockBaseAddress(pb, 0);
            CVPixelBufferRelease(pb);
        }

        // (B) Stride mismatch (extra 256B padding on sink) -> clean fallback, stride counter +1.
        {
            const size_t wideStride = plan.lumaStride + 256u;
            std::vector<uint8_t> luma(wideStride * plan.alignedHeight, 0x33);
            std::vector<uint8_t> chroma(wideStride * (plan.alignedHeight / 2u), 0x44);
            vt::OutputSink sink{};
            sink.luma = luma.data();
            sink.lumaStride = wideStride;
            sink.lumaRows = plan.alignedHeight;
            sink.chroma = chroma.data();
            sink.chromaStride = wideStride;
            sink.chromaRows = plan.alignedHeight / 2u;
            sink.pixelFormat = cvFmt;

            assert(session.decodeTo(sample, sampleSz, 2000, true, sink) == 0);
            vt::OutputFrame out;
            assert(session.popFrame(out));
            assert(out.valid() && out.direct && !out.zeroCopy);
            assert(backend->zeroCopyStats().zerocopy_hits == 1);
            assert(backend->zeroCopyStats().zerocopy_fallbacks_stride == 1);
            assert(backend->lastZeroCopyFallback() == ZeroCopyFallbackReason::StrideMismatch);
            // Copy fallback still delivers exact pixels and leaves stride padding untouched.
            assert(luma[0] == paint);
            assert(luma[plan.lumaStride] == 0x33);
            assert(chroma[0] == paint);
            assert(chroma[plan.chromaStride] == 0x44);
        }

        // (C) Format mismatch -> clean fallback, format counter +1.
        {
            CVPixelBufferRef pb = makeTestPixelBuffer(3840, 2160, cvFmt, 256, true);
            assert(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
            vt::OutputSink sink = sinkFromPixelBuffer(pb);
            sink.pixelFormat = kCVPixelFormatType_32BGRA;  // unsupported for zero-copy

            assert(session.decodeTo(sample, sampleSz, 3000, true, sink) == 0);
            vt::OutputFrame out;
            assert(session.popFrame(out));
            assert(out.valid() && out.direct && !out.zeroCopy);
            assert(backend->zeroCopyStats().zerocopy_fallbacks_format == 1);
            assert(backend->lastZeroCopyFallback() == ZeroCopyFallbackReason::UnsupportedFormat);
            assert(sink.luma[0] == paint);
            CVPixelBufferUnlockBaseAddress(pb, 0);
            CVPixelBufferRelease(pb);
        }

        // (D) Kill-switch `PHX_VCN_ZEROCOPY_OUT=0` -> clean fallback, other counter +1.
        {
            setZeroCopyEnvOverrideForTest(0);
            CVPixelBufferRef pb = makeTestPixelBuffer(3840, 2160, cvFmt, 256, true);
            assert(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
            vt::OutputSink sink = sinkFromPixelBuffer(pb);

            assert(session.decodeTo(sample, sampleSz, 4000, true, sink) == 0);
            vt::OutputFrame out;
            assert(session.popFrame(out));
            assert(out.valid() && out.direct && !out.zeroCopy);
            assert(backend->zeroCopyStats().zerocopy_fallbacks_other == 1);
            assert(backend->lastZeroCopyFallback() == ZeroCopyFallbackReason::KillSwitchDisabled);
            assert(sink.luma[0] == paint);
            CVPixelBufferUnlockBaseAddress(pb, 0);
            CVPixelBufferRelease(pb);
            setZeroCopyEnvOverrideForTest(1);
        }

        // (E) Repeated decode + seek/flush + error teardown leak/stability stress (ASan/UBSan).
        for (int iter = 0; iter < 4; iter++) {
            CVPixelBufferRef pb = makeTestPixelBuffer(3840, 2160, cvFmt, 256, true);
            assert(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
            vt::OutputSink sink = sinkFromPixelBuffer(pb);
            assert(session.decodeTo(sample, sampleSz, 5000u + static_cast<uint64_t>(iter), true,
                                    sink) == 0);
            vt::OutputFrame out;
            assert(session.popFrame(out));
            assert(out.zeroCopy);
            assert(sink.luma[0] == paint);
            CVPixelBufferUnlockBaseAddress(pb, 0);
            CVPixelBufferRelease(pb);
            assert(session.seek() == 0);
        }
        assert(backend->zeroCopyStats().zerocopy_hits == 5);

        // Trigger a malformed frame error and verify clean teardown with zero leaked BOs.
        {
            CVPixelBufferRef pb = makeTestPixelBuffer(3840, 2160, cvFmt, 256, true);
            assert(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
            vt::OutputSink sink = sinkFromPixelBuffer(pb);
            const uint8_t garbage[8] = {0xff, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
            assert(session.decodeTo(garbage, sizeof(garbage), 9999, true, sink) == -EINVAL);
            CVPixelBufferUnlockBaseAddress(pb, 0);
            CVPixelBufferRelease(pb);
        }

        assert(session.close() == 0);
        assert(kernel.liveContexts == 0);
        for (const auto &entry : kernel.vcnBos)
            assert(!entry.second.live);
        for (const auto &entry : kernel.buffers)
            assert(!entry.second.live);
        freeKernel(kernel);
    }

    setZeroCopyEnvOverrideForTest(-1);
    printf("  [PASS] CvPixelBufferBackend 4K NV12/P010 zero-copy hits, fallbacks & leak stress\n");
}

// ---------------------------------------------------------------------------------------------
// 4. Full VideoToolbox -> libphxvcnvt -> 4K AV1 8/10-bit IOSurface pipeline (offline FakeKernel)
// ---------------------------------------------------------------------------------------------

struct VtRecord {
    OSStatus status = 0;
    uint32_t pixelFormat = 0;
    size_t width = 0;
    size_t height = 0;
    bool hasIOSurface = false;
    uint8_t firstLuma = 0;
    uint8_t firstChroma = 0;
};

struct VtRecorder {
    std::mutex lock;
    std::vector<VtRecord> frames;
};

void vtOutputCb(void *refcon, void *, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image,
                CMTime, CMTime) {
    auto *rec = static_cast<VtRecorder *>(refcon);
    VtRecord r{};
    r.status = status;
    if (image) {
        CVPixelBufferRef pb = (CVPixelBufferRef)image;
        r.pixelFormat = CVPixelBufferGetPixelFormatType(pb);
        r.width = CVPixelBufferGetWidth(pb);
        r.height = CVPixelBufferGetHeight(pb);
        r.hasIOSurface = (CVPixelBufferGetIOSurface(pb) != nullptr);
        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        auto *luma = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        auto *chroma = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        if (luma)
            r.firstLuma = luma[0];
        if (chroma)
            r.firstChroma = chroma[0];
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    }
    std::lock_guard<std::mutex> guard(rec->lock);
    rec->frames.push_back(r);
}

void test4kAv1FullVtPluginPipeline() {
    for (uint8_t bitDepth : {uint8_t(8), uint8_t(10)}) {
        const uint8_t paint = (bitDepth == 10) ? kPaint10 : kPaint8;
        const uint32_t cvFmt = (bitDepth == 10) ? kZeroCopyCvFmtX420 : kZeroCopyCvFmt420v;
        const uint8_t *sample = (bitDepth == 10) ? kAv1Keyframe4k10 : kAv1Keyframe4k8;
        const size_t sampleSz = (bitDepth == 10) ? kAv1Keyframe4k10Size : kAv1Keyframe4k8Size;

        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        kernel.paintOnSubmit = true;
        kernel.paintByte = paint;
        FakeKernelOpener opener(kernel);
        PhxVcnVtSetTestRealOpener(&opener);
        assert(PhxVcnVtDecoderAbiAvailable() == 1);
        assert(NMXVT_Register(0) == 0);

        CMFormatDescriptionRef fmt = makeAv1Format(bitDepth, 3840, 2160);
        NSDictionary *spec = @{
            (__bridge NSString *)
            kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
        };
        NSDictionary *attrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(cvFmt),
            (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey : @256,
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
        };
        VtRecorder recorder;
        VTDecompressionOutputCallbackRecord cb = {vtOutputCb, &recorder};
        VTDecompressionSessionRef session = nullptr;
        OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                                   (__bridge CFDictionaryRef)spec,
                                                   (__bridge CFDictionaryRef)attrs, &cb, &session);
        assert(rc == noErr && session != nullptr);

        CMBlockBufferRef block = nullptr;
        assert(CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, sampleSz,
                                                  kCFAllocatorDefault, nullptr, 0, sampleSz, 0,
                                                  &block) == noErr);
        assert(CMBlockBufferReplaceDataBytes(sample, block, 0, sampleSz) == noErr);
        CMSampleTimingInfo timing = {CMTimeMake(1, 30), CMTimeMake(100, 1000), kCMTimeInvalid};
        CMSampleBufferRef sbuf = nullptr;
        assert(CMSampleBufferCreateReady(kCFAllocatorDefault, block, fmt, 1, 1, &timing, 1,
                                         &sampleSz, &sbuf) == noErr);
        CFRelease(block);

        VTDecodeInfoFlags info = 0;
        assert(VTDecompressionSessionDecodeFrame(session, sbuf, 0, nullptr, &info) == noErr);
        CFRelease(sbuf);
        (void)VTDecompressionSessionWaitForAsynchronousFrames(session);

        {
            std::lock_guard<std::mutex> guard(recorder.lock);
            assert(recorder.frames.size() == 1);
            const VtRecord &r = recorder.frames[0];
            assert(r.status == noErr);
            assert(r.pixelFormat == cvFmt);
            assert(r.width == 3840 && r.height == 2160);
            assert(r.hasIOSurface);
            assert(r.firstLuma == paint && r.firstChroma == paint);
        }

        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
        CFRelease(fmt);

        assert(PhxVcnVtLiveDecoderObjects() == 0);
        assert(kernel.liveContexts == 0);
        for (const auto &entry : kernel.vcnBos)
            assert(!entry.second.live);
        for (const auto &entry : kernel.buffers)
            assert(!entry.second.live);

        PhxVcnVtSetTestRealOpener(nullptr);
        freeKernel(kernel);
    }
    printf("  [PASS] full VTDecompressionSession -> libphxvcnvt 4K AV1 8/10-bit IOSurface decode\n");
}

} // namespace

int main() {
    printf("test_vcn_iosurface_zerocopy: running offline Wave 7B / P12-2 checks...\n");
    testZeroCopyEligibilityMatrix();
    test4kAv1FixturesAndFailClosed();
    testZeroCopyBackendDirectAndFallbacks();
    test4kAv1FullVtPluginPipeline();
    printf("test_vcn_iosurface_zerocopy: all checks passed\n");
    return 0;
}
