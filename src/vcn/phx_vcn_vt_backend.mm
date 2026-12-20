//
//  phx_vcn_vt_backend.mm — CoreVideo-backed VCN decode backend (mock and real modes).
//
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include <errno.h>
#include <string.h>

#include <algorithm>

#include "phx_vcn_vt_backend.h"

#include "../phxbringup/PhxVcnABI.h"
#include "phx_video_decoder.h"
#include "phx_vcn_coherent_arena.h"
#include "phx_vcn_gpuvm_budget.h"
#include "phx_vcn_userclient_transport.h"

namespace phx_vcn {
namespace vt {
namespace {

// Row copies are bounded by both the CV allocation and the plan; CV may round the plane height
// down to the coded height while the plan is padded to 32/64.
void copyPlane(const std::vector<uint8_t> &storage, size_t storageOffset, uint32_t storageStride,
               CVPixelBufferRef pixelBuffer, size_t plane, uint32_t plannedRows) {
    uint8_t *dst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, plane));
    const size_t dstStride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, plane);
    const size_t dstHeight = CVPixelBufferGetHeightOfPlane(pixelBuffer, plane);
    if (!dst || dstStride == 0 || dstHeight == 0)
        return;
    const size_t rows = std::min<size_t>(plannedRows, dstHeight);
    const size_t bytes = std::min<size_t>(storageStride, dstStride);
    for (size_t y = 0; y < rows; y++) {
        memcpy(dst + y * dstStride, storage.data() + storageOffset + y * storageStride, bytes);
    }
}

// Copy one linear plane (source pitch may differ) into the plan's storage layout.
void copyLinearPlane(const uint8_t *src, uint32_t srcPitch, uint32_t srcRows,
                     std::vector<uint8_t> &storage, size_t dstOffset, uint32_t dstPitch,
                     uint32_t dstRows) {
    if (!src || srcPitch == 0)
        return;
    const uint32_t rows = std::min(srcRows, dstRows);
    const uint32_t bytes = std::min(srcPitch, dstPitch);
    for (uint32_t y = 0; y < rows; y++) {
        const size_t dst = dstOffset + static_cast<size_t>(y) * dstPitch;
        if (dst + bytes > storage.size())
            break;
        memcpy(storage.data() + dst, src + static_cast<size_t>(y) * srcPitch, bytes);
    }
}

int createPixelBuffer(const PixelBufferPlan &plan, CVPixelBufferRef &out) {
    const uint32_t cvFormat = cvPixelFormatType(plan.format);
    if (cvFormat == 0)
        return -EINVAL;

    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey : @256,
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    CVPixelBufferRef pb = nullptr;
    const CVReturn rc = CVPixelBufferCreate(kCFAllocatorDefault, plan.codedWidth, plan.codedHeight,
                                            cvFormat, (__bridge CFDictionaryRef)attrs, &pb);
    if (rc != kCVReturnSuccess || !pb)
        return rc != kCVReturnSuccess ? static_cast<int>(rc) : -ENOMEM;

    // CVPixelBuffer must give us the geometry the VCN decoders write: two planes, rows that are a
    // multiple of 256 bytes, and room for the full coded height.
    const size_t lumaStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t chromaStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    if (CVPixelBufferGetPlaneCount(pb) != 2 || (lumaStride % 256) != 0 || (chromaStride % 256) != 0 ||
        lumaStride < plan.lumaStride || chromaStride < plan.chromaStride ||
        CVPixelBufferGetHeightOfPlane(pb, 0) < plan.codedHeight) {
        CFRelease(pb);
        return -EINVAL;
    }

    // Publish the SPS crop as the clean aperture. Offsets are the clean-aperture centre relative
    // to the coded-frame centre, so a symmetric crop has offset 0.
    const double hOffset = static_cast<double>(plan.cropLeft) +
                           static_cast<double>(plan.displayWidth) / 2.0 -
                           static_cast<double>(plan.codedWidth) / 2.0;
    const double vOffset = static_cast<double>(plan.cropTop) +
                           static_cast<double>(plan.displayHeight) / 2.0 -
                           static_cast<double>(plan.codedHeight) / 2.0;
    NSDictionary *cleanAperture = @{
        (__bridge NSString *)kCVImageBufferCleanApertureWidthKey : @(plan.displayWidth),
        (__bridge NSString *)kCVImageBufferCleanApertureHeightKey : @(plan.displayHeight),
        (__bridge NSString *)kCVImageBufferCleanApertureHorizontalOffsetKey : @(hOffset),
        (__bridge NSString *)kCVImageBufferCleanApertureVerticalOffsetKey : @(vOffset),
    };
    CVBufferSetAttachment(pb, kCVImageBufferCleanApertureKey,
                          (__bridge CFDictionaryRef)cleanAperture,
                          kCVAttachmentMode_ShouldPropagate);

    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *luma = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    if (luma)
        memset(luma, 0, lumaStride * CVPixelBufferGetHeightOfPlane(pb, 0));
    uint8_t *chroma = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    if (chroma)
        memset(chroma, 0, chromaStride * CVPixelBufferGetHeightOfPlane(pb, 1));
    CVPixelBufferUnlockBaseAddress(pb, 0);

    out = pb;
    return 0;
}

