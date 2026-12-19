//
//  test_phx_vcn_vt_backend.mm — the routing Session over a real CoreVideo backend and the
//  deterministic VCN transport mock. No device, no VideoToolbox session.
//
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <memory>

#include "vcn/phx_vcn_transport.h"
#include "vcn/phx_vcn_vt_backend.h"
#include "vcn/phx_vt_routing.h"

using namespace phx_vcn;
using namespace phx_vcn::vt;

namespace {

FormatDescription makeFormat(Codec codec, Profile profile, uint32_t codedWidth,
                             uint32_t codedHeight, uint32_t displayWidth, uint32_t displayHeight,
                             uint32_t cropLeft, uint32_t cropTop, uint8_t bitDepth) {
    FormatDescription f{};
    f.codec = codec;
    f.profile = profile;
    f.codedWidth = codedWidth;
    f.codedHeight = codedHeight;
    f.displayWidth = displayWidth;
    f.displayHeight = displayHeight;
    f.cropLeft = cropLeft;
    f.cropTop = cropTop;
    f.bitDepth = bitDepth;
    f.chromaFormat = 1;
    f.fullRange = false;
    return f;
}

FormatDescription avc720p() {
    return makeFormat(Codec::Avc1, Profile::AvcHigh, 1920, 1088, 1920, 1080, 0, 0, 8);
}

FormatDescription avcSmall() {
    return makeFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 320, 240, 0, 0, 8);
}

FormatDescription hevcMain10Small() {
    return makeFormat(Codec::Hvc1, Profile::HevcMain10, 320, 256, 320, 240, 0, 8, 10);
}

FormatDescription vp9Profile0Small() {
    FormatDescription f = makeFormat(Codec::Vp9, Profile::Vp9Profile0, 320, 240, 320, 240, 0, 0, 8);
    f.maxRefFrames = 8;
    return f;
}

FormatDescription vp9Profile2Small() {
    FormatDescription f = makeFormat(Codec::Vp9, Profile::Vp9Profile2, 320, 240, 320, 240, 0, 0, 10);
    f.maxRefFrames = 8;
    return f;
}

FormatDescription av1MainSmall(uint8_t bitDepth) {
    FormatDescription f =
        makeFormat(Codec::Av1, Profile::Av1Main, 320, 240, 320, 240, 0, 0, bitDepth);
    f.maxRefFrames = 8;
    return f;
}

double attachmentNumber(CVPixelBufferRef pb, CFStringRef key, bool &ok) {
    CFDictionaryRef ca = static_cast<CFDictionaryRef>(
        CVBufferCopyAttachment(pb, kCVImageBufferCleanApertureKey, nullptr));
    ok = false;
    if (!ca)
        return 0.0;
    CFTypeRef value = CFDictionaryGetValue(ca, key);
    double result = 0.0;
    if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
        ok = CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberDoubleType, &result);
    }
    CFRelease(ca);
    return result;
}

void expectCleanAperture(CVPixelBufferRef pb, uint32_t width, uint32_t height, double hOffset,
                         double vOffset) {
    bool ok = false;
    const double w = attachmentNumber(pb, kCVImageBufferCleanApertureWidthKey, ok);
    assert(ok && w == static_cast<double>(width));
    const double h = attachmentNumber(pb, kCVImageBufferCleanApertureHeightKey, ok);
    assert(ok && h == static_cast<double>(height));
    const double ho = attachmentNumber(pb, kCVImageBufferCleanApertureHorizontalOffsetKey, ok);
    assert(ok && fabs(ho - hOffset) < 1e-9);
    const double vo = attachmentNumber(pb, kCVImageBufferCleanApertureVerticalOffsetKey, ok);
    assert(ok && fabs(vo - vOffset) < 1e-9);
}

