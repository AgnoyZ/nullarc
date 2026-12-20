//
//  test_phx_vcn_vt_real_pipeline.mm — end-to-end real-mode pipeline, offline.
//
//  Real macOS VideoToolbox -> libphxvcnvt decoder object -> phx_vcn::vt::Session ->
//  CvPixelBufferBackend (real) -> H264Decoder -> PhxBringupVcnTransport -> fake kernel.
//
//  The fake kernel speaks the wire selectors (VCN_CTX, BOCREATE, GEMVA, VCN_SUBMIT, VCN_WAIT, the
//  selector-126 arena I/O and the selector-127 bulk BO<->arena copy) and paints a known byte into
//  every live surface on submit, standing in for the GPU's decoded output.
//  The test asserts VideoToolbox selected the hardware decoder, delivered NV12 pixels of exactly
//  that value, and carried the sample's PTS through decode-order reordering.
//
//  Built source-linked (not via dlopen) so it can call the non-exported
//  PhxVcnVtSetTestRealOpener; the decoder object and registration code are the real ones.
//
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

#include "nmplugin/phxvcnvt.h"
#include "phx_vcn_fake_kernel.h"
#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_userclient_transport.h"
#include "vcn/phx_vcn_vt_backend.h"
#include "fixtures/av1/av1_keyframes_1080p.inc"

using namespace phx_vcn;
using namespace phx_vcn_fake;
namespace vt = phx_vcn::vt;

namespace {

constexpr uint8_t kPaint = 0x5A;

// ---- minimal H.264 bitstream writer (synthetic High-profile stream) ----
struct BitWriter {
    std::vector<uint8_t> bytes;
    uint8_t cur = 0;
    uint32_t bits = 0;

    void bit(uint32_t v) {
        cur = static_cast<uint8_t>((cur << 1) | (v & 1u));
        if (++bits == 8) {
            bytes.push_back(cur);
            cur = 0;
            bits = 0;
        }
    }
    void u(uint32_t v, uint32_t n) {
        for (uint32_t i = n; i-- > 0;)
            bit((v >> i) & 1u);
    }
    void ue(uint32_t v) {
        const uint32_t code = v + 1;
        uint32_t len = 0;
        for (uint32_t tmp = code; tmp > 1; tmp >>= 1)
            len++;
        for (uint32_t i = 0; i < len; i++)
            bit(0);
        u(code, len + 1);
    }
    void se(int32_t v) {
        const uint32_t mapped = v <= 0 ? static_cast<uint32_t>(-2 * v) : static_cast<uint32_t>(2 * v - 1);
        ue(mapped);
    }
    void trailingBits() {
        bit(1);
        while (bits != 0)
            bit(0);
    }
    void byteAlign() {
        while (bits != 0)
            bit(0);
    }
    std::vector<uint8_t> ebsp() const {
        std::vector<uint8_t> out;
        uint32_t zeros = 0;
        for (uint8_t b : bytes) {
            if (zeros == 2 && b <= 3) {
                out.push_back(0x03);
                zeros = 0;
            }
            out.push_back(b);
            zeros = (b == 0) ? (zeros + 1) : 0;
        }
        return out;
    }
};

std::vector<uint8_t> makeNal(uint8_t refIdc, uint8_t type, const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> out;
    out.reserve(1 + payload.size());
    out.push_back(static_cast<uint8_t>(((refIdc & 3u) << 5) | (type & 0x1fu)));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> makeSpsNal(uint32_t widthMbs, uint32_t heightMbs, uint32_t maxNumRef) {
    BitWriter w;
    w.u(100, 8);  // High
    w.u(0, 8);
    w.u(41, 8);
    w.ue(0);
    w.ue(1);
    w.ue(0);
    w.ue(0);
    w.bit(0);
    w.bit(0);
    w.ue(2);  // log2_max_frame_num_minus4 -> 6 bits
    w.ue(0);
    w.ue(4);  // log2_max_pic_order_cnt_lsb_minus4 -> 8 bits
    w.ue(maxNumRef);
    w.bit(0);
    w.ue(widthMbs - 1);
    w.ue(heightMbs - 1);
    w.bit(1);  // frame_mbs_only_flag
    w.bit(1);  // direct_8x8_inference_flag
    w.bit(0);  // no cropping
    w.bit(0);  // no VUI
    w.trailingBits();
    return makeNal(3, 7, w.ebsp());
}

std::vector<uint8_t> makePpsNal() {
    BitWriter w;
    w.ue(0);
    w.ue(0);
    w.bit(1);  // CABAC
    w.bit(0);
    w.ue(0);
    w.ue(1);
    w.ue(0);
    w.bit(0);
    w.u(0, 2);
    w.se(0);
    w.se(0);
    w.se(0);
    w.bit(1);
    w.bit(0);
    w.bit(0);
    w.trailingBits();
    return makeNal(3, 8, w.ebsp());
}

std::vector<uint8_t> makeIdrSlice(uint8_t payloadTag) {
    BitWriter w;
    w.ue(0);          // first_mb_in_slice
    w.ue(2);          // slice_type = I
    w.ue(0);          // pps_id
    w.u(0, 6);        // frame_num
    w.ue(0);          // idr_pic_id
    w.u(0, 8);        // pic_order_cnt_lsb
    w.bit(0);         // no_output_of_prior_pics_flag
    w.bit(0);         // long_term_reference_flag
    w.u(payloadTag, 8);
    w.trailingBits();
    return makeNal(3, 5, w.ebsp());
}

// A reference P slice: the first P after the second IDR (Stage 8D's PTS 9) is exactly this shape.
std::vector<uint8_t> makePSlice(uint32_t frameNum, uint32_t pocLsb, uint8_t payloadTag) {
    BitWriter w;
    w.ue(0);          // first_mb_in_slice
    w.ue(0);          // slice_type = P
    w.ue(0);          // pps_id
    w.u(frameNum, 6); // frame_num
    w.u(pocLsb, 8);   // pic_order_cnt_lsb
    w.bit(0);         // num_ref_idx_active_override_flag
    w.bit(0);         // ref_pic_list_modification_flag_l0
    w.bit(0);         // adaptive_ref_pic_marking_mode_flag (sliding window)
    w.u(payloadTag, 8);
    w.trailingBits();
    return makeNal(2, 1, w.ebsp());
}

void appendAvcc4(std::vector<uint8_t> &stream, const std::vector<uint8_t> &nal) {
    const uint32_t len = static_cast<uint32_t>(nal.size());
    stream.push_back(static_cast<uint8_t>(len >> 24));
    stream.push_back(static_cast<uint8_t>(len >> 16));
    stream.push_back(static_cast<uint8_t>(len >> 8));
    stream.push_back(static_cast<uint8_t>(len));
    stream.insert(stream.end(), nal.begin(), nal.end());
}

// ---- minimal HEVC bitstream writer (synthetic Main / Main10 stream) ----
// Mirrors tests/test_phx_hevc_pipeline.cpp so the VCN HEVC parser accepts the parameter sets.

std::vector<uint8_t> makeHevcNal(uint8_t type, const BitWriter &w, uint8_t temporalIdPlus1 = 1) {
    std::vector<uint8_t> out;
    out.push_back(static_cast<uint8_t>((type & 0x3fu) << 1));
    out.push_back(static_cast<uint8_t>(temporalIdPlus1 & 0x07u));
    const std::vector<uint8_t> rbsp = w.ebsp();
    out.insert(out.end(), rbsp.begin(), rbsp.end());
    return out;
}

void writeHevcProfileTierLevel(BitWriter &w, uint8_t profileIdc, uint8_t levelIdc) {
    w.u(0, 2);
    w.bit(0);
    w.u(profileIdc, 5);
    w.u(0x60000000u, 32);
    w.u(0, 32);
    w.u(0, 16);
    w.u(levelIdc, 8);
}

std::vector<uint8_t> makeHevcVps(bool tenBit) {
    BitWriter w;
    w.u(0, 4);
    w.u(3, 2);
    w.u(0, 6);
    w.u(0, 3);
    w.bit(1);
    w.u(0xffffu, 16);
    writeHevcProfileTierLevel(w, tenBit ? 2u : 1u, 120);
    w.bit(0);
    w.ue(4);
    w.ue(2);
    w.ue(0);
    w.u(0, 6);
    w.ue(0);
    w.bit(0);
    w.bit(0);
    w.trailingBits();
    return makeHevcNal(32, w);
}

std::vector<uint8_t> makeHevcSps(uint32_t width, uint32_t height, bool tenBit,
                                 uint32_t maxDpbMinus1 = 4u) {
    BitWriter w;
    w.u(0, 4);
    w.u(0, 3);
    w.bit(1);
    writeHevcProfileTierLevel(w, tenBit ? 2u : 1u, 120);
    w.ue(0);  // sps_id
    w.ue(1);  // 4:2:0
    w.ue(width);
    w.ue(height);
    w.bit(0);  // conformance window off
    w.ue(tenBit ? 2u : 0u);  // bit_depth_luma_minus8
    w.ue(tenBit ? 2u : 0u);  // bit_depth_chroma_minus8
    w.ue(4);                 // log2_max_poc_lsb_minus4
    w.bit(0);                // no sub-layer ordering info
    w.ue(maxDpbMinus1);      // max_dec_pic_buffering_minus1
    w.ue(maxDpbMinus1 > 1u ? 2u : 0u);   // max_num_reorder_pics
    w.ue(0);
    w.ue(0);
    w.ue(3);  // min CB 8, CTB 64
    w.ue(0);
    w.ue(3);  // min TB 4, max TB 32
    w.ue(2);
    w.ue(2);
    w.bit(1);
    w.bit(0);  // scaling_list_enabled=1, data not present
    w.bit(1);
    w.bit(1);
    w.bit(0);
    w.ue(0);  // 0 short-term RPS (IDR only)
    w.bit(0); // long_term_ref_pics_present_flag
    w.bit(1);
    w.bit(1);
    w.bit(0);
    w.bit(0);
    w.trailingBits();
    return makeHevcNal(33, w);
}

std::vector<uint8_t> makeHevcPps() {
    BitWriter w;
    w.ue(0);
    w.ue(0);
    w.bit(1);
    w.bit(0);
    w.u(0, 3);
    w.bit(1);
    w.bit(0);
    w.ue(2);
    w.ue(1);
    w.se(-2);
    w.bit(0);
    w.bit(1);
    w.bit(1);
    w.ue(1);
    w.se(-1);
    w.se(1);
    w.bit(0);
    w.bit(0);
    w.bit(0);
    w.bit(0);
    w.bit(0);
    w.bit(0);  // tiles off, WPP off
    w.bit(1);
    w.bit(1);
    w.bit(0);
    w.bit(0);
    w.se(0);
    w.se(0);
    w.bit(0);
    w.bit(0);
    w.ue(0);
    w.bit(0);
    w.bit(0);
    w.trailingBits();
    return makeHevcNal(34, w);
}

std::vector<uint8_t> makeHevcIdrSlice() {
    BitWriter w;
    w.bit(1);  // first_slice_segment_in_pic_flag
    w.bit(0);  // no_output_of_prior_pics_flag
    w.ue(0);   // pps_id
    w.ue(2);   // slice_type = I
    w.trailingBits();
    return makeHevcNal(19, w);  // IDR_W_RADL
}

// ---- fake kernel opener ---------------------------------------------------------------------

class FakeKernelOpener final : public vt::RealTransportOpener {
public:
    explicit FakeKernelOpener(FakeKernel &kernel) : kernel_(kernel) {}

    std::unique_ptr<phx_vcn::Transport> open(const UserClientConfig &config) override {
        auto transport = std::make_unique<PhxBringupVcnTransport>(std::make_unique<FakeOps>(kernel_));
        if (!transport->open(config))
            return nullptr;
        return transport;
    }

    // Report the fake kernel's budget so the backend plans against the same pool the create will be
    // charged to. 0 keeps the production default (PHXN_VCN_MAX_MC_ARENA).
    uint64_t coherentPoolBytes() override { return kernel_.arenaPoolBytes; }
    // Stage 2 dynamic capability/pool: the backend plans dynamically only when the fake kernel
    // advertises PHXN_HELLO_F_VCN_GPUVMB / PHXN_INFO_VCN_GPUVMB (gpuVmAvailable).
    bool gpuVmBoAvailable() override { return kernel_.gpuVmAvailable; }
    uint64_t gpuVmPoolBytes() override { return kernel_.gpuVmPoolBytes; }

private:
    FakeKernel &kernel_;
};

// ---- VT output recorder ---------------------------------------------------------------------

struct FrameRecord {
    OSStatus status = 0;
    uint32_t pixelFormat = 0;
    size_t width = 0;
    size_t height = 0;
    uint64_t ptsMs = 0;
    std::vector<uint8_t> luma;
    std::vector<uint8_t> chroma;
    size_t lumaStride = 0;
};

struct Recorder {
    std::mutex lock;
    std::vector<FrameRecord> frames;
};

uint64_t cmTimeMilliseconds(CMTime t) {
    if (!CMTIME_IS_VALID(t) || t.timescale <= 0)
        return 0;
    return static_cast<uint64_t>(t.value * 1000 / t.timescale);
}

void outputCallback(void *refcon, void *, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image,
                    CMTime pts, CMTime) {
    auto *recorder = static_cast<Recorder *>(refcon);
    FrameRecord record;
    record.status = status;
    record.ptsMs = cmTimeMilliseconds(pts);
    if (image) {
        CVPixelBufferRef pixelBuffer = (CVPixelBufferRef)image;
        record.pixelFormat = CVPixelBufferGetPixelFormatType(pixelBuffer);
        record.width = CVPixelBufferGetWidth(pixelBuffer);
        record.height = CVPixelBufferGetHeight(pixelBuffer);
        CVPixelBufferLockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly);
        if (CVPixelBufferGetPlaneCount(pixelBuffer) >= 2) {
            record.lumaStride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 0);
            const size_t lumaRows = CVPixelBufferGetHeightOfPlane(pixelBuffer, 0);
            const uint8_t *luma =
                static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 0));
            if (luma && record.lumaStride)
                record.luma.assign(luma, luma + record.lumaStride * lumaRows);
            const size_t chromaStride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 1);
            const size_t chromaRows = CVPixelBufferGetHeightOfPlane(pixelBuffer, 1);
            const uint8_t *chroma =
                static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 1));
            if (chroma && chromaStride)
                record.chroma.assign(chroma, chroma + chromaStride * chromaRows);
        }
        CVPixelBufferUnlockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly);
    }
    std::lock_guard<std::mutex> guard(recorder->lock);
    recorder->frames.push_back(std::move(record));
}

