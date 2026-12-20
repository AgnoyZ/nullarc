//
//  phx_vt_routing.h — bounded, offline model of VideoToolbox decoder registration and session
//  routing over the VCN 4.0.2 decode outputs (H.264 8-bit, HEVC Main/Main10, VP9 Profile 0/2,
//  AV1 Main 8/10-bit).
//
//  There is no VideoToolbox, CoreVideo or IOKit dependency here, and nothing in this file touches
//  hardware. It models the parts of a VT decoder plug-in that can be checked without macOS:
//
//    - a registration table keyed by codec/profile/bit-depth/dimensions, with deterministic
//      selection and fallback reasons, mirroring VTRegisterVideoDecoderWithInfo metadata;
//    - the NV12 / P010 CVPixelBuffer geometry that the existing VCN decoders already produce
//      (256-byte rows, planar chroma offset, coded-height alignment);
//    - a session state machine with seek/reconfigure semantics, sticky failure cleanup, and a
//      generation token that makes stale outputs impossible to deliver.
//
//  A real VT plug-in (VTDecoderXPCService) would implement Backend on top of the VCN transport;
//  tests implement it with a deterministic mock. See docs/VT-DECODE-ROUTING.md for what is and is
//  not proven.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace phx_vcn {
namespace vt {

class Backend;

// CMVideoCodecType values, spelled as four-character codes. Avc3 and Hev1 are the in-band
// parameter-set sample-entry variants of H.264 and HEVC (HLS / fragmented MP4).
enum class Codec : uint32_t {
    Avc1 = 0x61766331u,  // 'avc1'
    Avc3 = 0x61766333u,  // 'avc3'
    Hvc1 = 0x68766331u,  // 'hvc1'
    Hev1 = 0x68657631u,  // 'hev1'
    Vp9  = 0x76703039u,  // 'vp09'
    Av1  = 0x61763031u,  // 'av01'
};

// The profiles the VCN 4.0.2 stack currently parses and decodes. Unsupported is never registered;
// it exists so a fixture can ask for a profile that must fall back.
enum class Profile : uint32_t {
    AvcBaseline = 0,
    AvcMain = 1,
    AvcHigh = 2,
    HevcMain = 3,
    HevcMain10 = 4,
    Vp9Profile0 = 5,
    Vp9Profile2 = 6,
    Av1Main = 7,
    Unsupported = 8,
};

enum class PixelFormat : uint32_t {
    Nv12,  // kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ('420v')
    P010,  // kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ('x420')
};

uint32_t fourcc(Codec codec);
const char *codecName(Codec codec);
const char *profileName(Profile profile);
bool isH264Profile(Profile profile);
bool isHevcProfile(Profile profile);
bool isVp9Profile(Profile profile);
bool isAv1Profile(Profile profile);
const char *pixelFormatName(PixelFormat format);
// '420v' or 'x420'; 0 when the format has no CoreVideo equivalent.
uint32_t cvPixelFormatType(PixelFormat format);

constexpr uint32_t profileBit(Profile profile) {
    return 1u << static_cast<uint32_t>(profile);
}

// An offline stand-in for CMVideoFormatDescription plus the crop rectangle of the SPS.
struct FormatDescription {
    Codec codec = Codec::Avc1;
    Profile profile = Profile::AvcHigh;
    uint32_t codedWidth = 0;
    uint32_t codedHeight = 0;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;
    uint32_t cropLeft = 0;
    uint32_t cropTop = 0;
    uint8_t bitDepth = 8;
    uint8_t chromaFormat = 1;  // 1 = 4:2:0
    uint8_t nalLengthSize = 4; // AVCC/HVCC length prefix (1, 2 or 4 bytes)
    // avc3 / hev1 sample entries may carry SPS/PPS (or VPS/SPS/PPS) in-band in the elementary
    // stream instead of only in an out-of-band avcC / hvcC record; avc1 / hvc1 require out-of-band.
    bool inBandParameterSets = false;
    // Reference frames the stream can hold (H.264 max_num_ref_frames, HEVC
    // sps_max_dec_pic_buffering_minus1 + 1). 0 = not parsed; the real path then assumes one.
    uint32_t maxRefFrames = 0;
    bool fullRange = false;