bool planMatches(const FormatDescription &format, const PixelBufferPlan &plan) {
    return format.valid() && plan.valid() && plan.codedWidth == format.codedWidth &&
           plan.codedHeight == format.codedHeight && plan.displayWidth == format.displayWidth &&
           plan.displayHeight == format.displayHeight && plan.cropLeft == format.cropLeft &&
           plan.cropTop == format.cropTop;
}

// The reference count the decoder will actually use, clamped to what the parsers can carry. A
// manually built FormatDescription that did not come through the SPS parser keeps the historical
// single-reference assumption (and is then sized conservatively by the planner).
uint32_t coherentRefsFor(const FormatDescription &format) {
    if (format.codec == Codec::Vp9 || format.codec == Codec::Av1)
        return 8u;
    uint32_t refs = format.maxRefFrames ? format.maxRefFrames : 1u;
    if (refs > phx_vcn::kCoherentMaxRefs)
        refs = phx_vcn::kCoherentMaxRefs;
    return refs;
}

// The kernel VCN ABI names only the canonical sample-entry FourCCs ('avc1' / 'hvc1'). avc3 /
// hev1 normalize onto the same VCN contexts after profile validation.
uint32_t vcnCodecFourcc(Codec codec) {
    switch (codec) {
    case Codec::Avc3:
        return PHXN_VCN_CODEC_AVC1;
    case Codec::Hev1:
        return PHXN_VCN_CODEC_HVC1;
    case Codec::Avc1:
    case Codec::Hvc1:
    case Codec::Vp9:
    case Codec::Av1:
        return fourcc(codec);
    }
    return 0;
}

} // namespace

CvPixelBufferBackend::CvPixelBufferBackend(VcnTransport &transport, uint32_t waitTimeoutMs)
    : mockTransport_(&transport), realMode_(false), waitTimeoutMs_(waitTimeoutMs) {}

CvPixelBufferBackend::CvPixelBufferBackend(RealTransportOpener &opener, uint32_t waitTimeoutMs)
    : opener_(&opener), realMode_(true), waitTimeoutMs_(waitTimeoutMs) {}

CvPixelBufferBackend::~CvPixelBufferBackend() { release(); }

int CvPixelBufferBackend::configure(const FormatDescription &format, const PixelBufferPlan &plan) {
    if (!planMatches(format, plan))
        return -EINVAL;
    if (plan.format == PixelFormat::P010 &&
        (format.codec == Codec::Avc1 || format.codec == Codec::Avc3 || format.bitDepth < 10))
        return -EINVAL;

    release();
    return realMode_ ? configureReal(format, plan) : configureMock(format, plan);
}

int CvPixelBufferBackend::configureMock(const FormatDescription &format,
                                        const PixelBufferPlan &plan) {
    VcnCreateContext request{};
    request.codecFourcc = vcnCodecFourcc(format.codec);
    request.codedWidth = plan.codedWidth;
    request.codedHeight = plan.codedHeight;
    request.bitDepth = format.bitDepth;
    request.dpbSlots = 16;
    request.ringDwords = 1024;

    VcnContextInfo context{};
    int rc = mockTransport_->createContext(request, context);
    if (rc != 0)
        return rc;

    CVPixelBufferRef pb = nullptr;
    rc = createPixelBuffer(plan, pb);
    if (rc != 0) {
        mockTransport_->releaseContext(context.handle);
        return rc;
    }

    format_ = format;
    plan_ = plan;
    context_ = context;
    pixelBuffer_ = pb;
    stats_ = VcnStats{};
    frameIndex_ = 0;
    configured_ = true;
    return 0;
}