CMFormatDescriptionRef makeFormat(const std::vector<uint8_t> &sps,
                                  const std::vector<uint8_t> &pps) {
    const uint8_t *params[2] = {sps.data(), pps.data()};
    const size_t sizes[2] = {sps.size(), pps.size()};
    CMFormatDescriptionRef fmt = nullptr;
    const OSStatus rc = CMVideoFormatDescriptionCreateFromH264ParameterSets(
        kCFAllocatorDefault, 2, params, sizes, 4, &fmt);
    assert(rc == noErr && fmt);
    return fmt;
}

// ---- VP9 / AV1 synthetic bitstreams and sample-description format builders ----

CMFormatDescriptionRef makeAtomFormat(FourCharCode codec, uint32_t width, uint32_t height,
                                      CFStringRef atomKey, const uint8_t *atomBytes,
                                      size_t atomSize) {
    CMFormatDescriptionRef fmt = nullptr;
    CFDataRef atom = CFDataCreate(kCFAllocatorDefault, atomBytes, static_cast<CFIndex>(atomSize));
    const void *atomKeys[] = {atomKey};
    const void *atomValues[] = {atom};
    CFDictionaryRef atoms = CFDictionaryCreate(kCFAllocatorDefault, atomKeys, atomValues, 1,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    const void *extKeys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
    const void *extValues[] = {atoms};
    CFDictionaryRef extensions = CFDictionaryCreate(kCFAllocatorDefault, extKeys, extValues, 1,
                                                    &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
    const OSStatus rc = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec,
                                                       static_cast<int32_t>(width),
                                                       static_cast<int32_t>(height), extensions,
                                                       &fmt);
    assert(rc == noErr && fmt);
    CFRelease(extensions);
    CFRelease(atoms);
    CFRelease(atom);
    return fmt;
}

CMFormatDescriptionRef makeVp9Format(uint8_t profile, uint8_t bitDepth, uint32_t width,
                                     uint32_t height) {
    // vpcC v1 FullBox: version/flags, profile, level, depth/chroma/range, colour, init size.
    const uint8_t vpcC[12] = {
        1, 0, 0, 0,
        profile, 41,
        static_cast<uint8_t>((bitDepth << 4) | (1u << 1)),
        1, 1, 1,
        0, 0,
    };
    return makeAtomFormat(0x76703039u, width, height, CFSTR("vpcC"), vpcC, sizeof(vpcC));
}

CMFormatDescriptionRef makeAv1Format(uint8_t bitDepth, uint32_t width, uint32_t height) {
    // av1C: marker=1/version=1, seq_profile=0/level=8, flags (high bitdepth when 10-bit),
    // subsampling X/Y = 1, reserved byte 3 = 0 (no initial_presentation_delay_present).
    const uint8_t flags = static_cast<uint8_t>((bitDepth == 10 ? 0x40u : 0u) | 0x0cu);
    const uint8_t av1C[4] = {0x81, 0x08, flags, 0x00};
    return makeAtomFormat(0x61763031u, width, height, CFSTR("av1C"), av1C, sizeof(av1C));
}

// Minimal VP9 key frame: uncompressed header, zero-length compressed header, 16 tile bytes.
std::vector<uint8_t> makeVp9KeySample(uint8_t profile, uint8_t bitDepth, uint32_t width,
                                      uint32_t height) {
    BitWriter w;
    w.u(2, 2);  // frame_marker
    w.bit(profile & 1u);
    w.bit((profile >> 1) & 1u);
    w.bit(0);  // show_existing_frame
    w.bit(0);  // frame_type = KEY
    w.bit(1);  // show_frame
    w.bit(0);  // error_resilient_mode
    w.u(0x498342u, 24);  // sync code
    if (profile >= 2)
        w.bit(bitDepth == 12 ? 1u : 0u);
    w.u(2, 3);  // color_space = BT.709
    w.bit(0);  // full_range
    w.u(width - 1u, 16);
    w.u(height - 1u, 16);
    w.bit(0);  // render size different
    w.bit(0);  // refresh_frame_context
    w.bit(0);  // frame_parallel_decoding_mode
    w.u(0, 2);  // frame_context_idx
    w.u(20, 6);  // loop filter level
    w.u(0, 3);  // sharpness
    w.bit(0);  // mode_ref_delta_enabled
    w.u(100, 8);  // base_q
    w.bit(0);  // y_dc delta
    w.bit(0);  // uv_dc delta
    w.bit(0);  // uv_ac delta
    w.bit(0);  // segmentation disabled
    // 320x240 has 5 sb columns; tile columns/rows need no increment bits.
    assert(((width + 63u) / 64u) <= 64u);
    w.bit(0);  // tile rows log2 = 0
    w.u(0, 16);  // compressed header size
    w.byteAlign();
    for (int i = 0; i < 16; i++)
        w.bytes.push_back(static_cast<uint8_t>(0xa0 + i));
    return w.bytes;
}

// Deterministic, spec-valid 1920x1080 AV1 Main 8/10-bit lossless key temporal units embedded
// from tests/fixtures/av1/av1_pattern_{8,10}_1080p.ivf frame 0 (sequence_header_obu trailing_bits
// and libaom lossless tile entropy included). Replaces the malformed hand-built sample whose
// missing sequence trailing bit / garbage tile payload wedged VCN 4.0.2 10-bit decode.
std::vector<uint8_t> makeAv1KeySample(bool highBitdepth, uint32_t width, uint32_t height) {
    if (width != 1920u || height != 1080u)
        return {};
    const uint8_t *data = highBitdepth ? kAv1Keyframe1080p10 : kAv1Keyframe1080p8;
    const size_t size = highBitdepth ? kAv1Keyframe1080p10Size : kAv1Keyframe1080p8Size;
    return std::vector<uint8_t>(data, data + size);
}

OSStatus decodeOne(VTDecompressionSessionRef session, CMFormatDescriptionRef fmt,
                   const uint8_t *data, size_t size, int64_t pts) {
    CMBlockBufferRef block = nullptr;
    OSStatus rc = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, size,
                                                     kCFAllocatorDefault, nullptr, 0, size, 0,
                                                     &block);
    if (rc != noErr || !block)
        return rc;
    rc = CMBlockBufferReplaceDataBytes(data, block, 0, size);
    if (rc != noErr) {
        CFRelease(block);
        return rc;
    }
    CMSampleTimingInfo timing = {CMTimeMake(1, 1000), CMTimeMake(pts, 1000), kCMTimeInvalid};
    CMSampleBufferRef sample = nullptr;
    rc = CMSampleBufferCreateReady(kCFAllocatorDefault, block, fmt, 1, 1, &timing, 1, &size,
                                   &sample);
    CFRelease(block);
    if (rc != noErr || !sample)
        return rc;
    VTDecodeInfoFlags infoFlags = 0;
    rc = VTDecompressionSessionDecodeFrame(session, sample, 0, nullptr, &infoFlags);
    CFRelease(sample);
    (void)VTDecompressionSessionWaitForAsynchronousFrames(session);
    return rc;
}

