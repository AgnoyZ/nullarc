//
//  phx_vcn_vt_backend.h — CoreVideo-backed implementation of phx_vcn::vt::Backend.
//
//  Two modes:
//    - mock (M1/M1.5): decodes through the high-level VcnTransport seam and fills a deterministic
//      pattern, so the VT plug-in, routing and CVPixelBuffer paths are testable with no device;
//    - real (M2): a RealTransportOpener builds a phx_vcn::Transport (PhxBringupVcnTransport), an
//      H264Decoder / HevcDecoder decodes the real AVCC/HVCC access units, and the decoded NV12 /
//      P010 planes are copied into the CVPixelBuffer.
//
//  Output formats:
//    NV12 -> kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange  ('420v')
//    P010 -> kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ('x420')
//  Rows are allocated 256-byte aligned; the SPS crop rectangle is published as the clean aperture.
//
//  macOS-only (CoreVideo). The routing model itself stays platform-neutral.
//
#pragma once

#if defined(__APPLE__)

#include <CoreVideo/CoreVideo.h>
#include <stdint.h>

#include <memory>

#include "phx_vcn_transport.h"
#include "phx_vcn_zerocopy.h"
#include "phx_vt_routing.h"

namespace phx_vcn {
class Transport;
class VideoDecoder;
struct UserClientConfig;

namespace vt {

// Injectable real-mode transport factory. Production opens the kernel user client; tests return a
// fake-kernel transport so the whole decode path runs in-process.
class RealTransportOpener {
public:
    virtual ~RealTransportOpener() = default;
    // Returns an open transport with one VCN context for this geometry, or null. Ownership passes
    // to the backend, which closes it on release().
    virtual std::unique_ptr<phx_vcn::Transport> open(const phx_vcn::UserClientConfig &config) = 0;
    // The live coherent all-MC arena budget in bytes (PhxBringup's "phx-vcn-arena-pool-bytes"), or
    // 0 when unknown. The backend clamps the planner to it; 0 means PHXN_VCN_MAX_MC_ARENA. Tests
    // return their fake kernel's budget here instead of touching the real IORegistry.
    virtual uint64_t coherentPoolBytes() { return 0; }
    // True when the kernel advertises dynamic per-BO VCN GPUVM (HELLO/INFO PHXN_*_VCN_GPUVMB) and
    // user-space did not opt out (NVMTL_VCN_GPUVM=0). Decode then plans against the dynamic quotas
    // instead of the 128 MiB coherent arena; false keeps the existing coherent behavior exactly.
    virtual bool gpuVmBoAvailable() { return false; }
    // The live dynamic VCN GPUVM pool budget ("phx-vcn-gpuvm-pool-bytes"), or 0 when unknown (
    // the planner then bounds by the dynamic context/connection quotas).
    virtual uint64_t gpuVmPoolBytes() { return 0; }
};

class CvPixelBufferBackend final : public Backend {
public:
    // Mock mode: deterministic pattern over the high-level transport.
    explicit CvPixelBufferBackend(VcnTransport &transport, uint32_t waitTimeoutMs = 2000);
    // Real mode: real H.264 / HEVC decode over a low-level phx_vcn::Transport.
    explicit CvPixelBufferBackend(RealTransportOpener &opener, uint32_t waitTimeoutMs = 2000);
    ~CvPixelBufferBackend() override;

    CvPixelBufferBackend(const CvPixelBufferBackend &) = delete;
    CvPixelBufferBackend &operator=(const CvPixelBufferBackend &) = delete;

    int configure(const FormatDescription &format, const PixelBufferPlan &plan) override;
    int decode(const EncodedFrame &frame, OutputFrame &output) override;
    int decodeTo(const EncodedFrame &frame, const OutputSink &sink, OutputFrame &output) override;
    int flush() override;
    int release() override;

    // Borrowed; valid until configure()/release(). null before the first configure.
    CVPixelBufferRef pixelBuffer() const { return pixelBuffer_; }
    const VcnStats &stats() const { return stats_; }
    const VcnContextInfo &context() const { return context_; }
    uint32_t decodedFrames() const { return frameIndex_; }
    bool isRealMode() const { return realMode_; }
    int fault() const { return fault_; }
    // Diagnostics for the zero-redundant-copy contract: the real decoder path allocates an
    // intermediate OutputFrame::storage buffer only when decoding through decode(), never when
    // writing straight into a caller's locked OutputSink via decodeTo().
    uint64_t intermediateFrameAllocations() const { return intermediateFrameAllocations_; }
    uint64_t intermediateFrameBytes() const { return intermediateFrameBytes_; }
    // Zero-copy direct-to-IOSurface telemetry (hits & categorized fallback counts).
    const ZeroCopyStats &zeroCopyStats() const { return zeroCopyStats_; }
    ZeroCopyFallbackReason lastZeroCopyFallback() const { return lastZeroCopyFallback_; }

private:
    int configureMock(const FormatDescription &format, const PixelBufferPlan &plan);
    int configureReal(const FormatDescription &format, const PixelBufferPlan &plan);
    int decodeMock(const EncodedFrame &frame, OutputFrame &output);
    int decodeReal(const EncodedFrame &frame, OutputFrame &output);
    int decodeRealToSink(const EncodedFrame &frame, const OutputSink &sink, OutputFrame &output);
    int decodeRealInternal(const EncodedFrame &frame, OutputFrame *output,
                           const OutputSink *sink);

    VcnTransport *mockTransport_ = nullptr;  // mock mode (borrowed)
    RealTransportOpener *opener_ = nullptr;  // real mode (borrowed)
    std::unique_ptr<phx_vcn::Transport> realTransport_;
    std::unique_ptr<phx_vcn::VideoDecoder> videoDecoder_;
    bool realMode_ = false;
    uint32_t waitTimeoutMs_;
    bool configured_ = false;
    int fault_ = 0;
    FormatDescription format_{};
    PixelBufferPlan plan_{};
    VcnContextInfo context_{};
    CVPixelBufferRef pixelBuffer_ = nullptr;
    VcnStats stats_{};
    uint32_t frameIndex_ = 0;
    uint64_t intermediateFrameAllocations_ = 0;
    uint64_t intermediateFrameBytes_ = 0;
    ZeroCopyStats zeroCopyStats_{};
    ZeroCopyFallbackReason lastZeroCopyFallback_ = ZeroCopyFallbackReason::None;
};

} // namespace vt
} // namespace phx_vcn

#endif // __APPLE__