int CvPixelBufferBackend::configureReal(const FormatDescription &format,
                                        const PixelBufferPlan &plan) {
    if (!opener_)
        return -ENOTCONN;

    UserClientConfig request{};
    request.codecFourcc = vcnCodecFourcc(format.codec);
    request.codedWidth = plan.codedWidth;
    request.codedHeight = plan.codedHeight;
    request.bitDepth = format.bitDepth;
    request.ringDwords = 1024;
    request.waitTimeoutMs = waitTimeoutMs_;
    // Stage 2: when the kernel advertises dynamic per-BO VCN GPUVM (HELLO/INFO capability)
    // and user-space has not opted out (NVMTL_VCN_GPUVM=0), plan against the dynamic quotas: 4K
    // HEVC Main10 refs=3..8 and 4K VP9/AV1 now fit (1 GiB/context, 2 GiB/connection, plus the live
    // pool budget) instead of the 128 MiB coherent ceiling. dpb_slots is the exact SPS reference
    // count (no coherent slot inflation). Otherwise keep the exact Stage 10A coherent path.
    const uint32_t refs = coherentRefsFor(format);
    const bool dynamic =
        opener_->gpuVmBoAvailable() && phx_vcn::gpuVmModeEnvAllowed();
    if (dynamic) {
        const uint64_t poolBytes = opener_->gpuVmPoolBytes();
        request.dpbSlots = gpuVmDpbSlotsForStream(request.codecFourcc, request.codedWidth,
                                                  request.codedHeight, request.bitDepth, refs,
                                                  poolBytes);
        if (request.dpbSlots == 0)
            return -ENOMEM;   // dynamic quotas/pool cannot hold the stream: fail closed
        request.flags = PHXN_VCN_F_GPUVM_BO;
    } else {
        uint64_t poolBytes = opener_->coherentPoolBytes();
        if (poolBytes < (1ull << 20) || poolBytes > PHXN_VCN_MAX_MC_ARENA)
            poolBytes = PHXN_VCN_MAX_MC_ARENA;
        request.dpbSlots = coherentDpbSlotsForStream(request.codecFourcc, request.codedWidth,
                                                     request.codedHeight, request.bitDepth, refs,
                                                     poolBytes);
        if (request.dpbSlots == 0)
            return -ENOMEM;   // no slot count fits the coherent pool: fail closed, never fall back
        request.flags = PHXN_VCN_F_COHERENT_MC;
    }

    realTransport_ = opener_->open(request);
    if (!realTransport_)
        return -ENOTCONN;

    VideoDecoder::Config decoderConfig{};
    switch (format.codec) {
    case Codec::Avc1:
    case Codec::Avc3:
        decoderConfig.codec = phx_vcn::Codec::H264;
        break;
    case Codec::Hvc1:
    case Codec::Hev1:
        decoderConfig.codec = phx_vcn::Codec::Hevc;
        break;
    case Codec::Vp9:
        decoderConfig.codec = phx_vcn::Codec::Vp9;
        break;
    case Codec::Av1:
        decoderConfig.codec = phx_vcn::Codec::Av1;
        break;
    }
    decoderConfig.waitTimeoutMs = waitTimeoutMs_;
    decoderConfig.dpbAlignment = 0;      // 32 for H.264 / 64 for HEVC Main10, VP9, AV1
    decoderConfig.maxReorderFrames = 0;  // low latency: one picture in, one picture out
    decoderConfig.lowLatency = true;
    decoderConfig.preferP010For10Bit = true;
    decoderConfig.expectedWidth = format.codedWidth;
    decoderConfig.expectedHeight = format.codedHeight;
    decoderConfig.expectedBitDepth = format.bitDepth;
    videoDecoder_ = std::make_unique<VideoDecoder>(*realTransport_, decoderConfig);

    CVPixelBufferRef pb = nullptr;
    const int rc = createPixelBuffer(plan, pb);
    if (rc != 0) {
        videoDecoder_.reset();
        realTransport_.reset();
        return rc;
    }

    format_ = format;
    plan_ = plan;
    context_ = VcnContextInfo{};
    context_.handle = 1;  // opaque diagnostic handle for the real path
    pixelBuffer_ = pb;
    stats_ = VcnStats{};
    frameIndex_ = 0;
    fault_ = 0;
    configured_ = true;
    return 0;
}