bool hasHardwareProperty(VTDecompressionSessionRef session) {
    CFBooleanRef value = nullptr;
    const OSStatus rc = VTSessionCopyProperty(
        session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
        kCFAllocatorDefault, &value);
    const bool hardware = rc == noErr && value == kCFBooleanTrue;
    if (value)
        CFRelease(value);
    return hardware;
}

void testRealPipeline() {
    FakeKernel kernel;
    kernel.paintOnSubmit = true;
    kernel.paintByte = kPaint;
    FakeKernelOpener opener(kernel);
    PhxVcnVtSetTestRealOpener(&opener);
    assert(PhxVcnVtDecoderAbiAvailable() == 1);

    const int registerStatus = NMXVT_Register(0);
    assert(registerStatus == 0);
    assert(PhxVcnVtIsRegistered() == 1);

    const std::vector<uint8_t> sps = makeSpsNal(20, 15, 2);  // 320x240
    const std::vector<uint8_t> pps = makePpsNal();
    CMFormatDescriptionRef fmt = makeFormat(sps, pps);

    NSDictionary *spec = @{
        (__bridge NSString *)
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    };
    Recorder recorder;
    VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
    VTDecompressionSessionRef session = nullptr;
    OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                               (__bridge CFDictionaryRef)spec,
                                               (__bridge CFDictionaryRef)attrs, &callback,
                                               &session);
    assert(rc == noErr && session);
    assert(hasHardwareProperty(session));

    std::vector<uint8_t> sample;
    appendAvcc4(sample, makeIdrSlice(0x99));
    const int64_t pts = 1234;
    rc = decodeOne(session, fmt, sample.data(), sample.size(), pts);
    assert(rc == noErr);

    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 1);
        const FrameRecord &frame = recorder.frames[0];
        assert(frame.status == noErr);
        assert(frame.pixelFormat == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        assert(frame.width == 320 && frame.height == 240);
        assert(frame.ptsMs == static_cast<uint64_t>(pts));
        assert(!frame.luma.empty() && !frame.chroma.empty());
        // The fake kernel painted every surface; the emitted buffer must carry exactly that value.
        for (size_t i = 0; i < frame.luma.size(); i++)
            assert(frame.luma[i] == kPaint);
        for (size_t i = 0; i < frame.chroma.size(); i++)
            assert(frame.chroma[i] == kPaint);
    }

    // Invalidating the session releases the decoder object, backend, decoder and transport.
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CFRelease(fmt);

    // The transport ran the coherent all-MC path: one arena context, the ONE selector-127 staging
    // Sys BO (no GPU VA mapping), the bulk BO<->arena copies, and every pointer inside the arena.
    const auto has = [&](uint32_t selector) {
        return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
               kernel.selectors.end();
    };
    assert(has(PHXN_SEL_VCN_CTX));
    assert(has(PHXN_SEL_VCN_ARENA_IO) || has(PHXN_SEL_VCN_BULK_IO));
    assert(has(PHXN_SEL_VCN_BULK_IO));
    assert(has(PHXN_SEL_BOCREATE));
    assert(!has(PHXN_SEL_GEMVA));
    assert(has(PHXN_SEL_VCN_SUBMIT));
    assert(has(PHXN_SEL_VCN_WAIT));
    assert(has(PHXN_SEL_VCN_CTX_RELEASE));
    for (uint32_t bytes : kernel.arenaIoChunks)
        assert(bytes <= PHXN_VCN_ARENA_IO_MAX);
    assert(!kernel.bulkIos.empty());
    for (const FakeKernel::BulkIo &bulk : kernel.bulkIos) {
        assert(bulk.bytes > 0 && bulk.bytes <= PHXN_VCN_BULK_IO_MAX);
        assert((bulk.arenaOffset & 3ull) == 0 && (bulk.boOffset & 3ull) == 0);
    }

    PhxVcnVtSetTestRealOpener(nullptr);
    freeKernel(kernel);
}

// Stage 9B: a two-GOP H.264 stream (IDR at PTS 0, seven P pictures, a second IDR at PTS 8 and seven
// more P pictures) through the REAL VTDecompressionSession and the real decoder, over the coherent
// arena + selector-127 bulk path. This is the Stage 8D shape: the second IDR and, crucially, the
// first P after it (PTS 9) used to wedge the box at ~PTS 9. Every frame must be delivered, in PTS
// order, carrying the fake kernel's paint value.
void testMultiGopH264Pipeline() {
    FakeKernel kernel;
    kernel.paintOnSubmit = true;
    kernel.paintByte = kPaint;
    FakeKernelOpener opener(kernel);
    PhxVcnVtSetTestRealOpener(&opener);
    assert(PhxVcnVtDecoderAbiAvailable() == 1);
    assert(NMXVT_Register(0) == 0);

    const std::vector<uint8_t> sps = makeSpsNal(20, 15, 2);  // 320x240, 2 refs
    const std::vector<uint8_t> pps = makePpsNal();
    CMFormatDescriptionRef fmt = makeFormat(sps, pps);

    NSDictionary *spec = @{
        (__bridge NSString *)
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    };
    Recorder recorder;
    VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
    VTDecompressionSessionRef session = nullptr;
    OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                               (__bridge CFDictionaryRef)spec,
                                               (__bridge CFDictionaryRef)attrs, &callback,
                                               &session);
    assert(rc == noErr && session);
    assert(hasHardwareProperty(session));

    constexpr int kFrames = 16;
    const int64_t kBasePts = 5000;
    for (int i = 0; i < kFrames; i++) {
        std::vector<uint8_t> sample;
        if (i == 0 || i == 8) {
            sample.clear();
            appendAvcc4(sample, makeIdrSlice(static_cast<uint8_t>(0x91 + i)));
        } else {
            // frame_num restarts at every IDR, POC counts up from it.
            const uint32_t gopFrame = static_cast<uint32_t>(i % 8);
            sample.clear();
            appendAvcc4(sample, makePSlice(gopFrame, 2u * gopFrame,
                                           static_cast<uint8_t>(0x11 + i)));
        }
        rc = decodeOne(session, fmt, sample.data(), sample.size(), kBasePts + i);
        assert(rc == noErr);
    }

    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == static_cast<size_t>(kFrames));
        // No B pictures, so output order is decode order: PTS 0..15 all arrive, once each.
        for (size_t i = 0; i < recorder.frames.size(); i++) {
            const FrameRecord &frame = recorder.frames[i];
            assert(frame.status == noErr);
            assert(frame.ptsMs == static_cast<uint64_t>(kBasePts + static_cast<int64_t>(i)));
            assert(frame.pixelFormat == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            assert(frame.width == 320 && frame.height == 240);
            assert(!frame.luma.empty() && !frame.chroma.empty());
            for (size_t j = 0; j < frame.luma.size(); j++)
                assert(frame.luma[j] == kPaint);
            for (size_t j = 0; j < frame.chroma.size(); j++)
                assert(frame.chroma[j] == kPaint);
        }
        // The second IDR (PTS 8) and the first P after it (PTS 9) are both present and successful.
        assert(recorder.frames[8].ptsMs == static_cast<uint64_t>(kBasePts + 8));
        assert(recorder.frames[9].ptsMs == static_cast<uint64_t>(kBasePts + 9));
    }

    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CFRelease(fmt);

    // 16 decode submissions + the session-create IB, all through the coherent bulk transport.
    const auto submitCalls = std::count(kernel.selectors.begin(), kernel.selectors.end(),
                                        PHXN_SEL_VCN_SUBMIT);
    assert(submitCalls >= kFrames + 1);
    assert(std::count(kernel.selectors.begin(), kernel.selectors.end(),
                      PHXN_SEL_VCN_BULK_IO) > 0);
    assert(kernel.bulkIos.size() >= static_cast<size_t>(kFrames));

    PhxVcnVtSetTestRealOpener(nullptr);
    freeKernel(kernel);
}

