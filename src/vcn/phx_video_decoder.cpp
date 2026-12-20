//
//  phx_video_decoder.cpp — unified H.264 / HEVC / VP9 / AV1 video decoder facade.
//
#include "phx_video_decoder.h"

#include <errno.h>
#include <utility>

namespace phx_vcn {

VideoDecoder::VideoDecoder(Transport &transport, const Config &cfg, FrameCallback onFrame)
    : cfg_(cfg), onFrame_(std::move(onFrame)) {
    if (cfg_.codec == Codec::H264) {
        H264Decoder::Config c{};
        c.streamHandle = cfg_.streamHandle;
        c.waitTimeoutMs = cfg_.waitTimeoutMs;
        c.dpbAlignment = cfg_.dpbAlignment != 0u ? cfg_.dpbAlignment : 32u;
        c.maxReorderFrames = cfg_.maxReorderFrames;
        c.lowLatency = cfg_.lowLatency;
        H264Decoder::FrameCallback cb{};
        if (onFrame_) {
            cb = [this](const DecodedFrame &f) {
                VideoFrame vf{};
                vf.frame = f;
                vf.codec = Codec::H264;
                vf.format = PixelFormat::Nv12;
                onFrame_(vf);
            };
        }
        h264_ = std::make_unique<H264Decoder>(transport, c, std::move(cb));
    } else if (cfg_.codec == Codec::Hevc) {
        HevcDecoder::Config c{};
        c.streamHandle = cfg_.streamHandle;
        c.waitTimeoutMs = cfg_.waitTimeoutMs;
        c.dpbAlignment = cfg_.dpbAlignment;
        c.maxReorderFrames = cfg_.maxReorderFrames;
        c.preferP010For10Bit = cfg_.preferP010For10Bit;
        c.lowLatency = cfg_.lowLatency;
        HevcDecoder::FrameCallback cb{};
        if (onFrame_) {
            cb = [this](const DecodedFrame &f) {
                VideoFrame vf{};
                vf.frame = f;
                vf.codec = Codec::Hevc;
                vf.format = (hevc_ && hevc_->outputFormat() == HevcOutputFormat::P010)
                                ? PixelFormat::P010
                                : PixelFormat::Nv12;
                onFrame_(vf);
            };
        }
        hevc_ = std::make_unique<HevcDecoder>(transport, c, std::move(cb));
    } else if (cfg_.codec == Codec::Vp9) {
        Vp9Decoder::Config c{};
        c.streamHandle = cfg_.streamHandle;
        c.waitTimeoutMs = cfg_.waitTimeoutMs;
        c.dpbAlignment = cfg_.dpbAlignment;
        c.preferP010For10Bit = cfg_.preferP010For10Bit;
        c.lowLatency = cfg_.lowLatency;
        Vp9Decoder::FrameCallback cb{};
        if (onFrame_) {
            cb = [this](const DecodedFrame &f) {
                VideoFrame vf{};
                vf.frame = f;
                vf.codec = Codec::Vp9;
                vf.format = (vp9_ && vp9_->outputFormat() == Vp9OutputFormat::P010)
                                ? PixelFormat::P010
                                : PixelFormat::Nv12;
                onFrame_(vf);
            };
        }
        vp9_ = std::make_unique<Vp9Decoder>(transport, c, std::move(cb));
    } else if (cfg_.codec == Codec::Av1) {
        Av1Decoder::Config c{};
        c.streamHandle = cfg_.streamHandle;
        c.waitTimeoutMs = cfg_.waitTimeoutMs;
        c.dpbAlignment = cfg_.dpbAlignment;
        c.preferP010For10Bit = cfg_.preferP010For10Bit;
        c.lowLatency = cfg_.lowLatency;
        c.expectedWidth = cfg_.expectedWidth;
        c.expectedHeight = cfg_.expectedHeight;
        c.expectedBitDepth = cfg_.expectedBitDepth;
        Av1Decoder::FrameCallback cb{};
        if (onFrame_) {
            cb = [this](const DecodedFrame &f) {
                VideoFrame vf{};
                vf.frame = f;
                vf.codec = Codec::Av1;
                vf.format = (av1_ && av1_->outputFormat() == Av1OutputFormat::P010)
                                ? PixelFormat::P010
                                : PixelFormat::Nv12;
                onFrame_(vf);
            };
        }
        av1_ = std::make_unique<Av1Decoder>(transport, c, std::move(cb));
    }
}

VideoDecoder::~VideoDecoder() = default;

void VideoDecoder::queuePts(int64_t pts) {
    if (h264_)
        h264_->queuePts(pts);
    else if (hevc_)
        hevc_->queuePts(pts);
    else if (vp9_)
        vp9_->queuePts(pts);
    else if (av1_)
        av1_->queuePts(pts);
}

size_t VideoDecoder::pendingPts() const {
    if (h264_)
        return h264_->pendingPts();
    if (hevc_)
        return hevc_->pendingPts();
    if (vp9_)
        return vp9_->pendingPts();
    if (av1_)
        return av1_->pendingPts();
    return 0;
}

int VideoDecoder::feedNal(const uint8_t *nal, size_t size) {
    if (h264_)
        return h264_->feedNal(nal, size);
    if (hevc_)
        return hevc_->feedNal(nal, size);
    return -EINVAL;
}

int VideoDecoder::feedFrame(const uint8_t *data, size_t size) {
    if (vp9_)
        return vp9_->feedFrame(data, size);
    if (av1_)
        return av1_->feedFrame(data, size);
    return -EINVAL;
}

int VideoDecoder::feedAnnexB(const uint8_t *data, size_t size) {
    if (h264_)
        return h264_->feedAnnexB(data, size);
    if (hevc_)
        return hevc_->feedAnnexB(data, size);
    return -EINVAL;
}

int VideoDecoder::feedLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize) {
    if (h264_)
        return h264_->feedLengthPrefixed(data, size, lengthSize);
    if (hevc_)
        return hevc_->feedLengthPrefixed(data, size, lengthSize);
    return -EINVAL;
}