    bool valid() const;
};

// Parses a VP9 'vpcC' v1 FullBox configuration atom into a FormatDescription.
// Accepts Profile 0 (8-bit 4:2:0) and Profile 2 (10-bit 4:2:0); fails closed on Profile 1/3,
// 12-bit, non-4:2:0 chroma subsampling, unsupported version, or truncated/out-of-bounds init data.
bool parseVpccConfig(const uint8_t *data, size_t size, uint32_t width, uint32_t height,
                     FormatDescription &out);

// Parses an AV1 'av1C' configuration record into a FormatDescription.
// Accepts Main Profile (0), 8-bit or 10-bit 4:2:0; fails closed on Profile 1/2, monochrome,
// 12-bit, non-4:2:0 chroma subsampling, bad marker/version, reserved chroma_sample_position,
// or nonzero reserved bits in byte 3.
bool parseAv1cConfig(const uint8_t *data, size_t size, uint32_t width, uint32_t height,
                     bool fullRange, FormatDescription &out);

// One registered decoder: the VTRating-like fields plus the factory the session calls.
struct DecoderRegistration {
    std::string implementationId;
    Codec codec = Codec::Avc1;
    uint32_t profileMask = 0;  // profileBit(...) for every profile this decoder accepts
    uint8_t maxBitDepth = 8;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    bool hardwareAccelerated = true;
    int32_t rating = 1000;
    PixelFormat outputFormat = PixelFormat::Nv12;
    std::function<std::unique_ptr<Backend>()> factory;
};

using BackendFactory = std::function<std::unique_ptr<Backend>()>;

struct RouteResult {
    bool selected = false;
    int index = -1;
    const char *reason = "";
};

// Registration order is preserved. Duplicate implementationId+codec is refused. Selection is:
// hardware first, then the higher rating, then the exact bit-depth, then the natural output format
// (NV12 below 10 bits, P010 at 10 bits), then the earlier registration. That makes fixtures stable.
class Registry {
public:
    int add(const DecoderRegistration &registration);
    RouteResult route(const FormatDescription &format) const;
    const DecoderRegistration *at(int index) const;
    size_t count() const { return entries_.size(); }
    void clear() { entries_.clear(); }

private:
    std::vector<DecoderRegistration> entries_;
};

// Adds the decoders the VCN 4.0.2 stack can back today (H.264 Baseline/Main/High for avc1 and
// avc3, HEVC Main / Main10 for hvc1 and hev1, VP9 Profile 0 8-bit, VP9 Profile 2 10-bit, AV1 Main
// 8-bit, AV1 Main 10-bit), all using `factory`. Returns false if any registration is refused.
bool addVcnDecoderSet(Registry &registry, const BackendFactory &factory);

// The linear layout the existing decoders allocate: width*bytes-per-sample rounded up to 256,
// coded height rounded up to 32 (8-bit) or 64 (10-bit HEVC / every VP9 / every AV1), chroma plane
// immediately after luma, total rounded up to 256. P010 is accepted for HEVC/VP9/AV1 at 10 bits.
struct PixelBufferPlan {
    PixelFormat format = PixelFormat::Nv12;
    uint32_t codedWidth = 0;
    uint32_t codedHeight = 0;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;
    uint32_t cropLeft = 0;
    uint32_t cropTop = 0;
    uint32_t lumaStride = 0;    // bytes; multiple of 256
    uint32_t chromaStride = 0;  // bytes; multiple of 256
    uint32_t alignedHeight = 0;
    uint32_t chromaOffset = 0;  // bytes from the start of the buffer
    uint64_t lumaSize = 0;
    uint64_t chromaSize = 0;
    uint64_t totalSize = 0;