// HEVC Main ('420v') and Main10 ('x420') through the same real path: VTDecompressionSession ->
// libphxvcnvt -> HevcDecoder -> PhxBringupVcnTransport -> fake kernel.
void testHevcRealPipeline(bool tenBit) {
    const uint32_t pixelFormat = tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                        : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

    FakeKernel kernel;
    kernel.paintOnSubmit = true;
    kernel.paintByte = kPaint;
    FakeKernelOpener opener(kernel);
    PhxVcnVtSetTestRealOpener(&opener);
    assert(PhxVcnVtDecoderAbiAvailable() == 1);
    assert(NMXVT_Register(0) == 0);

    const std::vector<uint8_t> vps = makeHevcVps(tenBit);
    const std::vector<uint8_t> sps = makeHevcSps(320, 240, tenBit);
    const std::vector<uint8_t> pps = makeHevcPps();
    const uint8_t *params[3] = {vps.data(), sps.data(), pps.data()};
    const size_t sizes[3] = {vps.size(), sps.size(), pps.size()};
    CMFormatDescriptionRef fmt = nullptr;
    assert(CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, params, sizes,
                                                               4, nullptr, &fmt) == noErr &&
           fmt);

    NSDictionary *spec = @{
        (__bridge NSString *)
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(pixelFormat),
    };
    Recorder recorder;
    VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
    VTDecompressionSessionRef session = nullptr;
    OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                               (__bridge CFDictionaryRef)spec,
                                               (__bridge CFDictionaryRef)attrs, &callback,
                                               &session);
    assert(rc == noErr && session);
    assert(hasHardwareProperty(session));

    std::vector<uint8_t> sample;
    appendAvcc4(sample, makeHevcIdrSlice());
    const int64_t pts = tenBit ? 2202 : 2101;
    rc = decodeOne(session, fmt, sample.data(), sample.size(), pts);
    assert(rc == noErr);

    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 1);
        const FrameRecord &frame = recorder.frames[0];
        assert(frame.status == noErr);
        assert(frame.pixelFormat == pixelFormat);
        assert(frame.width == 320 && frame.height == 240);
        assert(frame.ptsMs == static_cast<uint64_t>(pts));
        assert(!frame.luma.empty() && !frame.chroma.empty());
        for (size_t i = 0; i < frame.luma.size(); i++)
            assert(frame.luma[i] == kPaint);
        for (size_t i = 0; i < frame.chroma.size(); i++)
            assert(frame.chroma[i] == kPaint);
    }

    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CFRelease(fmt);

    const auto has = [&](uint32_t selector) {
        return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
               kernel.selectors.end();
    };
    assert(has(PHXN_SEL_VCN_CTX));
    assert(has(PHXN_SEL_VCN_ARENA_IO) || has(PHXN_SEL_VCN_BULK_IO));
    assert(has(PHXN_SEL_VCN_BULK_IO));
    assert(has(PHXN_SEL_BOCREATE));
    assert(!has(PHXN_SEL_GEMVA));
    assert(has(PHXN_SEL_VCN_SUBMIT));
    assert(has(PHXN_SEL_VCN_WAIT));
    assert(has(PHXN_SEL_VCN_CTX_RELEASE));
    for (uint32_t bytes : kernel.arenaIoChunks)
        assert(bytes <= PHXN_VCN_ARENA_IO_MAX);
    for (const FakeKernel::BulkIo &bulk : kernel.bulkIos)
        assert(bulk.bytes > 0 && bulk.bytes <= PHXN_VCN_BULK_IO_MAX);

    PhxVcnVtSetTestRealOpener(nullptr);
    freeKernel(kernel);
}

// D4 regression over the coherent all-MC path: a failing submit must still make VideoToolbox deliver
// exactly one error completion, bounded in time, never wedge and never emit a frame.
void testCoherentErrorFrame() {
    FakeKernel kernel;
    kernel.submitFails = true;
    FakeKernelOpener opener(kernel);
    PhxVcnVtSetTestRealOpener(&opener);
    assert(PhxVcnVtDecoderAbiAvailable() == 1);
    assert(NMXVT_Register(0) == 0);

    const std::vector<uint8_t> sps = makeSpsNal(20, 15, 2);  // 320x240
    const std::vector<uint8_t> pps = makePpsNal();
    CMFormatDescriptionRef fmt = makeFormat(sps, pps);

    NSDictionary *spec = @{
        (__bridge NSString *)
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    };
    Recorder recorder;
    VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
    VTDecompressionSessionRef session = nullptr;
    OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                               (__bridge CFDictionaryRef)spec,
                                               (__bridge CFDictionaryRef)attrs, &callback,
                                               &session);
    assert(rc == noErr && session);

    std::vector<uint8_t> sample;
    appendAvcc4(sample, makeIdrSlice(0x99));
    const auto start = std::chrono::steady_clock::now();
    rc = decodeOne(session, fmt, sample.data(), sample.size(), 1000);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    assert(rc == noErr);
    assert(elapsed < 2000);

    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 1);   // one completion, never zero and never two
        assert(recorder.frames[0].status != noErr);
        assert(recorder.frames[0].pixelFormat == 0);   // an error frame carries no image
    }

    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CFRelease(fmt);

    const auto has = [&](uint32_t selector) {
        return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
               kernel.selectors.end();
    };
    assert(has(PHXN_SEL_VCN_BULK_IO));
    assert(!has(PHXN_SEL_GEMVA));

    PhxVcnVtSetTestRealOpener(nullptr);
    freeKernel(kernel);
}

// A truly oversized stream (8K with one reference needs ~166 MiB) must be refused by the planner
// before any VCN_CTX call. The backend returns a clean error and the fake kernel is never touched:
// no create, no GPUVM fallback.
void testOversizedStreamRefusedBeforeCreate() {
    FakeKernel kernel;
    FakeKernelOpener opener(kernel);
    vt::CvPixelBufferBackend backend(opener, 2000);

    vt::FormatDescription format{};
    format.codec = vt::Codec::Avc1;
    format.profile = vt::Profile::AvcHigh;
    format.codedWidth = 7680;
    format.codedHeight = 4320;
    format.displayWidth = 7680;
    format.displayHeight = 4320;
    format.bitDepth = 8;
    format.maxRefFrames = 1;
    vt::PixelBufferPlan plan{};
    assert(vt::computePixelBufferPlan(format, vt::PixelFormat::Nv12, plan));

    assert(backend.configure(format, plan) != 0);
    assert(kernel.selectors.empty());
    assert(kernel.ctxCreateFlags.empty());
    (void)backend.release();
    freeKernel(kernel);
}

// A kernel that still reports the legacy 58 MiB BAR0 pool must cap the planner there: 4K H.264 with
// four references (~96 MiB of client buffers) is refused before any VCN_CTX call even though the
// default Stage 10A budget is 128 MiB.
void testLegacy58MiBPoolRefuses4K() {
    FakeKernel kernel;
    kernel.arenaPoolBytes = phx_vcn::kLegacyBar0CoherentPoolBytes;
    FakeKernelOpener opener(kernel);
    vt::CvPixelBufferBackend backend(opener, 2000);

    vt::FormatDescription format{};
    format.codec = vt::Codec::Avc1;
    format.profile = vt::Profile::AvcHigh;
    format.codedWidth = 3840;
    format.codedHeight = 2160;
    format.displayWidth = 3840;
    format.displayHeight = 2160;
    format.bitDepth = 8;
    format.maxRefFrames = 4;
    vt::PixelBufferPlan plan{};
    assert(vt::computePixelBufferPlan(format, vt::PixelFormat::Nv12, plan));

    assert(backend.configure(format, plan) != 0);
    assert(kernel.selectors.empty());
    assert(kernel.ctxCreateFlags.empty());
    (void)backend.release();
    freeKernel(kernel);
}