int CvPixelBufferBackend::decode(const EncodedFrame &frame, OutputFrame &output) {
    if (!configured_ || !pixelBuffer_)
        return -EINVAL;
    if (!frame.data || frame.size == 0)
        return -EINVAL;
    return realMode_ ? decodeReal(frame, output) : decodeMock(frame, output);
}

int CvPixelBufferBackend::decodeMock(const EncodedFrame &frame, OutputFrame &output) {
    const uint64_t dwords = (static_cast<uint64_t>(frame.size) + 3ull) / 4ull;
    if (dwords == 0 || dwords > 0x40000ull)
        return -EINVAL;

    // The transport owns the real IB mapping. Until the M2 user client exists, the IB address is
    // a deterministic synthetic one and the encoded bytes stay host-side.
    VcnSubmit submit{};
    submit.ibVa = 0x2000000000ull + static_cast<uint64_t>(frameIndex_ + 1u) * 0x1000ull;
    submit.ibDwords = static_cast<uint32_t>(dwords);
    submit.timeoutMs = waitTimeoutMs_;
    uint64_t fence = 0;
    int rc = mockTransport_->submit(context_.handle, submit, fence);
    if (rc != 0)
        return rc;

    VcnWait wait{};
    wait.fenceSeq = fence;
    wait.timeoutMs = waitTimeoutMs_;
    rc = mockTransport_->wait(context_.handle, wait);
    if (rc != 0)
        return rc;
    rc = mockTransport_->stats(context_.handle, stats_);
    if (rc != 0)
        return rc;

    frameIndex_++;
    output = OutputFrame{};
    output.generation = frame.generation;
    output.pts = frame.pts;
    output.frameIndex = frameIndex_;
    output.keyframe = frame.keyframe;
    output.plan = plan_;
    output.storage.assign(static_cast<size_t>(plan_.totalSize), 0);
    if (!fillPixelBufferPattern(output.storage, plan_, frameIndex_))
        return -ENOMEM;

    CVPixelBufferLockBaseAddress(pixelBuffer_, 0);
    copyPlane(output.storage, 0, plan_.lumaStride, pixelBuffer_, 0, plan_.alignedHeight);
    copyPlane(output.storage, plan_.chromaOffset, plan_.chromaStride, pixelBuffer_, 1,
              plan_.alignedHeight / 2u);
    CVPixelBufferUnlockBaseAddress(pixelBuffer_, 0);
    return 0;
}

int CvPixelBufferBackend::decodeReal(const EncodedFrame &frame, OutputFrame &output) {
    return decodeRealInternal(frame, &output, nullptr);
}

int CvPixelBufferBackend::decodeTo(const EncodedFrame &frame, const OutputSink &sink,
                                   OutputFrame &output) {
    if (!configured_ || !pixelBuffer_)
        return -EINVAL;
    if (!frame.data || frame.size == 0)
        return -EINVAL;
    if (!sink.valid())
        return -EINVAL;
    if (!realMode_) {
        const int rc = decodeMock(frame, output);
        if (rc != 0)
            return rc;
        if (!output.direct) {
            if (!copyStorageToOutputSink(output.storage, output.plan, sink))
                return -EBADMSG;
            output.direct = true;
            output.storage.clear();
            output.storage.shrink_to_fit();
        }
        return 0;
    }
    return decodeRealInternal(frame, &output, &sink);
}

int CvPixelBufferBackend::decodeRealToSink(const EncodedFrame &frame, const OutputSink &sink,
                                           OutputFrame &output) {
    return decodeRealInternal(frame, &output, &sink);
}