    bool valid() const;
};

bool computePixelBufferPlan(const FormatDescription &format, PixelFormat pixelFormat,
                            PixelBufferPlan &planOut);
bool samePlan(const PixelBufferPlan &a, const PixelBufferPlan &b);

// Deterministic NV12 / P010 content for the display rectangle; padding is left zero. `seed` is the
// frame identity (the mock uses frameIndex + 1), so a stale frame is detectable from its bytes.
bool fillPixelBufferPattern(std::vector<uint8_t> &storage, const PixelBufferPlan &plan, uint32_t seed);

struct EncodedFrame {
    const uint8_t *data = nullptr;
    size_t size = 0;
    uint64_t pts = 0;
    bool keyframe = false;
    uint64_t generation = 0;  // stamped by Session; a frame from an older generation is refused
};

// A caller-owned destination for a decoded frame. When a backend can write the decoded planes
// directly into a locked CVPixelBuffer (or any other caller buffer), Session::decodeTo passes this
// sink instead of materialising the intermediate std::vector<uint8_t> in OutputFrame::storage.
struct OutputSink {
    uint8_t *luma = nullptr;
    size_t lumaStride = 0;  // bytes
    size_t lumaRows = 0;
    uint8_t *chroma = nullptr;
    size_t chromaStride = 0;  // bytes
    size_t chromaRows = 0;
    // Optional IOSurface / CoreVideo metadata populated by callers (e.g. libphxvcnvt) so the
    // backend can validate zero-copy eligibility (pixel format, backing size, linearity, coherency)
    // and fail closed to the proven copy path when any precondition is unmet.
    uint32_t pixelFormat = 0;        // CoreVideo OSType ('420v', '420f', 'x420', 0 = infer from plan)
    uint32_t planeCount = 2;         // must be 2 for NV12 / P010
    uint64_t backingSize = 0;        // IOSurfaceGetAllocSize() when known; 0 = unknown
    bool isIOSurfaceBacked = false;  // true when backed by a real IOSurface
    bool isLinear = true;            // false for compressed / tiled surfaces (fail closed)
    bool cpuCoherent = true;         // false if CPU cache coherency is unavailable (fail closed)

    bool valid() const {
        return luma && lumaStride > 0 && lumaRows > 0 && chroma && chromaStride > 0 && chromaRows > 0;
    }
};

struct OutputFrame {
    uint64_t generation = 0;
    uint64_t pts = 0;
    uint32_t frameIndex = 0;
    bool keyframe = false;
    PixelBufferPlan plan{};
    std::vector<uint8_t> storage;
    // True when decodeTo filled the caller's OutputSink directly and storage was intentionally
    // left empty (no redundant full-frame allocation or copy).
    bool direct = false;
    // True when the frame took the VCN zero-copy / direct-to-IOSurface readback path (no CPU
    // shadow-buffer copy and no row-by-row copy loop).
    bool zeroCopy = false;