// A kernel that knows the coherent flag and refuses the create with NoResources must surface as a
// clean VideoToolbox error: no hang, one coherent CREATE attempt, and no silent GPUVM retry.
void testNoResourcesIsCleanVtError() {
    FakeKernel kernel;
    kernel.arenaCreateNoResources = true;
    FakeKernelOpener opener(kernel);
    PhxVcnVtSetTestRealOpener(&opener);
    assert(PhxVcnVtDecoderAbiAvailable() == 1);
    assert(NMXVT_Register(0) == 0);

    const std::vector<uint8_t> sps = makeSpsNal(20, 15, 2);   // 320x240, 2 refs
    const std::vector<uint8_t> pps = makePpsNal();
    CMFormatDescriptionRef fmt = makeFormat(sps, pps);

    NSDictionary *spec = @{
        (__bridge NSString *)
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    };
    Recorder recorder;
    VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};

    const auto start = std::chrono::steady_clock::now();
    VTDecompressionSessionRef session = nullptr;
    const OSStatus createStatus = VTDecompressionSessionCreate(
        kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)spec,
        (__bridge CFDictionaryRef)attrs, &callback, &session);
    // VideoToolbox may fall back to its own decoder after startSession refuses; either an error or
    // a usable session is acceptable, but it must return promptly and never enter the GPUVM path.
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    assert(elapsed < 2000);
    (void)createStatus;

    const auto has = [&](uint32_t selector) {
        return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
               kernel.selectors.end();
    };
    assert(kernel.ctxCreateFlags.size() >= 1);
    for (uint32_t flags : kernel.ctxCreateFlags)
        assert(flags == PHXN_VCN_F_COHERENT_MC);
    assert(!has(PHXN_SEL_BOCREATE));
    assert(!has(PHXN_SEL_GEMVA));
    assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);

    if (session) {
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    CFRelease(fmt);
    PhxVcnVtSetTestRealOpener(nullptr);
    freeKernel(kernel);
}

} // namespace

// Commit 1 regression: the VT direct-sink path decodes straight from the VCN surface into the
// caller's destination planes with zero intermediate OutputFrame::storage allocation, and the
// copied pixels are bit-identical to the legacy storage-backed decode path.
void testDirectSinkZeroIntermediateAllocation() {
    const std::vector<uint8_t> sps = makeSpsNal(20, 15, 2);  // 320x240
    const std::vector<uint8_t> pps = makePpsNal();
    std::vector<uint8_t> au;
    appendAvcc4(au, sps);
    appendAvcc4(au, pps);
    appendAvcc4(au, makeIdrSlice(0x99));

    vt::FormatDescription format{};
    format.codec = vt::Codec::Avc1;
    format.profile = vt::Profile::AvcHigh;
    format.codedWidth = 320;
    format.codedHeight = 240;
    format.displayWidth = 320;
    format.displayHeight = 240;
    format.bitDepth = 8;
    format.chromaFormat = 1;
    format.nalLengthSize = 4;
    format.maxRefFrames = 2;
    assert(format.valid());

    std::vector<uint8_t> legacyLuma, legacyChroma;
    {
        FakeKernel kernel;
        kernel.paintOnSubmit = true;
        kernel.paintByte = kPaint;
        FakeKernelOpener opener(kernel);
        vt::Registry registry;
        vt::CvPixelBufferBackend *backend = nullptr;
        vt::BackendFactory factory = [&]() -> std::unique_ptr<vt::Backend> {
            auto created = std::make_unique<vt::CvPixelBufferBackend>(opener);
            backend = created.get();
            return created;
        };
        assert(vt::addVcnDecoderSet(registry, factory));
        vt::Session session(registry);
        assert(session.create(format) == 0);
        assert(session.decode(au.data(), au.size(), 42, true) == 0);
        vt::OutputFrame out;
        assert(session.popFrame(out));
        assert(out.valid() && !out.direct);
        assert(backend->intermediateFrameAllocations() == 1);
        assert(backend->intermediateFrameBytes() == out.plan.totalSize);
        const size_t lumaRows = out.plan.alignedHeight;
        const size_t chromaRows = out.plan.alignedHeight / 2u;
        legacyLuma.assign(out.storage.begin(), out.storage.begin() + lumaRows * out.plan.lumaStride);
        legacyChroma.assign(out.storage.begin() + out.plan.chromaOffset,
                            out.storage.begin() + out.plan.chromaOffset +
                                chromaRows * out.plan.chromaStride);
        assert(session.close() == 0);
        freeKernel(kernel);
    }

    {
        FakeKernel kernel;
        kernel.paintOnSubmit = true;
        kernel.paintByte = kPaint;
        FakeKernelOpener opener(kernel);
        vt::Registry registry;
        vt::CvPixelBufferBackend *backend = nullptr;
        vt::BackendFactory factory = [&]() -> std::unique_ptr<vt::Backend> {
            auto created = std::make_unique<vt::CvPixelBufferBackend>(opener);
            backend = created.get();
            return created;
        };
        assert(vt::addVcnDecoderSet(registry, factory));
        vt::Session session(registry);
        assert(session.create(format) == 0);
        const vt::PixelBufferPlan &plan = session.plan();

        // A destination with a wider row pitch than the plan, like a padded CVPixelBuffer plane.
        const size_t sinkStride = plan.lumaStride + 256u;
        std::vector<uint8_t> sinkLuma(sinkStride * plan.alignedHeight, 0x11);
        std::vector<uint8_t> sinkChroma(sinkStride * (plan.alignedHeight / 2u), 0x11);
        vt::OutputSink sink{};
        sink.luma = sinkLuma.data();
        sink.lumaStride = sinkStride;
        sink.lumaRows = plan.alignedHeight;
        sink.chroma = sinkChroma.data();
        sink.chromaStride = sinkStride;
        sink.chromaRows = plan.alignedHeight / 2u;
        assert(session.decodeTo(au.data(), au.size(), 42, true, sink) == 0);

        vt::OutputFrame out;
        assert(session.popFrame(out));
        assert(out.valid() && out.direct);
        assert(out.storage.empty());  // no intermediate frame buffer
        assert(backend->intermediateFrameAllocations() == 0);
        assert(backend->intermediateFrameBytes() == 0);

        for (uint32_t y = 0; y < plan.alignedHeight; y++) {
            assert(memcmp(sinkLuma.data() + y * sinkStride,
                          legacyLuma.data() + y * plan.lumaStride, plan.lumaStride) == 0);
            for (size_t x = plan.lumaStride; x < sinkStride; x++)
                assert(sinkLuma[y * sinkStride + x] == 0x11);
            assert(sinkLuma[y * sinkStride] == kPaint);
        }
        for (uint32_t y = 0; y < plan.alignedHeight / 2u; y++) {
            assert(memcmp(sinkChroma.data() + y * sinkStride,
                          legacyChroma.data() + y * plan.chromaStride, plan.chromaStride) == 0);
            assert(sinkChroma[y * sinkStride] == kPaint);
        }
        assert(session.close() == 0);
        freeKernel(kernel);
    }
}