void expectPlaneGeometry(CVPixelBufferRef pb, uint32_t width, uint32_t height, uint32_t minStride) {
    assert(CVPixelBufferGetPlaneCount(pb) == 2);
    assert(CVPixelBufferGetWidth(pb) == width);
    assert(CVPixelBufferGetHeight(pb) == height);
    const size_t lumaStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t chromaStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    assert(lumaStride % 256 == 0 && chromaStride % 256 == 0);
    assert(lumaStride >= minStride && chromaStride >= minStride);
    assert(CVPixelBufferGetHeightOfPlane(pb, 0) == height);
    assert(CVPixelBufferGetHeightOfPlane(pb, 1) == (height + 1) / 2);
}

// Compares the pixels of the last decoded frame with the plan storage in the CVPixelBuffer.
void expectBufferMatches(const OutputFrame &frame, CVPixelBufferRef pb) {
    assert(frame.valid());
    assert(CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    const uint8_t *luma = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    const uint8_t *chroma = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t lumaStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t chromaStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const uint8_t *srcLuma = frame.storage.data();
    const uint8_t *srcChroma = frame.storage.data() + frame.plan.chromaOffset;
    // Full valid rows of the display rectangle, not just a prefix.
    for (uint32_t y = 0; y < frame.plan.displayHeight; y += 17)
        assert(memcmp(luma + static_cast<size_t>(frame.plan.cropTop + y) * lumaStride,
                      srcLuma + static_cast<size_t>(frame.plan.cropTop + y) * frame.plan.lumaStride,
                      static_cast<size_t>(frame.plan.displayWidth)) == 0);
    const size_t chromaPixelBytes = frame.plan.format == PixelFormat::P010 ? 2u : 1u;
    const size_t chromaBytes = static_cast<size_t>(frame.plan.displayWidth) * chromaPixelBytes;
    const size_t chromaLeft = static_cast<size_t>(frame.plan.cropLeft) * chromaPixelBytes;
    for (uint32_t y = 0; y < frame.plan.displayHeight / 2; y += 7)
        assert(memcmp(chroma + static_cast<size_t>(frame.plan.cropTop / 2 + y) * chromaStride +
                          chromaLeft,
                      srcChroma +
                          static_cast<size_t>(frame.plan.cropTop / 2 + y) * frame.plan.chromaStride +
                          chromaLeft,
                      chromaBytes) == 0);
    assert(CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
}

void testNv12SessionAndReconfigure() {
    MockVcnTransport transport;
    Registry registry;
    CvPixelBufferBackend *backend = nullptr;
    const BackendFactory factory = [&]() -> std::unique_ptr<Backend> {
        auto created = std::make_unique<CvPixelBufferBackend>(transport);
        backend = created.get();
        return created;
    };
    assert(addVcnDecoderSet(registry, factory));
    assert(registry.count() == 10);

    Session session(registry);
    assert(session.create(avcSmall()) == 0);
    assert(session.isOpen());
    assert(session.registrationIndex() == 0);
    assert(backend != nullptr && backend->pixelBuffer() != nullptr);
    assert(transport.openContexts() == 1);
    assert(session.plan().format == PixelFormat::Nv12);
    assert(session.plan().lumaStride == 512);  // 320 rounded up to the 256-byte row alignment
    assert(session.plan().alignedHeight == 256);
    assert(session.plan().chromaOffset == 512u * 256u);

    CVPixelBufferRef pb = backend->pixelBuffer();
    assert(CVPixelBufferGetPixelFormatType(pb) ==
           kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    expectPlaneGeometry(pb, 320, 240, 320);
    expectCleanAperture(pb, 320, 240, 0.0, 0.0);

    const uint8_t au0[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0x11};
    const uint8_t au1[] = {0x00, 0x00, 0x00, 0x01, 0x41, 0x22};
    const uint8_t au2[] = {0x00, 0x00, 0x00, 0x01, 0x41, 0x33};
    assert(session.decode(au0, sizeof(au0), 100, true) == 0);
    assert(session.decode(au1, sizeof(au1), 200, false) == 0);
    assert(session.decode(au2, sizeof(au2), 300, false) == 0);
    assert(session.deliveredFrames() == 0);
    assert(session.queuedFrames() == 3);

    OutputFrame f1;
    OutputFrame f2;
    OutputFrame f3;
    assert(session.popFrame(f1) && session.popFrame(f2) && session.popFrame(f3));
    assert(f1.pts == 100 && f2.pts == 200 && f3.pts == 300);
    assert(f1.frameIndex == 1 && f2.frameIndex == 2 && f3.frameIndex == 3);
    assert(f1.generation == session.generation());
    assert(f1.storage.size() == session.plan().totalSize);
    assert(backend->decodedFrames() == 3);
    assert(backend->stats().decodedFrames == 3);
    assert(transport.totalDecodedFrames() == 3);
    assert(memcmp(f1.storage.data(), f3.storage.data(), 128) != 0);  // distinct frames
    expectBufferMatches(f3, pb);

    // Seek: generation bump, stale PTS never delivered, the same buffer/context is reused.
    const uint64_t beforeSeek = session.generation();
    assert(session.seek() == 0);
    assert(session.generation() == beforeSeek + 1);
    assert(session.seekCount() == 1);
    assert(session.decode(au0, sizeof(au0), 400, true) == 0);
    assert(session.decodeAtGeneration(beforeSeek, au1, sizeof(au1), 401, false) == -ESTALE);
    OutputFrame seeked;
    assert(session.popFrame(seeked));
    assert(seeked.pts == 400 && seeked.generation == beforeSeek + 1);
    assert(seeked.frameIndex == 4);
    assert(transport.totalDecodedFrames() == 4);

    // Resolution switch: a fresh context and a fresh CVPixelBuffer at the new coded size.
    const uint32_t oldHandle = backend->context().handle;
    assert(session.reconfigure(avc720p()) == 0);
    assert(transport.openContexts() == 1);
    assert(backend->context().handle != oldHandle);
    pb = backend->pixelBuffer();
    assert(CVPixelBufferGetPixelFormatType(pb) ==
           kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    expectPlaneGeometry(pb, 1920, 1088, 1920);
    // 1080 rows inside 1088, cropped at the bottom: the clean-aperture centre sits 4 rows above.
    expectCleanAperture(pb, 1920, 1080, 0.0, -4.0);
    assert(session.plan().lumaStride == 2048);

    const uint8_t au720[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0x44};
    assert(session.decode(au720, sizeof(au720), 500, true) == 0);
    OutputFrame switched;
    assert(session.popFrame(switched));
    assert(switched.pts == 500 && switched.plan.codedWidth == 1920);
    assert(transport.totalDecodedFrames() == 5);
    expectBufferMatches(switched, pb);

    assert(session.close() == 0);
    assert(transport.openContexts() == 0);
    assert(transport.totalDecodedFrames() == 5);
}

void testP010Session() {
    MockVcnTransport transport;
    Registry registry;
    CvPixelBufferBackend *backend = nullptr;
    const BackendFactory factory = [&]() -> std::unique_ptr<Backend> {
        auto created = std::make_unique<CvPixelBufferBackend>(transport);
        backend = created.get();
        return created;
    };
    assert(addVcnDecoderSet(registry, factory));

    Session session(registry);
    assert(session.create(hevcMain10Small()) == 0);
    assert(session.registrationIndex() == 2);  // Main10 registration, P010 output
    assert(session.plan().format == PixelFormat::P010);
    assert(session.plan().lumaStride == 768);   // 320 * 2 rounded up to 256
    assert(session.plan().alignedHeight == 256);
    assert(session.plan().chromaOffset == 768u * 256u);

    CVPixelBufferRef pb = backend->pixelBuffer();
    assert(CVPixelBufferGetPixelFormatType(pb) ==
           kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
    expectPlaneGeometry(pb, 320, 256, 640);
    // 320x240 inside 320x256, cropped 8 rows at the top: symmetric, offset 0.
    expectCleanAperture(pb, 320, 240, 0.0, 0.0);

    const uint8_t au0[] = {0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf};
    const uint8_t au1[] = {0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0xd0};
    assert(session.decode(au0, sizeof(au0), 10, true) == 0);
    assert(session.decode(au1, sizeof(au1), 20, false) == 0);
    OutputFrame a;
    OutputFrame b;
    assert(session.popFrame(a) && session.popFrame(b));
    assert(a.pts == 10 && b.pts == 20);
    assert(b.storage.size() == session.plan().totalSize);
    assert(transport.totalDecodedFrames() == 2);
    expectBufferMatches(b, pb);

    assert(session.close() == 0);
    assert(transport.openContexts() == 0);
}

void testInvalidAndIdempotentLifecycle() {
    MockVcnTransport transport;

    // Direct backend: P010 is only legal for 10-bit HEVC. A mismatched crop is refused too.
    PixelBufferPlan nv12Plan{};
    assert(computePixelBufferPlan(avcSmall(), PixelFormat::Nv12, nv12Plan));
    PixelBufferPlan badPlan = nv12Plan;
    badPlan.format = PixelFormat::P010;
    {
        CvPixelBufferBackend backend(transport);
        assert(backend.configure(avcSmall(), badPlan) == -EINVAL);
        assert(transport.openContexts() == 0);  // nothing leaked
        assert(backend.release() == 0);
        assert(backend.release() == 0);
        assert(backend.pixelBuffer() == nullptr);
    }

    FormatDescription mismatched = avcSmall();
    mismatched.displayWidth = 300;
    {
        CvPixelBufferBackend backend(transport);
        assert(backend.configure(mismatched, nv12Plan) == -EINVAL);
        assert(transport.openContexts() == 0);
    }

    // A real configure/release cycle leaves no context behind, and double release is harmless.
    {
        CvPixelBufferBackend backend(transport);
        assert(backend.configure(avcSmall(), nv12Plan) == 0);
        assert(backend.pixelBuffer() != nullptr);
        assert(transport.openContexts() == 1);
        assert(backend.release() == 0);
        assert(backend.release() == 0);
        assert(backend.pixelBuffer() == nullptr);
        assert(transport.openContexts() == 0);
    }

    // A decode before configure and an empty input are refused without touching the transport.
    {
        CvPixelBufferBackend backend(transport);
        EncodedFrame frame{};
        frame.data = reinterpret_cast<const uint8_t *>("x");
        frame.size = 1;
        OutputFrame out;
        assert(backend.decode(frame, out) == -EINVAL);
        assert(transport.totalDecodedFrames() == 0);
    }
}

void testDirectOutputSinkCopyHelpers() {
    // NV12 with a non-trivial padded source stride, a destination stride larger than the plan, and
    // a conformance crop offset. Padding outside the display rectangle must travel unchanged.
    {
        FormatDescription fmt = makeFormat(Codec::Avc1, Profile::AvcHigh, 100, 80, 92, 72, 4, 2, 8);
        PixelBufferPlan plan{};
        assert(computePixelBufferPlan(fmt, PixelFormat::Nv12, plan));
        assert(plan.lumaStride == 256 && plan.alignedHeight == 96);

        const uint32_t srcLumaStride = 384, srcChromaStride = 320;
        const uint32_t srcLumaRows = plan.alignedHeight;
        const uint32_t srcChromaRows = plan.alignedHeight / 2;
        std::vector<uint8_t> srcLuma(static_cast<size_t>(srcLumaStride) * srcLumaRows);
        std::vector<uint8_t> srcChroma(static_cast<size_t>(srcChromaStride) * srcChromaRows);
        for (size_t i = 0; i < srcLuma.size(); i++)
            srcLuma[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xffu);
        for (size_t i = 0; i < srcChroma.size(); i++)
            srcChroma[i] = static_cast<uint8_t>((i * 53u + 7u) & 0xffu);

        const size_t dstLumaStride = 512, dstChromaStride = 512;
        const size_t dstLumaRows = 100, dstChromaRows = 60;
        std::vector<uint8_t> dstLuma(dstLumaStride * dstLumaRows, 0xEE);
        std::vector<uint8_t> dstChroma(dstChromaStride * dstChromaRows, 0xEE);
        OutputSink sink{};
        sink.luma = dstLuma.data();
        sink.lumaStride = dstLumaStride;
        sink.lumaRows = dstLumaRows;
        sink.chroma = dstChroma.data();
        sink.chromaStride = dstChromaStride;
        sink.chromaRows = dstChromaRows;
        assert(copyPlanesToOutputSink(srcLuma.data(), srcLumaStride, srcLumaRows,
                                      srcChroma.data(), srcChromaStride, srcChromaRows, plan,
                                      sink));

        for (uint32_t y = 0; y < plan.alignedHeight; y++) {
            assert(memcmp(dstLuma.data() + y * dstLumaStride, srcLuma.data() + y * srcLumaStride,
                          plan.lumaStride) == 0);
            // Destination columns beyond the planned row width are untouched.
            for (size_t x = plan.lumaStride; x < dstLumaStride; x++)
                assert(dstLuma[y * dstLumaStride + x] == 0xEE);
        }
        for (uint32_t y = plan.alignedHeight; y < dstLumaRows; y++)
            for (size_t x = 0; x < dstLumaStride; x++)
                assert(dstLuma[y * dstLumaStride + x] == 0xEE);
        for (uint32_t y = 0; y < plan.alignedHeight / 2; y++) {
            assert(memcmp(dstChroma.data() + y * dstChromaStride,
                          srcChroma.data() + y * srcChromaStride, plan.chromaStride) == 0);
            for (size_t x = plan.chromaStride; x < dstChromaStride; x++)
                assert(dstChroma[y * dstChromaStride + x] == 0xEE);
        }
        // The crop rectangle's samples are bit-exact inside the sink at their original offsets.
        for (uint32_t y = 0; y < plan.displayHeight; y++) {
            const uint8_t *src = srcLuma.data() +
                                 static_cast<size_t>(plan.cropTop + y) * srcLumaStride +
                                 plan.cropLeft;
            const uint8_t *dst = dstLuma.data() +
                                 static_cast<size_t>(plan.cropTop + y) * dstLumaStride +
                                 plan.cropLeft;
            assert(memcmp(dst, src, plan.displayWidth) == 0);
        }
    }

    // P010 10-bit with a conformance crop and differing source/destination pitches: both planes
    // (16-bit little-endian samples) copy bit-exactly, including crop offsets.
    {
        FormatDescription fmt = makeFormat(Codec::Hvc1, Profile::HevcMain10, 320, 256, 320, 240, 0,
                                           8, 10);
        PixelBufferPlan plan{};
        assert(computePixelBufferPlan(fmt, PixelFormat::P010, plan));
        assert(plan.lumaStride == 768 && plan.alignedHeight == 256);

        const uint32_t srcLumaStride = 896, srcChromaStride = 1024;
        const uint32_t srcLumaRows = plan.alignedHeight;
        const uint32_t srcChromaRows = plan.alignedHeight / 2;
        std::vector<uint8_t> srcLuma(static_cast<size_t>(srcLumaStride) * srcLumaRows);
        std::vector<uint8_t> srcChroma(static_cast<size_t>(srcChromaStride) * srcChromaRows);
        for (size_t i = 0; i < srcLuma.size(); i++)
            srcLuma[i] = static_cast<uint8_t>((i * 19u + 3u) & 0xffu);
        for (size_t i = 0; i < srcChroma.size(); i++)
            srcChroma[i] = static_cast<uint8_t>((i * 29u + 5u) & 0xffu);

        std::vector<uint8_t> dstLuma(static_cast<size_t>(plan.lumaStride) * plan.alignedHeight,
                                     0xCC);
        std::vector<uint8_t> dstChroma(static_cast<size_t>(plan.chromaStride) *
                                           (plan.alignedHeight / 2u),
                                       0xCC);
        OutputSink sink{};
        sink.luma = dstLuma.data();
        sink.lumaStride = plan.lumaStride;
        sink.lumaRows = plan.alignedHeight;
        sink.chroma = dstChroma.data();
        sink.chromaStride = plan.chromaStride;
        sink.chromaRows = plan.alignedHeight / 2u;
        assert(copyPlanesToOutputSink(srcLuma.data(), srcLumaStride, srcLumaRows,
                                      srcChroma.data(), srcChromaStride, srcChromaRows, plan,
                                      sink));
        for (uint32_t y = 0; y < plan.alignedHeight; y++)
            assert(memcmp(dstLuma.data() + y * sink.lumaStride,
                          srcLuma.data() + y * srcLumaStride, plan.lumaStride) == 0);
        for (uint32_t y = 0; y < plan.alignedHeight / 2; y++)
            assert(memcmp(dstChroma.data() + y * sink.chromaStride,
                          srcChroma.data() + y * srcChromaStride, plan.chromaStride) == 0);
        for (uint32_t y = 0; y < plan.displayHeight; y++) {
            const uint8_t *src = srcLuma.data() +
                                 static_cast<size_t>(plan.cropTop + y) * srcLumaStride +
                                 static_cast<size_t>(plan.cropLeft) * 2u;
            const uint8_t *dst = dstLuma.data() +
                                 static_cast<size_t>(plan.cropTop + y) * sink.lumaStride +
                                 static_cast<size_t>(plan.cropLeft) * 2u;
            assert(memcmp(dst, src, static_cast<size_t>(plan.displayWidth) * 2u) == 0);
        }
    }

    // Storage -> sink uses the same bounded copy as the direct path (used by fallback backends).
    {
        FormatDescription fmt = avcSmall();
        PixelBufferPlan plan{};
        assert(computePixelBufferPlan(fmt, PixelFormat::Nv12, plan));
        std::vector<uint8_t> storage(plan.totalSize);
        assert(fillPixelBufferPattern(storage, plan, 7));
        const size_t sinkStride = plan.lumaStride + 256;
        std::vector<uint8_t> luma(sinkStride * plan.alignedHeight, 0xAA);
        std::vector<uint8_t> chroma(sinkStride * (plan.alignedHeight / 2u), 0xAA);
        OutputSink sink{};
        sink.luma = luma.data();
        sink.lumaStride = sinkStride;
        sink.lumaRows = plan.alignedHeight;
        sink.chroma = chroma.data();
        sink.chromaStride = sinkStride;
        sink.chromaRows = plan.alignedHeight / 2u;
        assert(copyStorageToOutputSink(storage, plan, sink));
        for (uint32_t y = 0; y < plan.alignedHeight; y++)
            assert(memcmp(luma.data() + y * sinkStride, storage.data() + y * plan.lumaStride,
                          plan.lumaStride) == 0);
        for (uint32_t y = 0; y < plan.alignedHeight / 2u; y++)
            assert(memcmp(chroma.data() + y * sinkStride,
                          storage.data() + plan.chromaOffset + y * plan.chromaStride,
                          plan.chromaStride) == 0);
    }
}

// VP9 Profile 0/2 and AV1 Main 8/10-bit route to the four new hardware registrations, plan on the
// 64-row VP9/AV1 alignment, produce NV12/P010, and decode end-to-end through the mock transport.
void testVp9Av1Session() {
    struct Case {
        FormatDescription format;
        int registrationIndex;
        PixelFormat pixelFormat;
        uint32_t cvFormat;
        uint32_t lumaStride;
    };
    const Case cases[] = {
        {vp9Profile0Small(), 3, PixelFormat::Nv12, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
         512},
        {vp9Profile2Small(), 4, PixelFormat::P010, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
         768},
        {av1MainSmall(8), 5, PixelFormat::Nv12, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 512},
        {av1MainSmall(10), 6, PixelFormat::P010, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
         768},
    };
    for (const Case &c : cases) {
        MockVcnTransport transport;
        Registry registry;
        CvPixelBufferBackend *backend = nullptr;
        const BackendFactory factory = [&]() -> std::unique_ptr<Backend> {
            auto created = std::make_unique<CvPixelBufferBackend>(transport);
            backend = created.get();
            return created;
        };
        assert(addVcnDecoderSet(registry, factory));
        assert(registry.count() == 10);

        Session session(registry);
        assert(session.create(c.format) == 0);
        assert(session.registrationIndex() == c.registrationIndex);
        assert(session.plan().format == c.pixelFormat);
        assert(session.plan().alignedHeight == 256);  // 240 rounded to the 64-row VP9/AV1 alignment
        assert(session.plan().lumaStride == c.lumaStride);
        assert(session.plan().chromaOffset == c.lumaStride * 256u);

        CVPixelBufferRef pb = backend->pixelBuffer();
        assert(pb != nullptr);
        assert(CVPixelBufferGetPixelFormatType(pb) == c.cvFormat);
        expectPlaneGeometry(pb, 320, 240, c.lumaStride);

        const uint8_t sample[] = {0x00, 0x11, 0x22, 0x33, 0x44};
        assert(session.decode(sample, sizeof(sample), 77, true) == 0);
        OutputFrame out;
        assert(session.popFrame(out));
        assert(out.pts == 77 && out.frameIndex == 1);
        assert(out.plan.format == c.pixelFormat);
        assert(out.storage.size() == session.plan().totalSize);
        expectBufferMatches(out, pb);

        // Direct sink decode for the new codecs: the mock writes the same pattern straight into the
        // caller planes and never retains a storage copy.
        const uint32_t sinkStride = session.plan().lumaStride + 256u;
        std::vector<uint8_t> luma(static_cast<size_t>(sinkStride) * session.plan().alignedHeight,
                                  0xE1);
        std::vector<uint8_t> chroma(
            static_cast<size_t>(sinkStride) * (session.plan().alignedHeight / 2u), 0xE2);
        OutputSink sink{};
        sink.luma = luma.data();
        sink.lumaStride = sinkStride;
        sink.lumaRows = session.plan().alignedHeight;
        sink.chroma = chroma.data();
        sink.chromaStride = sinkStride;
        sink.chromaRows = session.plan().alignedHeight / 2u;
        assert(session.decodeTo(sample, sizeof(sample), 78, false, sink) == 0);
        OutputFrame direct;
        assert(session.popFrame(direct));
        assert(direct.pts == 78 && direct.direct && direct.storage.empty());
        assert(backend->intermediateFrameBytes() == 0);
        // Planned row extents hold the decoded pattern; columns past the plan stay untouched.
        std::vector<uint8_t> expected(session.plan().totalSize);
        assert(fillPixelBufferPattern(expected, session.plan(), 2));
        for (uint32_t y = 0; y < session.plan().alignedHeight; y++) {
            assert(memcmp(luma.data() + y * sinkStride, expected.data() + y * session.plan().lumaStride,
                          session.plan().lumaStride) == 0);
            for (size_t x = session.plan().lumaStride; x < sinkStride; x++)
                assert(luma[y * sinkStride + x] == 0xE1);
        }
        for (uint32_t y = 0; y < session.plan().alignedHeight / 2u; y++) {
            assert(memcmp(chroma.data() + y * sinkStride,
                          expected.data() + session.plan().chromaOffset +
                              y * session.plan().chromaStride,
                          session.plan().chromaStride) == 0);
            for (size_t x = session.plan().chromaStride; x < sinkStride; x++)
                assert(chroma[y * sinkStride + x] == 0xE2);
        }

        assert(session.close() == 0);
        assert(transport.openContexts() == 0);
    }
}

} // namespace

int main() {
    testNv12SessionAndReconfigure();
    testP010Session();
    testInvalidAndIdempotentLifecycle();
    testDirectOutputSinkCopyHelpers();
    testVp9Av1Session();
    fprintf(stderr, "test_phx_vcn_vt_backend: all checks passed\n");
    return 0;
}