    bool valid() const {
        return generation != 0 && plan.valid() &&
               (direct || storage.size() >= plan.totalSize);
    }
};

// Copy linear source planes (pitch may differ from the plan) into a caller-owned sink. Copies the
// full planned coded/padded frame, bounded by the source and sink row counts and byte widths. Crop
// is carried as clean-aperture metadata, so the cropped pixels are preserved at their offsets.
bool copyPlanesToOutputSink(const uint8_t *luma, uint32_t lumaStride, uint32_t lumaRows,
                            const uint8_t *chroma, uint32_t chromaStride, uint32_t chromaRows,
                            const PixelBufferPlan &plan, const OutputSink &sink);
// Same copy, sourcing from an already-materialised OutputFrame::storage plan layout.
bool copyStorageToOutputSink(const std::vector<uint8_t> &storage, const PixelBufferPlan &plan,
                             const OutputSink &sink);

// The real VT plug-in / VCN adapter surface. All calls are synchronous and bounded; `release` must
// tolerate being called after a failed configure and must be safe to call twice.
class Backend {
public:
    virtual ~Backend() = default;
    virtual int configure(const FormatDescription &format, const PixelBufferPlan &plan) = 0;
    virtual int decode(const EncodedFrame &frame, OutputFrame &output) = 0;
    // Direct-to-sink decode. The default implementation decodes into storage and copies once into
    // the sink; backends that can write straight into a locked destination override it.
    virtual int decodeTo(const EncodedFrame &frame, const OutputSink &sink, OutputFrame &output) {
        const int rc = decode(frame, output);
        if (rc != 0)
            return rc;
        if (!output.valid())
            return -EBADMSG;
        if (output.direct)
            return 0;
        if (!copyStorageToOutputSink(output.storage, output.plan, sink))
            return -EBADMSG;
        output.direct = true;
        output.storage.clear();
        output.storage.shrink_to_fit();
        return 0;
    }
    virtual int flush() = 0;
    virtual int release() = 0;
};

enum class SessionState : uint32_t { Empty, Ready, Faulted, Closed };

// One routed VT-like session. Not thread-safe; one decode at a time.
//
//   create(fmt)       routes the format and configures a backend
//   decode(...)       one frame; the output is queued for popFrame()
//   seek()            flushes the backend, bumps the generation, drops queued output
//   reconfigure(fmt)  routes a new format; on failure the session is cleaned and Faulted
//   popFrame(out)     never returns an output from an older generation
//   close()           releases the backend; idempotent
//
// Every failure other than an empty queue is sticky: the queue is dropped, the backend released,
// and the session stays Faulted until close(). This is the same policy as DecodeSession.
class Session {
public:
    Session(const Registry &registry, uint32_t maxQueuedFrames = 8);
    ~Session();

    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    int create(const FormatDescription &format);
    int decode(const uint8_t *data, size_t size, uint64_t pts, bool keyframe);
    int decodeAtGeneration(uint64_t generation, const uint8_t *data, size_t size, uint64_t pts,
                           bool keyframe);
    // Direct-to-sink variants: the backend writes the decoded frame into `sink` and the queued
    // OutputFrame carries no intermediate storage. On branches whose backend lacks a direct
    // implementation, the default Backend::decodeTo copies once from storage.
    int decodeTo(const uint8_t *data, size_t size, uint64_t pts, bool keyframe,
                 const OutputSink &sink);
    int decodeToAtGeneration(uint64_t generation, const uint8_t *data, size_t size, uint64_t pts,
                             bool keyframe, const OutputSink &sink);
    int seek();
    int reconfigure(const FormatDescription &format);
    bool popFrame(OutputFrame &out);
    int close();

    SessionState state() const { return state_; }
    bool isOpen() const { return state_ == SessionState::Ready; }
    int fault() const { return fault_; }
    uint64_t generation() const { return generation_; }
    int registrationIndex() const { return registrationIndex_; }
    const DecoderRegistration *registration() const;
    const FormatDescription &format() const { return format_; }
    const PixelBufferPlan &plan() const { return plan_; }
    const char *lastRouteReason() const { return lastRouteReason_; }
    uint32_t deliveredFrames() const { return deliveredFrames_; }
    uint32_t droppedStaleFrames() const { return droppedStaleFrames_; }
    uint32_t droppedOnSeekFrames() const { return droppedOnSeekFrames_; }
    uint32_t queuedFrames() const { return static_cast<uint32_t>(queue_.size()); }
    uint32_t seekCount() const { return seekCount_; }

private:
    int routeAndStart(const FormatDescription &format);
    int decodeInternal(uint64_t generation, const uint8_t *data, size_t size, uint64_t pts,
                       bool keyframe, const OutputSink *sink);
    int fail(int err);
    void discardQueued();
    void shutDown(bool releaseBackend);
    void reset();

    const Registry &registry_;
    uint32_t maxQueuedFrames_;
    SessionState state_ = SessionState::Empty;
    int fault_ = 0;
    uint64_t generation_ = 0;
    int registrationIndex_ = -1;
    FormatDescription format_{};
    PixelBufferPlan plan_{};
    const char *lastRouteReason_ = "";
    std::unique_ptr<Backend> backend_;
    std::deque<OutputFrame> queue_;
    uint32_t submittedFrames_ = 0;
    uint32_t deliveredFrames_ = 0;
    uint32_t droppedStaleFrames_ = 0;
    uint32_t droppedOnSeekFrames_ = 0;
    uint32_t seekCount_ = 0;
};

} // namespace vt
} // namespace phx_vcn