// VP9 Profile 0/2 and AV1 Main 8/10-bit through the real VTDecompressionSession -> libphxvcnvt ->
// Vp9Decoder/Av1Decoder -> coherent transport -> fake kernel. The synthetic bitstreams exercise the
// parsers and message builders in the real plug-in object; the fake kernel paints the output.
// VP9 Profile 0/2 and AV1 Main 8/10-bit through the real offline decode pipeline:
// vt::Session -> CvPixelBufferBackend (real mode) -> Vp9Decoder/Av1Decoder -> coherent
// PhxBringupVcnTransport -> fake kernel, with the arena planner sizing the real pool. 1080p is the
// smallest geometry where the fixed 10.36 MiB VP9 / 34.70 MiB AV1 hardware context can be covered by
// the kernel's dpb-slot-charged arena, so it doubles as the end-to-end arena fit regression.
void testVp9Av1RealPipeline() {
    struct Case {
        const char *name;
        vt::Codec codec;
        vt::Profile profile;
        bool av1;
        uint8_t bitDepth;
        vt::PixelFormat pixelFormat;
        uint32_t cvFormat;
    };
    const Case cases[] = {
        {"vp9-8", vt::Codec::Vp9, vt::Profile::Vp9Profile0, false, 8, vt::PixelFormat::Nv12,
         kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange},
        {"vp9-10", vt::Codec::Vp9, vt::Profile::Vp9Profile2, false, 10, vt::PixelFormat::P010,
         kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange},
        {"av1-8", vt::Codec::Av1, vt::Profile::Av1Main, true, 8, vt::PixelFormat::Nv12,
         kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange},
        {"av1-10", vt::Codec::Av1, vt::Profile::Av1Main, true, 10, vt::PixelFormat::P010,
         kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange},
    };
    const uint32_t width = 1920, height = 1080;
    (void)cases[0].name;
    int64_t pts = 4100;
    for (const Case &c : cases) {
        FakeKernel kernel;
        kernel.paintOnSubmit = true;
        kernel.paintByte = kPaint;
        FakeKernelOpener opener(kernel);
        vt::Registry registry;
        vt::CvPixelBufferBackend *backend = nullptr;
        const vt::BackendFactory factory = [&]() -> std::unique_ptr<vt::Backend> {
            auto created = std::make_unique<vt::CvPixelBufferBackend>(opener, 3000);
            backend = created.get();
            return created;
        };
        assert(vt::addVcnDecoderSet(registry, factory));

        vt::FormatDescription format{};
        format.codec = c.codec;
        format.profile = c.profile;
        format.codedWidth = width;
        format.codedHeight = height;
        format.displayWidth = width;
        format.displayHeight = height;
        format.bitDepth = c.bitDepth;
        format.chromaFormat = 1;
        format.maxRefFrames = 8;
        assert(format.valid());

        vt::Session session(registry);
        assert(session.create(format) == 0);
        assert(session.isOpen());
        assert(backend != nullptr && backend->pixelBuffer() != nullptr);
        assert(session.plan().format == c.pixelFormat);
        assert(session.plan().alignedHeight == 1088);  // 1080 rounded to VP9/AV1 64-row alignment
        CVPixelBufferRef pb = backend->pixelBuffer();
        assert(CVPixelBufferGetPixelFormatType(pb) == c.cvFormat);
        assert(CVPixelBufferGetWidth(pb) == width && CVPixelBufferGetHeight(pb) == height);
        assert(CVPixelBufferGetPlaneCount(pb) == 2);
        assert(CVPixelBufferGetBytesPerRowOfPlane(pb, 0) >= session.plan().lumaStride);

        const std::vector<uint8_t> sample =
            c.av1 ? makeAv1KeySample(c.bitDepth == 10, width, height)
                  : makeVp9KeySample(c.bitDepth == 10 ? 2 : 0, c.bitDepth, width, height);

        const vt::PixelBufferPlan &plan = session.plan();
        const uint32_t sinkStride = plan.lumaStride + 256u;
        std::vector<uint8_t> luma(static_cast<size_t>(sinkStride) * plan.alignedHeight, 0xE1);
        std::vector<uint8_t> chroma(static_cast<size_t>(sinkStride) * (plan.alignedHeight / 2u), 0xE2);
        vt::OutputSink sink{};
        sink.luma = luma.data();
        sink.lumaStride = sinkStride;
        sink.lumaRows = plan.alignedHeight;
        sink.chroma = chroma.data();
        sink.chromaStride = sinkStride;
        sink.chromaRows = plan.alignedHeight / 2u;

        assert(session.decodeTo(sample.data(), sample.size(), static_cast<uint64_t>(pts++), true,
                                sink) == 0);
        vt::OutputFrame out;
        assert(session.popFrame(out));
        assert(out.valid() && out.direct && out.storage.empty());
        assert(out.plan.format == c.pixelFormat);
        assert(backend->intermediateFrameBytes() == 0);
        assert(backend->stats().decodedFrames == 1);
        for (uint32_t y = 0; y < plan.alignedHeight; y++) {
            for (uint32_t x = 0; x < plan.lumaStride; x++)
                assert(luma[static_cast<size_t>(y) * sinkStride + x] == kPaint);
            for (size_t x = plan.lumaStride; x < sinkStride; x++)
                assert(luma[static_cast<size_t>(y) * sinkStride + x] == 0xE1);
        }
        for (uint32_t y = 0; y < plan.alignedHeight / 2u; y++) {
            for (uint32_t x = 0; x < plan.chromaStride; x++)
                assert(chroma[static_cast<size_t>(y) * sinkStride + x] == kPaint);
            for (size_t x = plan.chromaStride; x < sinkStride; x++)
                assert(chroma[static_cast<size_t>(y) * sinkStride + x] == 0xE2);
        }
        const auto has = [&](uint32_t selector) {
            return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
                   kernel.selectors.end();
        };
        assert(has(PHXN_SEL_VCN_CTX));
        assert(has(PHXN_SEL_VCN_BULK_IO) || has(PHXN_SEL_VCN_ARENA_IO));
        assert(has(PHXN_SEL_VCN_SUBMIT));
        assert(has(PHXN_SEL_VCN_WAIT));
        assert(!has(PHXN_SEL_GEMVA));
        for (uint32_t flags : kernel.ctxCreateFlags)
            assert(flags == PHXN_VCN_F_COHERENT_MC);
        assert(session.close() == 0);
        assert(kernel.liveContexts == 0);
        freeKernel(kernel);
    }
}

// The plug-in declines a VP9/AV1 stream that cannot fit the live coherent pool during startSession,
// before any VCN_CTX call, so VideoToolbox can fall back to software cleanly. AV1 1080p 8-bit with
// the full eight-reference map needs ~66.9 MiB > 58 MiB; 4K VP9/AV1 8-bit needs ~130/155 MiB >128.
void testVp9Av1ArenaPreflight() {
    struct Case {
        bool av1;
        uint8_t bitDepth;
        uint32_t width;
        uint32_t height;
        uint64_t poolBytes;
    };
    const Case cases[] = {
        {true, 8, 1920, 1080, phx_vcn::kLegacyBar0CoherentPoolBytes},
        {true, 8, 3840, 2160, phx_vcn::kMaxCoherentPoolBytes},
        {false, 8, 3840, 2160, phx_vcn::kMaxCoherentPoolBytes},
    };
    for (const Case &c : cases) {
        FakeKernel kernel;
        kernel.arenaPoolBytes = c.poolBytes;
        FakeKernelOpener opener(kernel);
        PhxVcnVtSetTestRealOpener(&opener);
        assert(PhxVcnVtDecoderAbiAvailable() == 1);
        assert(NMXVT_Register(0) == 0);

        CMFormatDescriptionRef fmt =
            c.av1 ? makeAv1Format(c.bitDepth, c.width, c.height)
                  : makeVp9Format(0, c.bitDepth, c.width, c.height);
        NSDictionary *spec = @{
            (__bridge NSString *)
            kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
        };
        NSDictionary *attrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey :
                @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        };
        Recorder recorder;
        VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
        VTDecompressionSessionRef session = nullptr;
        const auto start = std::chrono::steady_clock::now();
        (void)VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                           (__bridge CFDictionaryRef)spec,
                                           (__bridge CFDictionaryRef)attrs, &callback, &session);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();
        assert(elapsed < 2000);
        assert(kernel.ctxCreateFlags.empty());
        const auto has = [&](uint32_t selector) {
            return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
                   kernel.selectors.end();
        };
        assert(!has(PHXN_SEL_VCN_CTX));
        assert(!has(PHXN_SEL_BOCREATE));
        assert(!has(PHXN_SEL_GEMVA));
        if (session) {
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
        }
        CFRelease(fmt);
        PhxVcnVtSetTestRealOpener(nullptr);
        freeKernel(kernel);
    }
}

// Stage 2 dynamic per-BO VCN GPUVM through the real VideoToolbox decoder object: the opener
// advertises PHXN_*_VCN_GPUVMB, configureReal plans dynamically and PhxBringupVcnTransport creates
// a PHXN_VCN_F_GPUVM_BO context, allocates every decoder buffer with selector 130 and transfers it
// through selector 131. One HEVC Main10 frame must decode bit-exact (the fake kernel paints every
// live VCN BO) and teardown must free every created BO.
void testDynamicGpuVmRealPipeline() {
    FakeKernel kernel;
    kernel.paintOnSubmit = true;
    kernel.paintByte = kPaint;
    kernel.gpuVmAvailable = true;
    kernel.gpuVmPoolBytes = 3ull << 30;
    FakeKernelOpener opener(kernel);
    PhxVcnVtSetTestRealOpener(&opener);
    assert(PhxVcnVtDecoderAbiAvailable() == 1);
    assert(NMXVT_Register(0) == 0);

    const std::vector<uint8_t> vps = makeHevcVps(true);
    const std::vector<uint8_t> sps = makeHevcSps(320, 240, true, 1u);
    const std::vector<uint8_t> pps = makeHevcPps();
    const uint8_t *params[3] = {vps.data(), sps.data(), pps.data()};
    const size_t sizes[3] = {vps.size(), sps.size(), pps.size()};
    CMFormatDescriptionRef fmt = nullptr;
    assert(CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, params, sizes,
                                                               4, nullptr, &fmt) == noErr &&
           fmt);

    NSDictionary *spec = @{
        (__bridge NSString *)
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey :
            @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
    };
    Recorder recorder;
    VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
    VTDecompressionSessionRef session = nullptr;
    OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                               (__bridge CFDictionaryRef)spec,
                                               (__bridge CFDictionaryRef)attrs, &callback,
                                               &session);
    assert(rc == noErr && session);
    assert(hasHardwareProperty(session));

    std::vector<uint8_t> sample;
    appendAvcc4(sample, makeHevcIdrSlice());
    rc = decodeOne(session, fmt, sample.data(), sample.size(), 4242);
    assert(rc == noErr);
    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 1);
        const FrameRecord &frame = recorder.frames[0];
        assert(frame.status == noErr);
        assert(frame.pixelFormat == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
        assert(frame.width == 320 && frame.height == 240);
        assert(frame.ptsMs == 4242ull);
        assert(!frame.luma.empty() && !frame.chroma.empty());
        for (size_t i = 0; i < frame.luma.size(); i++)
            assert(frame.luma[i] == kPaint);
        for (size_t i = 0; i < frame.chroma.size(); i++)
            assert(frame.chroma[i] == kPaint);
    }
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CFRelease(fmt);

    const auto has = [&](uint32_t selector) {
        return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
               kernel.selectors.end();
    };
    assert(has(PHXN_SEL_VCN_CTX));
    assert(has(PHXN_SEL_VCN_BO));
    assert(has(PHXN_SEL_VCN_BO_IO));
    assert(has(PHXN_SEL_VCN_SUBMIT));
    assert(has(PHXN_SEL_VCN_WAIT));
    assert(has(PHXN_SEL_VCN_CTX_RELEASE));
    assert(!has(PHXN_SEL_VCN_ARENA_IO));
    assert(!has(PHXN_SEL_VCN_BULK_IO));
    assert(!has(PHXN_SEL_GEMVA));
    assert(!kernel.createdVcnBos.empty());
    assert(!kernel.vcnBoIos.empty());
    assert(kernel.ctxCreateFlags.size() == 1);
    assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
    for (const auto &entry : kernel.vcnBos)
        assert(!entry.second.live);
    for (const auto &entry : kernel.buffers)
        assert(!entry.second.live);

    PhxVcnVtSetTestRealOpener(nullptr);
    freeKernel(kernel);
}