int VideoDecoder::flush() {
    if (h264_)
        return h264_->flush();
    if (hevc_)
        return hevc_->flush();
    if (vp9_)
        return vp9_->flush();
    if (av1_)
        return av1_->flush();
    return -EINVAL;
}

int VideoDecoder::close() {
    if (h264_)
        return h264_->close();
    if (hevc_)
        return hevc_->close();
    if (vp9_)
        return vp9_->close();
    if (av1_)
        return av1_->close();
    return 0;
}

bool VideoDecoder::popFrame(VideoFrame &out) {
    DecodedFrame raw{};
    if (h264_) {
        if (!h264_->popFrame(raw))
            return false;
        out.frame = raw;
        out.codec = Codec::H264;
        out.format = PixelFormat::Nv12;
        return true;
    }
    if (hevc_) {
        if (!hevc_->popFrame(raw))
            return false;
        out.frame = raw;
        out.codec = Codec::Hevc;
        out.format = (hevc_->outputFormat() == HevcOutputFormat::P010)
                         ? PixelFormat::P010
                         : PixelFormat::Nv12;
        return true;
    }
    if (vp9_) {
        if (!vp9_->popFrame(raw))
            return false;
        out.frame = raw;
        out.codec = Codec::Vp9;
        out.format = (vp9_->outputFormat() == Vp9OutputFormat::P010)
                         ? PixelFormat::P010
                         : PixelFormat::Nv12;
        return true;
    }
    if (av1_) {
        if (!av1_->popFrame(raw))
            return false;
        out.frame = raw;
        out.codec = Codec::Av1;
        out.format = (av1_->outputFormat() == Av1OutputFormat::P010)
                         ? PixelFormat::P010
                         : PixelFormat::Nv12;
        return true;
    }
    return false;
}

bool VideoDecoder::releaseFrame(uint8_t slotIndex) {
    if (h264_)
        return h264_->releaseFrame(slotIndex);
    if (hevc_)
        return hevc_->releaseFrame(slotIndex);
    if (vp9_)
        return vp9_->releaseFrame(slotIndex);
    if (av1_)
        return av1_->releaseFrame(slotIndex);
    return false;
}

PixelFormat VideoDecoder::pixelFormat() const {
    if (hevc_ && hevc_->outputFormat() == HevcOutputFormat::P010)
        return PixelFormat::P010;
    if (vp9_ && vp9_->outputFormat() == Vp9OutputFormat::P010)
        return PixelFormat::P010;
    if (av1_ && av1_->outputFormat() == Av1OutputFormat::P010)
        return PixelFormat::P010;
    return PixelFormat::Nv12;
}

bool VideoDecoder::isOpen() const {
    if (h264_)
        return h264_->isOpen();
    if (hevc_)
        return hevc_->isOpen();
    if (vp9_)
        return vp9_->isOpen();
    if (av1_)
        return av1_->isOpen();
    return false;
}

bool VideoDecoder::isFaulted() const {
    if (h264_)
        return h264_->isFaulted();
    if (hevc_)
        return hevc_->isFaulted();
    if (vp9_)
        return vp9_->isFaulted();
    if (av1_)
        return av1_->isFaulted();
    return false;
}

int VideoDecoder::fault() const {
    if (h264_)
        return h264_->fault();
    if (hevc_)
        return hevc_->fault();
    if (vp9_)
        return vp9_->fault();
    if (av1_)
        return av1_->fault();
    return -EINVAL;
}

uint32_t VideoDecoder::picturesDecoded() const {
    if (h264_)
        return h264_->picturesDecoded();
    if (hevc_)
        return hevc_->picturesDecoded();
    if (vp9_)
        return vp9_->picturesDecoded();
    if (av1_)
        return av1_->picturesDecoded();
    return 0u;
}

uint32_t VideoDecoder::framesOutput() const {
    if (h264_)
        return h264_->framesOutput();
    if (hevc_)
        return hevc_->framesOutput();
    if (vp9_)
        return vp9_->framesOutput();
    if (av1_)
        return av1_->framesOutput();
    return 0u;
}

size_t VideoDecoder::queuedFrameCount() const {
    if (h264_)
        return h264_->queuedFrameCount();
    if (hevc_)
        return hevc_->queuedFrameCount();
    if (vp9_)
        return vp9_->queuedFrameCount();
    if (av1_)
        return av1_->queuedFrameCount();
    return 0u;
}

const SessionParams &VideoDecoder::sessionParams() const {
    if (h264_)
        return h264_->sessionParams();
    if (hevc_)
        return hevc_->sessionParams();
    if (vp9_)
        return vp9_->sessionParams();
    return av1_->sessionParams();
}

} // namespace phx_vcn