int CvPixelBufferBackend::decodeRealInternal(const EncodedFrame &frame, OutputFrame *outputPtr,
                                             const OutputSink *sink) {
    if (!videoDecoder_ || !realTransport_)
        return -ENOTCONN;
    if (fault_ != 0)
        return fault_;
    if (!outputPtr)
        return -EINVAL;
    OutputFrame &output = *outputPtr;

    videoDecoder_->queuePts(static_cast<int64_t>(frame.pts));
    int rc = 0;
    if (format_.codec == Codec::Vp9 || format_.codec == Codec::Av1) {
        rc = videoDecoder_->feedFrame(frame.data, frame.size);
    } else {
        const uint32_t lengthSize = format_.nalLengthSize == 1 || format_.nalLengthSize == 2 ||
                                            format_.nalLengthSize == 4
                                        ? format_.nalLengthSize
                                        : 4u;
        rc = videoDecoder_->feedLengthPrefixed(frame.data, frame.size, lengthSize);
    }
    if (rc != 0) {
        fault_ = rc;
        return rc;
    }

    VideoFrame decoded;
    if (!videoDecoder_->popFrame(decoded)) {
        // Low latency should produce one frame per access unit. If the decoder needs a drain,
        // flush once and look again; anything else is a device fault.
        if (videoDecoder_->flush() != 0 || !videoDecoder_->popFrame(decoded)) {
            fault_ = videoDecoder_->fault() != 0 ? videoDecoder_->fault() : -EIO;
            return fault_;
        }
    }

    output = OutputFrame{};
    output.generation = frame.generation;
    output.pts = decoded.frame.pts == kNoPts ? frame.pts
                                             : static_cast<uint64_t>(decoded.frame.pts);
    output.frameIndex = frameIndex_ + 1u;
    output.keyframe = frame.keyframe;
    output.plan = plan_;

    // The decoder produces a linear NV12/P010 surface: luma at cpu, chroma immediately after
    // surface.totalSize. On the direct VT path (sink != null) copy straight from the decoded
    // surface into the caller's locked destination planes: no intermediate frame allocation and
    // no second full-frame memcpy. The legacy decode() path still materialises storage for tests
    // and callers that inspect OutputFrame::storage.
    const uint8_t *luma = decoded.frame.cpu;
    const uint8_t *chroma = decoded.frame.cpu ? decoded.frame.cpu + decoded.frame.surface.totalSize
                                              : nullptr;
    if (sink) {
        if (!copyPlanesToOutputSink(luma, decoded.frame.surface.lumaPitch,
                                    decoded.frame.surface.alignedHeight, chroma,
                                    decoded.frame.surface.chromaPitch,
                                    decoded.frame.surface.chromaAlignedHeight, plan_, *sink)) {
            (void)videoDecoder_->releaseFrame(decoded.frame.slotIndex);
            fault_ = -EINVAL;
            return fault_;
        }
        output.direct = true;
    } else {
        output.storage.assign(static_cast<size_t>(plan_.totalSize), 0);
        intermediateFrameAllocations_++;
        intermediateFrameBytes_ += plan_.totalSize;
        copyLinearPlane(luma, decoded.frame.surface.lumaPitch,
                        decoded.frame.surface.alignedHeight, output.storage, 0, plan_.lumaStride,
                        plan_.alignedHeight);
        copyLinearPlane(chroma, decoded.frame.surface.chromaPitch,
                        decoded.frame.surface.chromaAlignedHeight, output.storage,
                        plan_.chromaOffset, plan_.chromaStride, plan_.alignedHeight / 2u);
    }

    (void)videoDecoder_->releaseFrame(decoded.frame.slotIndex);

    frameIndex_++;
    stats_.decodedFrames = frameIndex_;
    stats_.powerState = kVcnPowerOn;

    if (!sink) {
        CVPixelBufferLockBaseAddress(pixelBuffer_, 0);
        copyPlane(output.storage, 0, plan_.lumaStride, pixelBuffer_, 0, plan_.alignedHeight);
        copyPlane(output.storage, plan_.chromaOffset, plan_.chromaStride, pixelBuffer_, 1,
                  plan_.alignedHeight / 2u);
        CVPixelBufferUnlockBaseAddress(pixelBuffer_, 0);
    }
    return 0;
}

int CvPixelBufferBackend::flush() {
    if (realMode_) {
        if (!videoDecoder_)
            return 0;
        const int rc = videoDecoder_->flush();
        if (rc != 0) {
            fault_ = rc;
            return rc;
        }
        return 0;
    }
    return 0;
}

int CvPixelBufferBackend::release() {
    if (pixelBuffer_) {
        CVPixelBufferRelease(pixelBuffer_);
        pixelBuffer_ = nullptr;
    }
    if (videoDecoder_) {
        (void)videoDecoder_->close();
        videoDecoder_.reset();
    }
    realTransport_.reset();
    if (!realMode_ && mockTransport_ && context_.handle != 0)
        mockTransport_->releaseContext(context_.handle);
    context_ = VcnContextInfo{};
    configured_ = false;
    frameIndex_ = 0;
    stats_ = VcnStats{};
    fault_ = 0;
    intermediateFrameAllocations_ = 0;
    intermediateFrameBytes_ = 0;
    return 0;
}

} // namespace vt
} // namespace phx_vcn