// Stage 2 4K HEVC Main10 (refs=5, ~127 MiB client high-water with P010 surfaces): the coherent
// 128 MiB planner refuses it, so VT's decoderStartSession must accept it via the dynamic planner
// when the opener advertises dynamic capability, and decline it before any VCN_CTX when not.
void testDynamic4KMain10VtPreflight() {
    // Dynamic available: 4K Main10 SPS (refs=5) reaches the plugin and creates a dynamic context.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        FakeKernelOpener opener(kernel);
        PhxVcnVtSetTestRealOpener(&opener);
        assert(PhxVcnVtDecoderAbiAvailable() == 1);
        assert(NMXVT_Register(0) == 0);

        const std::vector<uint8_t> vps = makeHevcVps(true);
        const std::vector<uint8_t> sps = makeHevcSps(3840, 2160, true, 4u);   // refs = 5
        const std::vector<uint8_t> pps = makeHevcPps();
        const uint8_t *params[3] = {vps.data(), sps.data(), pps.data()};
        const size_t sizes[3] = {vps.size(), sps.size(), pps.size()};
        CMFormatDescriptionRef fmt = nullptr;
        assert(CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, params,
                                                                   sizes, 4, nullptr, &fmt) ==
                   noErr &&
               fmt);
        NSDictionary *spec = @{
            (__bridge NSString *)
            kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
        };
        NSDictionary *attrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey :
                @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        };
        Recorder recorder;
        VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
        VTDecompressionSessionRef session = nullptr;
        const OSStatus rc = VTDecompressionSessionCreate(
            kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)spec,
            (__bridge CFDictionaryRef)attrs, &callback, &session);
        assert(rc == noErr && session);
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        if (session) {
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
        }
        CFRelease(fmt);
        PhxVcnVtSetTestRealOpener(nullptr);
        freeKernel(kernel);
    }
    // Dynamic unavailable: coherent 128 MiB refuses refs=5 at preflight; no VCN_CTX is issued.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = false;
        FakeKernelOpener opener(kernel);
        PhxVcnVtSetTestRealOpener(&opener);
        assert(PhxVcnVtDecoderAbiAvailable() == 1);
        assert(NMXVT_Register(0) == 0);

        const std::vector<uint8_t> vps = makeHevcVps(true);
        const std::vector<uint8_t> sps = makeHevcSps(3840, 2160, true, 4u);   // refs = 5
        const std::vector<uint8_t> pps = makeHevcPps();
        const uint8_t *params[3] = {vps.data(), sps.data(), pps.data()};
        const size_t sizes[3] = {vps.size(), sps.size(), pps.size()};
        CMFormatDescriptionRef fmt = nullptr;
        assert(CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, params,
                                                                   sizes, 4, nullptr, &fmt) ==
                   noErr &&
               fmt);
        NSDictionary *spec = @{
            (__bridge NSString *)
            kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
        };
        NSDictionary *attrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey :
                @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        };
        Recorder recorder;
        VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
        VTDecompressionSessionRef session = nullptr;
        (void)VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                           (__bridge CFDictionaryRef)spec,
                                           (__bridge CFDictionaryRef)attrs, &callback, &session);
        assert(kernel.ctxCreateFlags.empty());
        const auto has = [&](uint32_t selector) {
            return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
                   kernel.selectors.end();
        };
        assert(!has(PHXN_SEL_VCN_CTX));
        assert(!has(PHXN_SEL_VCN_BO));
        if (session) {
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
        }
        CFRelease(fmt);
        PhxVcnVtSetTestRealOpener(nullptr);
        freeKernel(kernel);
    }
    // 4K VP9/AV1 refs=8 also pass dynamic configure and would be refused coherent at 128 MiB.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        FakeKernelOpener opener(kernel);
        vt::CvPixelBufferBackend backend(opener, 2000);
        vt::FormatDescription format{};
        format.codec = vt::Codec::Av1;
        format.profile = vt::Profile::Av1Main;
        format.codedWidth = 3840;
        format.codedHeight = 2160;
        format.displayWidth = 3840;
        format.displayHeight = 2160;
        format.bitDepth = 10;
        format.maxRefFrames = 8;
        vt::PixelBufferPlan plan{};
        assert(vt::computePixelBufferPlan(format, vt::PixelFormat::P010, plan));
        assert(backend.configure(format, plan) == 0);
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        (void)backend.release();
        assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
        freeKernel(kernel);
    }
    // The same 4K Main10 format configured by CvPixelBufferBackend directly: dynamic succeeds;
    // coherent completes with -ENOMEM before touching the kernel.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        FakeKernelOpener opener(kernel);
        vt::CvPixelBufferBackend backend(opener, 2000);
        vt::FormatDescription format{};
        format.codec = vt::Codec::Hvc1;
        format.profile = vt::Profile::HevcMain10;
        format.codedWidth = 3840;
        format.codedHeight = 2160;
        format.displayWidth = 3840;
        format.displayHeight = 2160;
        format.bitDepth = 10;
        format.maxRefFrames = 5;
        vt::PixelBufferPlan plan{};
        assert(vt::computePixelBufferPlan(format, vt::PixelFormat::P010, plan));
        assert(backend.configure(format, plan) == 0);
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        (void)backend.release();
        freeKernel(kernel);

        FakeKernel coherent;
        coherent.gpuVmAvailable = false;
        FakeKernelOpener coherentOpener(coherent);
        vt::CvPixelBufferBackend coherentBackend(coherentOpener, 2000);
        assert(coherentBackend.configure(format, plan) != 0);
        assert(coherent.ctxCreateFlags.empty() && coherent.selectors.empty());
        (void)coherentBackend.release();
        freeKernel(coherent);
    }
}

// Item 163: 'avc3' / 'hev1' in-band sample entries create decoder objects through the real
// opener, keep the canonical VCN codec FourCCs for backend configuration, and honor the 4K HEVC
// Main10 / 4K AV1 dynamic-GPUVM vs coherent fail-closed budgets.
void testInBandSampleEntriesAndGpuVmBudgets() {
    // Real opener: the registered factories create 'avc3' / 'hev1' decoder objects (as well as the
    // canonical sample entries) and release them cleanly.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        FakeKernelOpener opener(kernel);
        PhxVcnVtSetTestRealOpener(&opener);
        assert(PhxVcnVtDecoderAbiAvailable() == 1);
        PhxVcnVtResetDiagnostics();

        void *instance = nullptr;
        assert(PhxVcnVtCreateInstance(0x61766333u, kCFAllocatorDefault, &instance) == noErr);
        assert(instance != nullptr);
        assert(PhxVcnVtLiveDecoderObjects() == 1);
        CFRelease((CFTypeRef)instance);
        assert(PhxVcnVtLiveDecoderObjects() == 0);

        instance = nullptr;
        assert(PhxVcnVtCreateInstance(0x68657631u, kCFAllocatorDefault, &instance) == noErr);
        assert(instance != nullptr);
        assert(PhxVcnVtLiveDecoderObjects() == 1);
        CFRelease((CFTypeRef)instance);
        assert(PhxVcnVtLiveDecoderObjects() == 0);

        const uint32_t canonical[4] = {0x61766331u, 0x68766331u, 0x76703039u, 0x61763031u};
        for (int i = 0; i < 4; i++) {
            instance = nullptr;
            assert(PhxVcnVtCreateInstance(canonical[i], kCFAllocatorDefault, &instance) == noErr);
            assert(instance != nullptr);
            CFRelease((CFTypeRef)instance);
        }
        assert(PhxVcnVtLiveDecoderObjects() == 0);
        PhxVcnVtSetTestRealOpener(nullptr);
        freeKernel(kernel);
    }

    // 4K HEVC Main10 'hev1' with in-band parameter sets: dynamic GPUVM configures with the
    // normalized HVC1 FourCC, while the coherent 128 MiB arena refuses it before touching VCN_CTX.
    {
        vt::FormatDescription format{};
        format.codec = vt::Codec::Hev1;
        format.profile = vt::Profile::HevcMain10;
        format.codedWidth = 3840;
        format.codedHeight = 2160;
        format.displayWidth = 3840;
        format.displayHeight = 2160;
        format.bitDepth = 10;
        format.inBandParameterSets = true;
        format.maxRefFrames = 5;
        assert(format.valid());
        vt::PixelBufferPlan plan{};
        assert(vt::computePixelBufferPlan(format, vt::PixelFormat::P010, plan));
        assert(plan.lumaStride == 7680 && plan.alignedHeight == 2176);

        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        FakeKernelOpener opener(kernel);
        vt::CvPixelBufferBackend backend(opener, 2000);
        assert(backend.configure(format, plan) == 0);
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        (void)backend.release();
        assert(kernel.liveContexts == 0);
        freeKernel(kernel);

        FakeKernel coherent;
        coherent.gpuVmAvailable = false;
        FakeKernelOpener coherentOpener(coherent);
        vt::CvPixelBufferBackend coherentBackend(coherentOpener, 2000);
        assert(coherentBackend.configure(format, plan) != 0);
        assert(coherent.ctxCreateFlags.empty() && coherent.selectors.empty());
        (void)coherentBackend.release();
        freeKernel(coherent);
    }

    // 4K AV1 10-bit still uses the dynamic GPUVM planner with the canonical AV1 FourCC.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        FakeKernelOpener opener(kernel);
        vt::CvPixelBufferBackend backend(opener, 2000);
        vt::FormatDescription format{};
        format.codec = vt::Codec::Av1;
        format.profile = vt::Profile::Av1Main;
        format.codedWidth = 3840;
        format.codedHeight = 2160;
        format.displayWidth = 3840;
        format.displayHeight = 2160;
        format.bitDepth = 10;
        format.maxRefFrames = 8;
        vt::PixelBufferPlan plan{};
        assert(vt::computePixelBufferPlan(format, vt::PixelFormat::P010, plan));
        assert(backend.configure(format, plan) == 0);
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        (void)backend.release();
        freeKernel(kernel);
    }

    // 'avc3' in-band H.264: P010 is rejected, NV12 plans and configures over the coherent arena
    // (the backend normalizes Avc3 onto the kernel AVC1 FourCC).
    {
        FakeKernel kernel;
        FakeKernelOpener opener(kernel);
        vt::CvPixelBufferBackend backend(opener, 2000);
        vt::FormatDescription format{};
        format.codec = vt::Codec::Avc3;
        format.profile = vt::Profile::AvcHigh;
        format.codedWidth = 1920;
        format.codedHeight = 1080;
        format.displayWidth = 1920;
        format.displayHeight = 1080;
        format.bitDepth = 8;
        format.inBandParameterSets = true;
        format.maxRefFrames = 4;
        assert(format.valid());
        vt::PixelBufferPlan p010{};
        assert(!vt::computePixelBufferPlan(format, vt::PixelFormat::P010, p010));
        vt::PixelBufferPlan plan{};
        assert(vt::computePixelBufferPlan(format, vt::PixelFormat::Nv12, plan));
        assert(backend.configure(format, plan) == 0);
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_COHERENT_MC);
        (void)backend.release();
        assert(kernel.liveContexts == 0);
        freeKernel(kernel);
    }
}

// Item 195 Step 4f regression through the real VideoToolbox decoder object: the old 40-byte
// synthetic AV1 10-bit probe sample (missing sequence_header_obu trailing_bits() and ASCII tile
// payload) must be rejected with kVTVideoDecoderBadDataErr BEFORE any VCN_SUBMIT/VCN_WAIT, and
// every BO/context must drain on teardown. The spec-valid embedded 1080p 10-bit keyframe must
// then decode through the same VT path into P010 with BO drain=0.
void testVp9Av1MalformedSyntheticPreSubmit() {
    const uint8_t oldSynthetic10[40] = {
        0x0a, 0x0c, 0x00, 0x00, 0x00, 0x2f, 0xf8, 0x3b, 0xf8, 0x21, 0xb8, 0x04, 0x10, 0x80,
        0x32, 0x18, 0x10, 0x11, 0x90, 0x02, 0x8a, 0x28, 0xa0, 0x00, 0x50, 0x51, 0x52, 0x53,
        0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f,
    };
    NSDictionary *spec = @{
        (__bridge NSString *)
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey :
            @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
    };

    // Malformed synthetic 10-bit sample: parser rejects it before any VCN context session/BO/submit.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 1ull << 30;
        FakeKernelOpener opener(kernel);
        PhxVcnVtSetTestRealOpener(&opener);
        assert(PhxVcnVtDecoderAbiAvailable() == 1);
        assert(NMXVT_Register(0) == 0);

        CMFormatDescriptionRef fmt = makeAv1Format(10, 1920, 1080);
        Recorder recorder;
        VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
        VTDecompressionSessionRef session = nullptr;
        OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                                   (__bridge CFDictionaryRef)spec,
                                                   (__bridge CFDictionaryRef)attrs, &callback,
                                                   &session);
        assert(rc == noErr && session);
        assert(hasHardwareProperty(session));

        const auto countSel = [&](uint32_t selector) -> size_t {
            return static_cast<size_t>(
                std::count(kernel.selectors.begin(), kernel.selectors.end(), selector));
        };
        const size_t bosBefore = kernel.createdVcnBos.size();
        const size_t boIoBefore = kernel.vcnBoIos.size();
        const size_t submitsBefore = countSel(PHXN_SEL_VCN_SUBMIT);
        const size_t waitsBefore = countSel(PHXN_SEL_VCN_WAIT);
        const size_t ctxBefore = countSel(PHXN_SEL_VCN_CTX);
        const size_t boCreateBefore = countSel(PHXN_SEL_VCN_BO);
        const size_t boIoBeforeSel = countSel(PHXN_SEL_VCN_BO_IO);

        rc = decodeOne(session, fmt, oldSynthetic10, sizeof(oldSynthetic10), 1950);
        assert(rc == noErr);
        {
            std::lock_guard<std::mutex> guard(recorder.lock);
            assert(recorder.frames.size() == 1);
            const FrameRecord &frame = recorder.frames[0];
            assert(frame.status == kVTVideoDecoderBadDataErr);
            assert(frame.pixelFormat == 0 && frame.width == 0 && frame.height == 0);
            assert(frame.luma.empty() && frame.chroma.empty());
            assert(frame.ptsMs == 1950ull);
        }
        // Teardown selectors (BOFREE / CTX_RELEASE) are expected during fail-closed cleanup, but no
        // new VCN context, BO allocation, BO I/O, ring submit, or fence wait may be issued.
        assert(kernel.createdVcnBos.size() == bosBefore);
        assert(kernel.vcnBoIos.size() == boIoBefore);
        assert(countSel(PHXN_SEL_VCN_SUBMIT) == submitsBefore);
        assert(countSel(PHXN_SEL_VCN_WAIT) == waitsBefore);
        assert(countSel(PHXN_SEL_VCN_CTX) == ctxBefore);
        assert(countSel(PHXN_SEL_VCN_BO) == boCreateBefore);
        assert(countSel(PHXN_SEL_VCN_BO_IO) == boIoBeforeSel);

        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
        CFRelease(fmt);
        assert(kernel.liveContexts == 0);
        assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
        for (const auto &entry : kernel.vcnBos)
            assert(!entry.second.live);
        for (const auto &entry : kernel.buffers)
            assert(!entry.second.live);
        PhxVcnVtSetTestRealOpener(nullptr);
        freeKernel(kernel);
    }

    // Spec-valid embedded 1080p 10-bit keyframe through the same VT path: clean P010 decode and
    // BO drain=0.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 1ull << 30;
        kernel.paintOnSubmit = true;
        kernel.paintByte = kPaint;
        FakeKernelOpener opener(kernel);
        PhxVcnVtSetTestRealOpener(&opener);
        assert(PhxVcnVtDecoderAbiAvailable() == 1);
        assert(NMXVT_Register(0) == 0);

        CMFormatDescriptionRef fmt = makeAv1Format(10, 1920, 1080);
        Recorder recorder;
        VTDecompressionOutputCallbackRecord callback = {outputCallback, &recorder};
        VTDecompressionSessionRef session = nullptr;
        OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                                   (__bridge CFDictionaryRef)spec,
                                                   (__bridge CFDictionaryRef)attrs, &callback,
                                                   &session);
        assert(rc == noErr && session);
        assert(hasHardwareProperty(session));

        const std::vector<uint8_t> keyframe = makeAv1KeySample(true, 1920, 1080);
        assert(!keyframe.empty());
        rc = decodeOne(session, fmt, keyframe.data(), keyframe.size(), 1951);
        assert(rc == noErr);
        {
            std::lock_guard<std::mutex> guard(recorder.lock);
            assert(recorder.frames.size() == 1);
            const FrameRecord &frame = recorder.frames[0];
            assert(frame.status == noErr);
            assert(frame.pixelFormat == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
            assert(frame.width == 1920 && frame.height == 1080);
            assert(frame.ptsMs == 1951ull);
            assert(!frame.luma.empty() && !frame.chroma.empty());
            for (size_t i = 0; i < frame.luma.size(); i++)
                assert(frame.luma[i] == kPaint);
            for (size_t i = 0; i < frame.chroma.size(); i++)
                assert(frame.chroma[i] == kPaint);
        }
        const auto has = [&](uint32_t selector) {
            return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
                   kernel.selectors.end();
        };
        assert(has(PHXN_SEL_VCN_CTX));
        assert(has(PHXN_SEL_VCN_SUBMIT));
        assert(has(PHXN_SEL_VCN_WAIT));

        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
        CFRelease(fmt);
        assert(kernel.liveContexts == 0);
        assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
        for (const auto &entry : kernel.vcnBos)
            assert(!entry.second.live);
        for (const auto &entry : kernel.buffers)
            assert(!entry.second.live);
        PhxVcnVtSetTestRealOpener(nullptr);
        freeKernel(kernel);
    }
}

int main() {
    testRealPipeline();
    testDirectSinkZeroIntermediateAllocation();
    testMultiGopH264Pipeline();
    testHevcRealPipeline(false);
    testHevcRealPipeline(true);
    testDynamicGpuVmRealPipeline();
    testDynamic4KMain10VtPreflight();
    testInBandSampleEntriesAndGpuVmBudgets();
    testCoherentErrorFrame();
    testOversizedStreamRefusedBeforeCreate();
    testLegacy58MiBPoolRefuses4K();
    testNoResourcesIsCleanVtError();
    testVp9Av1RealPipeline();
    testVp9Av1ArenaPreflight();
    testVp9Av1MalformedSyntheticPreSubmit();
    printf("test_phx_vcn_vt_real_pipeline: all checks passed\n");
    return 0;
}
