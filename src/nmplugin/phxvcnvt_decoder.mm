//
//  phxvcnvt_decoder.mm — the real VTVideoDecoder object behind libphxvcnvt.dylib.
//
//  VideoToolbox creates one derived CMBaseObject per decompression session when it selects this
//  decoder. The object implements the private VTVideoDecoder protocol declared in
//  phxvcnvt_spi.h; startSession maps the CMVideoFormatDescription to the offline routing model
//  (src/vcn/phx_vt_routing.h), and decodeFrame drives vt::Session over an injected VcnTransport
//  and hands the resulting CVPixelBuffer back through VTDecoderSessionEmitDecodedFrame.
//
//  Fail-closed: no transport means no decoder. Production probes the kernel user client with
//  phx_vcn::probeUserClientAbi() (NMXAccel first) only when NVMTL_VCNVT=1 (or legacy
//  NVMTL_VCN_VT=1 / NMXVT=1 / PHXVCNVT_REAL=1) and the kext advertises
//  PHXN_INFO_VCN; otherwise the factory declines and VideoToolbox falls back. Tests inject either a
//  MockVcnTransport (PhxVcnVtSetTestTransport) or a real-mode opener (PhxVcnVtSetTestRealOpener).
//
//  vtable layout follows WebKit's CMBaseObjectSPI.h / VTVideoDecoderSPI.h (BSD-2-Clause, pinned
//  SHA in phxvcnvt_spi.h) and the packing technique from nullmoth/nvidia-macos-driver's
//  vendor/nvenc/vt/nvencvt_dec.c (MIT, Copyright (c) 2026 mickys). See THIRD_PARTY_NOTICES.md.
//
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

#include "phxvcnvt.h"
#include "phxvcnvt_spi.h"

#include "vcn/phx_h264_parser.h"
#include "vcn/phx_hevc_parser.h"
#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_gpuvm_budget.h"
#include "vcn/phx_vcn_transport.h"
#include "vcn/phx_vcn_userclient_transport.h"
#include "vcn/phx_vcn_vt_backend.h"
#include "vcn/phx_vt_routing.h"

using phx_vcn::VcnTransport;
namespace vt = phx_vcn::vt;

namespace {

// The transport a test injects. null in production; then the real user client decides.
std::atomic<VcnTransport *> gInjectedTransport{nullptr};
// A test-injected real-mode opener. null in production; then the kernel user client is probed.
std::atomic<vt::RealTransportOpener *> gInjectedRealOpener{nullptr};
std::atomic<int> gLiveDecoders{0};

int envSwitchSet(const char *name) {
    const char *value = getenv(name);
    return value && *value && strcmp(value, "0") != 0;
}

} // namespace

// Optional codec kill switches (shared with phxvcnvt.m): PHXVCNVT_NO_VP9=1 / PHXVCNVT_NO_AV1=1
// make the plug-in decline those codecs without affecting the live H.264/HEVC registrations.
extern "C" int PhxVcnVtVp9Disabled(void) { return envSwitchSet("PHXVCNVT_NO_VP9"); }
extern "C" int PhxVcnVtAv1Disabled(void) { return envSwitchSet("PHXVCNVT_NO_AV1"); }

namespace {

// Production real-mode opener: builds PhxBringupVcnTransport over IOKit on demand.
class ProductionRealOpener final : public vt::RealTransportOpener {
public:
    std::unique_ptr<phx_vcn::Transport> open(const phx_vcn::UserClientConfig &config) override {
        return phx_vcn::openRealTransport(config);
    }
    // Stage 10A: PhxBringup publishes the live coherent arena budget, so the planner sizes 4K
    // streams against the real pool instead of the old 58 MiB BAR0 residual.
    uint64_t coherentPoolBytes() override { return phx_vcn::queryCoherentPoolBytes(); }
    // Stage 2: dynamic per-BO VCN GPUVM capability from HELLO/INFO (and env opt-out), plus the
    // live pool budget the dynamic planner uses for its per-stream bound.
    bool gpuVmBoAvailable() override { return phx_vcn::probeUserClientGpuVmBo(); }
    uint64_t gpuVmPoolBytes() override { return phx_vcn::queryGpuVmPoolBytes(); }
};
ProductionRealOpener gProductionRealOpener;

// std::lock_guard needs a BasicLockable; pthread_mutex_t is a plain struct.
struct Mutex {
    pthread_mutex_t handle;

    Mutex() { pthread_mutex_init(&handle, nullptr); }
    ~Mutex() { pthread_mutex_destroy(&handle); }
    Mutex(const Mutex &) = delete;
    Mutex &operator=(const Mutex &) = delete;

    void lock() { pthread_mutex_lock(&handle); }
    void unlock() { pthread_mutex_unlock(&handle); }
};

struct DecoderState {
    Mutex lock;
    FourCharCode codec = 0;  // normalized: kCMVideoCodecType_H264 / _HEVC
    VTVideoDecoderSession vtSession = nullptr;
    CMVideoFormatDescriptionRef format = nullptr;  // retained
    std::unique_ptr<VcnTransport> ownedTransport;
    VcnTransport *transport = nullptr;
    vt::RealTransportOpener *realOpener = nullptr;  // borrowed; production singleton or test
    std::unique_ptr<vt::Registry> registry;
    std::unique_ptr<vt::Session> session;
    vt::FormatDescription description{};
    bool started = false;
    uint32_t requestedPixelFormat = 0;  // what the client asked VT for, when it names one
    // Frame tokens VideoToolbox handed to decodeFrame and for which no result has been emitted
    // yet. A token leaves this set exactly once, when its picture, drop or error is emitted.
    std::vector<VTVideoDecoderFrame> pendingFrames;

    ~DecoderState() {
        if (session) {
            (void)session->close();
            session.reset();
        }
        if (format)
            CFRelease(format);
    }
};

DecoderState *stateOf(CMBaseObjectRef object) {
    if (!object)
        return nullptr;
    return *static_cast<DecoderState **>(CMBaseObjectGetDerivedStorage(object));
}

// ---------------------------------------------------------------------------------------------
// CMVideoFormatDescription -> offline routing format
// ---------------------------------------------------------------------------------------------

bool h264Description(CMVideoFormatDescriptionRef fmt, vt::FormatDescription &out) {
    using phx_vcn::H264Parser;

    int nalLength = 0;
    size_t count = 0;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, nullptr, nullptr, &count,
                                                           &nalLength) != noErr ||
        count == 0)
        return false;

    H264Parser parser;
    const phx_vcn::H264Sps *sps = nullptr;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *nal = nullptr;
        size_t size = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &nal, &size, nullptr,
                                                               nullptr) != noErr ||
            !nal || size == 0)
            continue;
        if ((nal[0] & 0x1fu) != 7u)
            continue;
        const H264Parser::Result result = parser.parseNal(nal, size);
        if (!result.ok)
            continue;
        for (uint32_t id = 0; id < H264Parser::kMaxSps; id++) {
            if (parser.sps(id).valid) {
                sps = &parser.sps(id);
                break;
            }
        }
        if (sps)
            break;
    }
    if (!sps)
        return false;

    const uint32_t codedWidth = sps->codedWidth();
    const uint32_t codedHeight = sps->codedHeight();
    const uint32_t cropUnitX = 2;  // 4:2:0
    const uint32_t cropUnitY = 2u * (sps->frameMbsOnlyFlag ? 1u : 2u);
    const uint32_t cropLeft = sps->frameCropLeftOffset * cropUnitX;
    const uint32_t cropTop = sps->frameCropTopOffset * cropUnitY;
    const uint32_t cropRight = sps->frameCropRightOffset * cropUnitX;
    const uint32_t cropBottom = sps->frameCropBottomOffset * cropUnitY;
    if (cropLeft + cropRight >= codedWidth || cropTop + cropBottom >= codedHeight)
        return false;

    out = vt::FormatDescription{};
    // Preserve the in-band sample-entry subtype (avc3 vs avc1) so routing selects the matching
    // registration; the VCN kernel context still receives the canonical 'avc1' FourCC.
    const FourCharCode subType = CMFormatDescriptionGetMediaSubType(fmt);
    out.codec = subType == 0x61766333u ? vt::Codec::Avc3 : vt::Codec::Avc1;
    out.inBandParameterSets = subType == 0x61766333u;
    switch (sps->profileIdc) {
    case 66:
        out.profile = vt::Profile::AvcBaseline;
        break;
    case 77:
        out.profile = vt::Profile::AvcMain;
        break;
    case 100:
        out.profile = vt::Profile::AvcHigh;
        break;
    default:
        return false;
    }
    out.codedWidth = codedWidth;
    out.codedHeight = codedHeight;
    out.displayWidth = codedWidth - cropLeft - cropRight;
    out.displayHeight = codedHeight - cropTop - cropBottom;
    out.cropLeft = cropLeft;
    out.cropTop = cropTop;
    out.bitDepth = static_cast<uint8_t>(8 + sps->bitDepthLumaMinus8);
    out.chromaFormat = 1;
    out.maxRefFrames = sps->maxNumRefFrames ? sps->maxNumRefFrames : 1u;
    out.nalLengthSize =
        (nalLength == 1 || nalLength == 2 || nalLength == 4) ? static_cast<uint8_t>(nalLength) : 4;
    out.fullRange = false;
    return out.valid();
}

bool hevcDescription(CMVideoFormatDescriptionRef fmt, vt::FormatDescription &out) {
    using phx_vcn::HevcParser;

    int nalLength = 0;
    size_t count = 0;
    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, nullptr, nullptr, &count,
                                                           &nalLength) != noErr ||
        count == 0)
        return false;

    HevcParser parser;
    const phx_vcn::HevcSps *sps = nullptr;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *nal = nullptr;
        size_t size = 0;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &nal, &size, nullptr,
                                                               nullptr) != noErr ||
            !nal || size < 2)
            continue;
        if (((nal[0] >> 1) & 0x3fu) != 33u)
            continue;
        const HevcParser::Result result = parser.parseNal(nal, size);
        if (!result.ok)
            continue;
        for (uint32_t id = 0; id < HevcParser::kMaxSps; id++) {
            if (parser.sps(id).valid) {
                sps = &parser.sps(id);
                break;
            }
        }
        if (sps)
            break;
    }
    if (!sps)
        return false;

    const uint32_t codedWidth = sps->picWidthInLumaSamples;
    const uint32_t codedHeight = sps->picHeightInLumaSamples;
    const uint32_t cropUnitX = 2;  // 4:2:0
    const uint32_t cropUnitY = 2;
    const uint32_t cropLeft = sps->conformanceWindowFlag ? sps->confWinLeftOffset * cropUnitX : 0u;
    const uint32_t cropRight =
        sps->conformanceWindowFlag ? sps->confWinRightOffset * cropUnitX : 0u;
    const uint32_t cropTop = sps->conformanceWindowFlag ? sps->confWinTopOffset * cropUnitY : 0u;
    const uint32_t cropBottom =
        sps->conformanceWindowFlag ? sps->confWinBottomOffset * cropUnitY : 0u;
    if (cropLeft + cropRight >= codedWidth || cropTop + cropBottom >= codedHeight)
        return false;

    out = vt::FormatDescription{};
    // Preserve the in-band sample-entry subtype (hev1 vs hvc1) so routing selects the matching
    // registration; the VCN kernel context still receives the canonical 'hvc1' FourCC.
    const FourCharCode subType = CMFormatDescriptionGetMediaSubType(fmt);
    out.codec = subType == 0x68657631u ? vt::Codec::Hev1 : vt::Codec::Hvc1;
    out.inBandParameterSets = subType == 0x68657631u;
    if (sps->generalProfileIdc == 1)
        out.profile = vt::Profile::HevcMain;
    else if (sps->generalProfileIdc == 2)
        out.profile = vt::Profile::HevcMain10;
    else
        return false;
    out.codedWidth = codedWidth;
    out.codedHeight = codedHeight;
    out.displayWidth = codedWidth - cropLeft - cropRight;
    out.displayHeight = codedHeight - cropTop - cropBottom;
    out.cropLeft = cropLeft;
    out.cropTop = cropTop;
    out.bitDepth = sps->maxBitDepth();
    out.chromaFormat = 1;
    // Exactly the HEVC decoder's own cap (min(max(buffering,1), H265_MAX_NUM_REF_PICS)).
    out.maxRefFrames =
        std::min<uint32_t>(std::max<uint32_t>(sps->spsMaxDecPicBufferingMinus1() + 1u, 1u),
                           phx_vcn_msg::kH265MaxRefPics);
    out.nalLengthSize =
        (nalLength == 1 || nalLength == 2 || nalLength == 4) ? static_cast<uint8_t>(nalLength) : 4;
    out.fullRange = false;
    return out.valid();
}

// Sample-description extension atoms (vpcC / av1C). CoreMedia stores them as a dictionary of
// four-character-code string -> CFData (or an array of CFData for multiple sample entries).
CFDataRef formatAtomData(CMVideoFormatDescriptionRef fmt, CFStringRef atomKey) {
    CFTypeRef value =
        CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (value && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
        CFTypeRef candidate = CFDictionaryGetValue(static_cast<CFDictionaryRef>(value), atomKey);
        if (candidate && CFGetTypeID(candidate) == CFArrayGetTypeID()) {
            CFArrayRef array = static_cast<CFArrayRef>(candidate);
            candidate = CFArrayGetCount(array) > 0 ? CFArrayGetValueAtIndex(array, 0) : nullptr;
        }
        if (candidate && CFGetTypeID(candidate) == CFDataGetTypeID())
            return static_cast<CFDataRef>(candidate);
    }
    // Some producers place the atom directly at the top level.
    value = CMFormatDescriptionGetExtension(fmt, atomKey);
    if (value && CFGetTypeID(value) == CFDataGetTypeID())
        return static_cast<CFDataRef>(value);
    return nullptr;
}

bool dimensionsFromFormat(CMVideoFormatDescriptionRef fmt, vt::FormatDescription &out) {
    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt);
    if (dims.width <= 0 || dims.height <= 0)
        return false;
    if ((dims.width & 1) != 0 || (dims.height & 1) != 0)
        return false;
    out.codedWidth = static_cast<uint32_t>(dims.width);
    out.codedHeight = static_cast<uint32_t>(dims.height);
    out.displayWidth = out.codedWidth;
    out.displayHeight = out.codedHeight;
    out.cropLeft = 0;
    out.cropTop = 0;
    out.chromaFormat = 1;
    out.maxRefFrames = 8;
    out.nalLengthSize = 0;
    return true;
}

// vpcC VPCodecConfigurationBox (ISO/IEC 14496-15): FullBox header, then profile, level, packed
// bitDepth/chromaSubsampling/videoFullRangeFlag, colour info, and codec initialization data.
bool vp9Description(CMVideoFormatDescriptionRef fmt, vt::FormatDescription &out) {
    CFDataRef atom = formatAtomData(fmt, CFSTR("vpcC"));
    if (!atom)
        return false;
    const CFIndex length = CFDataGetLength(atom);
    if (length < 12)
        return false;
    const uint8_t *bytes = CFDataGetBytePtr(atom);
    if (!bytes)
        return false;
    const uint8_t *body = bytes + 4;  // skip version + flags
    const CFIndex bodyLength = length - 4;
    if (bodyLength < 8)
        return false;
    const uint8_t profile = body[0];
    const uint8_t bitDepth = static_cast<uint8_t>(body[2] >> 4);
    const uint8_t chromaSubsampling = static_cast<uint8_t>((body[2] >> 1) & 0x7u);
    const bool fullRange = (body[2] & 1u) != 0;
    const uint16_t initSize = static_cast<uint16_t>((static_cast<uint16_t>(body[6]) << 8) | body[7]);
    if (static_cast<CFIndex>(initSize) > bodyLength - 8)
        return false;
    // VCN 4.0.2 decodes VP9 Profile 0 (8-bit 4:2:0) and Profile 2 (10-bit 4:2:0).
    if (profile == 0 && bitDepth == 8)
        out.profile = vt::Profile::Vp9Profile0;
    else if (profile == 2 && bitDepth == 10)
        out.profile = vt::Profile::Vp9Profile2;
    else
        return false;
    if (chromaSubsampling > 1)
        return false;
    vt::FormatDescription dims{};
    if (!dimensionsFromFormat(fmt, dims))
        return false;
    out.codec = vt::Codec::Vp9;
    out.codedWidth = dims.codedWidth;
    out.codedHeight = dims.codedHeight;
    out.displayWidth = dims.displayWidth;
    out.displayHeight = dims.displayHeight;
    out.cropLeft = 0;
    out.cropTop = 0;
    out.bitDepth = bitDepth;
    out.chromaFormat = 1;
    out.maxRefFrames = 8;
    out.nalLengthSize = 0;
    out.fullRange = fullRange;
    return out.valid();
}

// av1C AV1CodecConfigurationRecord: marker/version, seq_profile/level, packed bit-depth/mono/
// subsampling/chroma-sample-position, and presentation-delay flags.
bool av1Description(CMVideoFormatDescriptionRef fmt, vt::FormatDescription &out) {
    CFDataRef atom = formatAtomData(fmt, CFSTR("av1C"));
    if (!atom)
        return false;
    if (CFDataGetLength(atom) < 4)
        return false;
    const uint8_t *bytes = CFDataGetBytePtr(atom);
    if (!bytes)
        return false;
    if (bytes[0] != 0x81u)  // marker=1, version=1
        return false;
    // av1C byte 3: reserved(3)=0 | initial_presentation_delay_present(1) |
    // initial_presentation_delay_minus_one(4) when present, else reserved(4)=0.
    if ((bytes[3] & 0xe0u) != 0u)
        return false;
    if ((bytes[3] & 0x10u) == 0u && (bytes[3] & 0x0fu) != 0u)
        return false;
    const uint8_t seqProfile = static_cast<uint8_t>(bytes[1] >> 5);
    if (seqProfile != 0)
        return false;  // Main profile only (8-bit / 10-bit 4:2:0)
    const uint8_t flags = bytes[2];
    const bool highBitDepth = (flags & 0x40u) != 0;
    const bool twelveBit = (flags & 0x20u) != 0;
    const bool monochrome = (flags & 0x10u) != 0;
    const bool subsamplingX = (flags & 0x08u) != 0;
    const bool subsamplingY = (flags & 0x04u) != 0;
    const uint8_t chromaSamplePosition = static_cast<uint8_t>(flags & 0x03u);
    if (monochrome || !subsamplingX || !subsamplingY)
        return false;
    if (chromaSamplePosition == 3)
        return false;
    uint8_t bitDepth = 8;
    if (highBitDepth) {
        if (twelveBit)
            return false;
        bitDepth = 10;
    }
    vt::FormatDescription dims{};
    if (!dimensionsFromFormat(fmt, dims))
        return false;
    out.codec = vt::Codec::Av1;
    out.profile = vt::Profile::Av1Main;
    out.codedWidth = dims.codedWidth;
    out.codedHeight = dims.codedHeight;
    out.displayWidth = dims.displayWidth;
    out.displayHeight = dims.displayHeight;
    out.cropLeft = 0;
    out.cropTop = 0;
    out.bitDepth = bitDepth;
    out.chromaFormat = 1;
    out.maxRefFrames = 8;
    out.nalLengthSize = 0;
    out.fullRange = false;
    CFTypeRef fullRange =
        CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_FullRangeVideo);
    if (fullRange && CFGetTypeID(fullRange) == CFBooleanGetTypeID())
        out.fullRange = CFBooleanGetValue(static_cast<CFBooleanRef>(fullRange));
    return out.valid();
}

bool descriptionFromFormat(CMVideoFormatDescriptionRef fmt, FourCharCode codec,
                           vt::FormatDescription &out) {
    if (!fmt || CFGetTypeID(fmt) != CMFormatDescriptionGetTypeID())
        return false;
    if (codec == kCMVideoCodecType_H264)
        return h264Description(fmt, out);
    if (codec == kCMVideoCodecType_HEVC)
        return hevcDescription(fmt, out);
    if (codec == kCMVideoCodecType_VP9)
        return vp9Description(fmt, out);
    if (codec == kCMVideoCodecType_AV1)
        return av1Description(fmt, out);
    return false;
}

// Shared with phxvcnvt.m's PhxVcnVtProfileSupported: validates a VP9/AV1 format description.
extern "C" int PhxVcnVtVp9Av1FormatSupported(CMFormatDescriptionRef fmt) {
    if (!fmt || CFGetTypeID(fmt) != CMFormatDescriptionGetTypeID())
        return 0;
    vt::FormatDescription parsed{};
    const FourCharCode subtype = CMFormatDescriptionGetMediaSubType(fmt);
    if (subtype == kCMVideoCodecType_VP9)
        return vp9Description(fmt, parsed) ? 1 : 0;
    if (subtype == kCMVideoCodecType_AV1)
        return av1Description(fmt, parsed) ? 1 : 0;
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Output buffers
// ---------------------------------------------------------------------------------------------


CVPixelBufferRef createPixelBufferForOutput(const vt::PixelBufferPlan &plan) {
    const uint32_t cvFormat = vt::cvPixelFormatType(plan.format);
    if (cvFormat == 0)
        return nullptr;
    CFNumberRef format = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &cvFormat);
    int width = static_cast<int>(plan.codedWidth);
    int height = static_cast<int>(plan.codedHeight);
    CFNumberRef widthNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &width);
    CFNumberRef heightNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height);
    CFDictionaryRef iosurface = CFDictionaryCreate(
        kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
    const void *keys[] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey,
                          kCVPixelBufferHeightKey, kCVPixelBufferBytesPerRowAlignmentKey,
                          kCVPixelBufferIOSurfacePropertiesKey};
    const void *values[] = {format, widthNumber, heightNumber, nullptr, iosurface};
    const int alignment = 256;
    CFNumberRef alignmentNumber =
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &alignment);
    values[3] = alignmentNumber;
    CFDictionaryRef attributes = CFDictionaryCreate(
        kCFAllocatorDefault, keys, values, 5, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);

    CVPixelBufferRef pixelBuffer = nullptr;
    if (CVPixelBufferCreate(kCFAllocatorDefault, plan.codedWidth, plan.codedHeight, cvFormat,
                            attributes, &pixelBuffer) != kCVReturnSuccess)
        pixelBuffer = nullptr;

    CFRelease(attributes);
    CFRelease(alignmentNumber);
    CFRelease(iosurface);
    CFRelease(heightNumber);
    CFRelease(widthNumber);
    CFRelease(format);
    return pixelBuffer;
}

void attachCleanAperture(CVPixelBufferRef pixelBuffer, const vt::PixelBufferPlan &plan) {
    const double hOffset = static_cast<double>(plan.cropLeft) +
                           static_cast<double>(plan.displayWidth) / 2.0 -
                           static_cast<double>(plan.codedWidth) / 2.0;
    const double vOffset = static_cast<double>(plan.cropTop) +
                           static_cast<double>(plan.displayHeight) / 2.0 -
                           static_cast<double>(plan.codedHeight) / 2.0;
    const int width = static_cast<int>(plan.displayWidth);
    const int height = static_cast<int>(plan.displayHeight);
    CFNumberRef widthNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &width);
    CFNumberRef heightNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height);
    CFNumberRef horizontal =
        CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &hOffset);
    CFNumberRef vertical = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &vOffset);
    const void *keys[] = {kCVImageBufferCleanApertureWidthKey,
                          kCVImageBufferCleanApertureHeightKey,
                          kCVImageBufferCleanApertureHorizontalOffsetKey,
                          kCVImageBufferCleanApertureVerticalOffsetKey};
    const void *values[] = {widthNumber, heightNumber, horizontal, vertical};
    CFDictionaryRef aperture = CFDictionaryCreate(
        kCFAllocatorDefault, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
    CVBufferSetAttachment(pixelBuffer, kCVImageBufferCleanApertureKey, aperture,
                          kCVAttachmentMode_ShouldNotPropagate);
    CFRelease(aperture);
    CFRelease(vertical);
    CFRelease(horizontal);
    CFRelease(heightNumber);
    CFRelease(widthNumber);
}

// A buffer VT can hand to the client: the session's pool when its geometry fits, otherwise a
// fresh buffer with the planned layout. The routing backend no longer reuses one buffer per decode:
// the plugin acquires the destination first, decodes straight into its locked planes via
// Session::decodeTo, then publishes the clean aperture and emits it. That removes the intermediate
// full-frame OutputFrame::storage copy from the VT path.
CVPixelBufferRef acquireOutputBuffer(DecoderState *state, const vt::PixelBufferPlan &plan) {
    const uint32_t cvFormat = vt::cvPixelFormatType(plan.format);
    CVPixelBufferRef pixelBuffer = nullptr;

    CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(state->vtSession);
    const bool fromPool = pool != nullptr;
    if (pool) {
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pixelBuffer) !=
                kCVReturnSuccess ||
            !pixelBuffer)
            pixelBuffer = nullptr;
        if (pixelBuffer &&
            (CVPixelBufferGetPixelFormatType(pixelBuffer) != cvFormat ||
             CVPixelBufferGetWidth(pixelBuffer) < plan.codedWidth ||
             CVPixelBufferGetHeight(pixelBuffer) < plan.codedHeight)) {
            CVPixelBufferRelease(pixelBuffer);
            pixelBuffer = nullptr;
        }
    }
    if (!pixelBuffer)
        pixelBuffer = createPixelBufferForOutput(plan);
    if (pixelBuffer && getenv("PHXVCNVT_DEBUG")) {
        fprintf(stderr, "acquire buffer %p pool=%d coded=%ux%u display=%ux%u\n", (void *)pixelBuffer,
                fromPool, plan.codedWidth, plan.codedHeight, plan.displayWidth, plan.displayHeight);
    }
    return pixelBuffer;
}

void attachColorAttachments(CVPixelBufferRef pixelBuffer, CMFormatDescriptionRef fmt) {
    if (!pixelBuffer || !fmt)
        return;
    struct ColorPair {
        CFStringRef cmKey;
        CFStringRef cvKey;
    };
    const ColorPair pairs[3] = {
        {kCMFormatDescriptionExtension_ColorPrimaries, kCVImageBufferColorPrimariesKey},
        {kCMFormatDescriptionExtension_TransferFunction, kCVImageBufferTransferFunctionKey},
        {kCMFormatDescriptionExtension_YCbCrMatrix, kCVImageBufferYCbCrMatrixKey},
    };
    for (const auto &p : pairs) {
        CFTypeRef existing = CVBufferCopyAttachment(pixelBuffer, p.cvKey, nullptr);
        if (existing) {
            CFRelease(existing);
            continue;
        }
        CFTypeRef val = CMFormatDescriptionGetExtension(fmt, p.cmKey);
        if (val)
            CVBufferSetAttachment(pixelBuffer, p.cvKey, val, kCVAttachmentMode_ShouldPropagate);
    }
}

void finishOutputBuffer(DecoderState *state, CVPixelBufferRef pixelBuffer,
                        const vt::PixelBufferPlan &plan) {
    attachCleanAperture(pixelBuffer, plan);
    attachColorAttachments(pixelBuffer, state->format);
    if (getenv("PHXVCNVT_DEBUG")) {
        CFDictionaryRef aperture = (CFDictionaryRef)CVBufferCopyAttachment(
            pixelBuffer, kCVImageBufferCleanApertureKey, NULL);
        CFDictionaryRef destination =
            VTDecoderSessionGetDestinationPixelBufferAttributes(state->vtSession);
        const Boolean compatible =
            destination ? CVPixelBufferIsCompatibleWithAttributes(pixelBuffer, destination) : 0;
        CFStringRef destinationText =
            destination ? CFCopyDescription(destination) : CFStringCreateWithCString(
                                                               kCFAllocatorDefault, "(none)",
                                                               kCFStringEncodingUTF8);
        char text[1024] = {0};
        if (destinationText) {
            CFStringGetCString(destinationText, text, sizeof(text), kCFStringEncodingUTF8);
            CFRelease(destinationText);
        }
        for (char *c = text; *c; c++)
            if (*c == '\n')
                *c = ' ';
        fprintf(stderr,
                "emit buffer %p aperture=%p coded=%ux%u display=%ux%u requested=0x%08x "
                "compatible=%d surface=%p attrs: %s\n",
                (void *)pixelBuffer, (void *)aperture, plan.codedWidth, plan.codedHeight,
                plan.displayWidth, plan.displayHeight, state->requestedPixelFormat, (int)compatible,
                (void *)CVPixelBufferGetIOSurface(pixelBuffer), text);
        if (aperture)
            CFRelease(aperture);
    }
}

// ---------------------------------------------------------------------------------------------
// Frame-token completion
// ---------------------------------------------------------------------------------------------

// Complete one frame token exactly once. VideoToolbox keeps a frame pending until
// VTDecoderSessionEmitDecodedFrame resolves it; returning an error from decodeFrame alone leaves
// VTDecompressionSessionWaitForAsynchronousFrames/Invalidate blocked forever (live acceptance
// D4). The pending set makes the emission idempotent: a token that is not awaiting a result is
// silently ignored instead of being completed twice. Call with state->lock held.
void emitFrameLocked(DecoderState *state, VTVideoDecoderFrame frame, OSStatus status,
                     VTDecodeInfoFlags flags, CVImageBufferRef imageBuffer) {
    if (!frame || !state->vtSession)
        return;
    std::vector<VTVideoDecoderFrame> &pending = state->pendingFrames;
    const auto it = std::find(pending.begin(), pending.end(), frame);
    if (it == pending.end())
        return;
    pending.erase(it);
    (void)VTDecoderSessionEmitDecodedFrame(state->vtSession, frame, status, flags, imageBuffer);
}

// Fail every accepted frame that has not produced a result. decodeFrame emits synchronously on
// every path, so this is a teardown safety net: finish/invalidate must never leave a token
// pending even if a frame was accepted but the decode path unwound.
void failPendingFramesLocked(DecoderState *state, OSStatus status) {
    std::vector<VTVideoDecoderFrame> pending;
    pending.swap(state->pendingFrames);
    if (!state->vtSession)
        return;
    for (VTVideoDecoderFrame frame : pending)
        (void)VTDecoderSessionEmitDecodedFrame(state->vtSession, frame, status, 0, nullptr);
}

// ---------------------------------------------------------------------------------------------
// VTVideoDecoder callbacks
// ---------------------------------------------------------------------------------------------

OSStatus decoderStartSession(VTVideoDecoderRef object, VTVideoDecoderSession session,
                             CMVideoFormatDescriptionRef fmt) {
    DecoderState *state = stateOf(reinterpret_cast<CMBaseObjectRef>(object));
    if (!state || !session || !fmt)
        return kVTVideoDecoderBadDataErr;

    std::lock_guard<Mutex> guard(state->lock);
    if (!PhxVcnVtProfileSupported(fmt))
        return kVTVideoDecoderUnsupportedDataFormatErr;

    vt::FormatDescription description{};
    if (!descriptionFromFormat(fmt, state->codec, description))
        return kVTVideoDecoderUnsupportedDataFormatErr;

    // Fail closed before touching the previous session when the stream cannot fit the coherent
    // pool: VideoToolbox can then fall back to software instead of seeing a create failure on the
    // first frame. Production reads the live pool from the kernel; tests with an injected opener
    // use its reported budget, and mock transport mode plans against the max 128 MiB arena.
    {
        uint32_t codecFourcc = PHXN_VCN_CODEC_AVC1;
        if (state->codec == kCMVideoCodecType_HEVC)
            codecFourcc = PHXN_VCN_CODEC_HVC1;
        else if (state->codec == kCMVideoCodecType_VP9)
            codecFourcc = PHXN_VCN_CODEC_VP9;
        else if (state->codec == kCMVideoCodecType_AV1)
            codecFourcc = PHXN_VCN_CODEC_AV1;
        uint64_t poolBytes = state->realOpener ? state->realOpener->coherentPoolBytes()
                                               : static_cast<uint64_t>(PHXN_VCN_MAX_MC_ARENA);
        if (poolBytes < (1ull << 20) || poolBytes > PHXN_VCN_MAX_MC_ARENA)
            poolBytes = PHXN_VCN_MAX_MC_ARENA;
        uint32_t refs = description.maxRefFrames ? description.maxRefFrames : 1u;
        if (state->codec == kCMVideoCodecType_VP9 || state->codec == kCMVideoCodecType_AV1)
            refs = 8u;
        if (refs > phx_vcn::kCoherentMaxRefs)
            refs = phx_vcn::kCoherentMaxRefs;
        const bool dynamic = state->realOpener != nullptr &&
                             state->realOpener->gpuVmBoAvailable() &&
                             phx_vcn::gpuVmModeEnvAllowed();
        if (dynamic) {
            // Stage 2 dynamic per-BO GPUVM: accept 4K Main10 refs=3..8 and 4K VP9/AV1 against the
            // dynamic quotas/live pool instead of the 128 MiB coherent ceiling.
            if (phx_vcn::gpuVmDpbSlotsForStream(codecFourcc, description.codedWidth,
                                                description.codedHeight, description.bitDepth,
                                                refs, state->realOpener->gpuVmPoolBytes()) == 0)
                return kVTVideoDecoderUnsupportedDataFormatErr;
        } else if (phx_vcn::coherentDpbSlotsForStream(codecFourcc, description.codedWidth,
                                                      description.codedHeight, description.bitDepth,
                                                      refs, poolBytes) == 0) {
            return kVTVideoDecoderUnsupportedDataFormatErr;
        }
    }

    // A reconfigure must not strand a token accepted by the previous generation.
    failPendingFramesLocked(state, kVTVideoDecoderMalfunctionErr);
    if (state->session) {
        (void)state->session->close();
        state->session.reset();
    }
    if (state->format)
        CFRelease(state->format);
    state->format = static_cast<CMVideoFormatDescriptionRef>(CFRetain(fmt));
    state->vtSession = session;
    state->started = false;

    state->session = std::make_unique<vt::Session>(*state->registry);
    const int rc = state->session->create(description);
    if (rc != 0) {
        state->session.reset();
        return kVTVideoDecoderMalfunctionErr;
    }
    state->description = description;
    state->started = true;

    // Tell VideoToolbox what this decoder produces. The client's destination attributes are read
    // first so a matching request can be honoured; the size stays the coded size, the SPS crop
    // travels as the clean aperture.
    const uint32_t cvFormat = vt::cvPixelFormatType(state->session->plan().format);
    if (cvFormat != 0) {
        int width = static_cast<int>(description.codedWidth);
        int height = static_cast<int>(description.codedHeight);
        int formatValue = static_cast<int>(cvFormat);
        const int rowAlignment = 256;
        CFNumberRef formatNumber =
            CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &formatValue);
        CFNumberRef widthNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &width);
        CFNumberRef heightNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height);
        CFNumberRef rowAlignNumber =
            CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &rowAlignment);
        CFDictionaryRef iosurface = CFDictionaryCreate(
            kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        const void *keys[] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey,
                              kCVPixelBufferHeightKey, kCVPixelBufferBytesPerRowAlignmentKey,
                              kCVPixelBufferIOSurfacePropertiesKey,
                              kCVPixelBufferMetalCompatibilityKey};
        const void *values[] = {formatNumber, widthNumber, heightNumber, rowAlignNumber,
                                iosurface, kCFBooleanTrue};
        CFDictionaryRef attributes = CFDictionaryCreate(
            kCFAllocatorDefault, keys, values, 6, &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        (void)VTDecoderSessionSetPixelBufferAttributes(session, attributes);
        CFRelease(attributes);
        CFRelease(iosurface);
        CFRelease(rowAlignNumber);
        CFRelease(heightNumber);
        CFRelease(widthNumber);
        CFRelease(formatNumber);
    }

    // Remember what the client asked for. The decoder always produces the routed natural format
    // (NV12 for <=8-bit, P010 for 10-bit); when the destination names the same format VT can pass
    // the buffer through, otherwise it converts inside EmitDecodedFrame.
    state->requestedPixelFormat = 0;
    CFDictionaryRef destination = VTDecoderSessionGetDestinationPixelBufferAttributes(session);
    if (destination) {
        CFNumberRef requested = (CFNumberRef)CFDictionaryGetValue(
            destination, kCVPixelBufferPixelFormatTypeKey);
        int value = 0;
        if (requested && CFGetTypeID(requested) == CFNumberGetTypeID() &&
            CFNumberGetValue(requested, kCFNumberSInt32Type, &value))
            state->requestedPixelFormat = static_cast<uint32_t>(value);
    }
    return noErr;
}

uint64_t samplePresentationTime(CMSampleBufferRef sampleBuffer) {
    const CMTime time = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
    if (!CMTIME_IS_VALID(time) || time.timescale <= 0 || time.value < 0)
        return 0;
    const long double milliseconds =
        static_cast<long double>(time.value) * 1000.0L / static_cast<long double>(time.timescale);
    return static_cast<uint64_t>(llroundl(milliseconds));
}

bool sampleIsKeyframe(CMSampleBufferRef sampleBuffer) {
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (!attachments || CFArrayGetCount(attachments) == 0)
        return true;
    CFDictionaryRef attachment =
        static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
    return attachment && !CFDictionaryContainsKey(attachment, kCMSampleAttachmentKey_NotSync);
}

void appendLengthPrefixed4(std::vector<uint8_t> &out, const uint8_t *nal, size_t size) {
    if (!nal || size == 0 || size > 0xFFFFFFFFu)
        return;
    const uint32_t len = static_cast<uint32_t>(size);
    out.push_back(static_cast<uint8_t>(len >> 24));
    out.push_back(static_cast<uint8_t>(len >> 16));
    out.push_back(static_cast<uint8_t>(len >> 8));
    out.push_back(static_cast<uint8_t>(len));
    out.insert(out.end(), nal, nal + size);
}

// The VCN decoders parse SPS/PPS from the elementary stream. VT keeps them in the format
// description, so prepend them to every access unit (in-band, 4-byte length prefixes).
bool appendParameterSets(CMVideoFormatDescriptionRef fmt, FourCharCode codec,
                         std::vector<uint8_t> &out) {
    int nalLength = 0;
    size_t count = 0;
    if (codec == kCMVideoCodecType_H264) {
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, nullptr, nullptr, &count,
                                                               &nalLength) != noErr ||
            count == 0)
            return false;
        for (size_t i = 0; i < count; i++) {
            const uint8_t *nal = nullptr;
            size_t size = 0;
            if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &nal, &size, nullptr,
                                                                   nullptr) == noErr)
                appendLengthPrefixed4(out, nal, size);
        }
        return true;
    }
    if (codec == kCMVideoCodecType_HEVC) {
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, nullptr, nullptr, &count,
                                                               &nalLength) != noErr ||
            count == 0)
            return false;
        for (size_t i = 0; i < count; i++) {
            const uint8_t *nal = nullptr;
            size_t size = 0;
            if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &nal, &size, nullptr,
                                                                   nullptr) == noErr)
                appendLengthPrefixed4(out, nal, size);
        }
        return true;
    }
    return false;
}

// Re-emit length-prefixed NAL units with 4-byte prefixes, whatever the sample's prefix width.
void appendSampleNals(std::vector<uint8_t> &out, const uint8_t *data, size_t size,
                      uint32_t lengthSize) {
    if (!data || size == 0)
        return;
    if (lengthSize == 4) {
        out.insert(out.end(), data, data + size);
        return;
    }
    if (lengthSize != 1 && lengthSize != 2)
        lengthSize = 4;
    size_t off = 0;
    while (off + lengthSize <= size) {
        uint32_t nalSize = 0;
        for (uint32_t i = 0; i < lengthSize; i++)
            nalSize = (nalSize << 8) | data[off + i];
        off += lengthSize;
        if (nalSize == 0 || off + nalSize > size)
            break;
        appendLengthPrefixed4(out, data + off, nalSize);
        off += nalSize;
    }
}

OSStatus decoderDecodeFrame(VTVideoDecoderRef object, VTVideoDecoderFrame frame,
                            CMSampleBufferRef sampleBuffer, VTDecodeFrameFlags flags,
                            VTDecodeInfoFlags *infoFlags) {
    (void)flags;
    if (infoFlags)
        *infoFlags = 0;

    DecoderState *state = stateOf(reinterpret_cast<CMBaseObjectRef>(object));
    if (!state)
        return kVTVideoDecoderBadDataErr;

    std::lock_guard<Mutex> guard(state->lock);
    if (frame)
        state->pendingFrames.push_back(frame);

    // Every accepted frame leaves through exactly one emission. The status travels to the
    // client's output callback (with a NULL image); the decoder returns noErr so VideoToolbox
    // treats the frame as completed rather than waiting for an emission that will never come.
    const auto fail = [&](OSStatus status) {
        emitFrameLocked(state, frame, status, 0, nullptr);
        return noErr;
    };

    if (!sampleBuffer)
        return fail(kVTVideoDecoderBadDataErr);
    if (!state->started || !state->session || state->session->state() != vt::SessionState::Ready)
        return fail(kVTVideoDecoderMalfunctionErr);

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (!block)
        return fail(kVTVideoDecoderBadDataErr);
    const size_t length = CMBlockBufferGetDataLength(block);
    if (length == 0)
        return fail(kVTVideoDecoderBadDataErr);

    const uint8_t *raw = nullptr;
    std::vector<uint8_t> owned;
    size_t contiguous = 0;
    char *pointer = nullptr;
    if (CMBlockBufferGetDataPointer(block, 0, &contiguous, nullptr, &pointer) == noErr && pointer &&
        contiguous >= length) {
        raw = reinterpret_cast<const uint8_t *>(pointer);
    } else {
        owned.resize(length);
        if (CMBlockBufferCopyDataBytes(block, 0, length, owned.data()) != noErr)
            return fail(kVTVideoDecoderBadDataErr);
        raw = owned.data();
    }

    // VideoToolbox keeps SPS/PPS in the format description; the H.264/HEVC decoders need them
    // in-band. VP9 frames and AV1 temporal units are raw bitstreams and pass through unchanged.
    std::vector<uint8_t> bytes;
    const uint8_t *payload = raw;
    size_t payloadSize = length;
    if (state->codec == kCMVideoCodecType_H264 || state->codec == kCMVideoCodecType_HEVC) {
        bytes.reserve(length + 256);
        (void)appendParameterSets(state->format, state->codec, bytes);
        appendSampleNals(bytes, raw, length, state->description.nalLengthSize);
        payload = bytes.data();
        payloadSize = bytes.size();
    }
    if (!payload || payloadSize == 0)
        return fail(kVTVideoDecoderBadDataErr);

    // Acquire and lock the destination CVPixelBuffer before decoding so real-mode backends write
    // the VCN surface planes directly into it (zero intermediate frame allocation/copy).
    const vt::PixelBufferPlan &plan = state->session->plan();
    CVPixelBufferRef pixelBuffer = acquireOutputBuffer(state, plan);
    if (!pixelBuffer)
        return fail(kVTVideoDecoderMalfunctionErr);

    if (CVPixelBufferLockBaseAddress(pixelBuffer, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(pixelBuffer);
        return fail(kVTVideoDecoderMalfunctionErr);
    }
    vt::OutputSink sink{};
    sink.luma = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 0));
    sink.lumaStride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 0);
    sink.lumaRows = CVPixelBufferGetHeightOfPlane(pixelBuffer, 0);
    sink.chroma = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 1));
    sink.chromaStride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 1);
    sink.chromaRows = CVPixelBufferGetHeightOfPlane(pixelBuffer, 1);
    sink.pixelFormat = CVPixelBufferGetPixelFormatType(pixelBuffer);
    sink.planeCount = static_cast<uint32_t>(CVPixelBufferGetPlaneCount(pixelBuffer));
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixelBuffer);
    if (surface) {
        sink.isIOSurfaceBacked = true;
        sink.backingSize = static_cast<uint64_t>(IOSurfaceGetAllocSize(surface));
    }
    sink.isLinear = true;
    sink.cpuCoherent = true;
    if (!sink.valid()) {
        CVPixelBufferUnlockBaseAddress(pixelBuffer, 0);
        CVPixelBufferRelease(pixelBuffer);
        return fail(kVTVideoDecoderMalfunctionErr);
    }

    // A malformed/truncated access unit is rejected by the backend before any VCN submission
    // (-EINVAL); surface it as bad data rather than a decoder malfunction.
    const int rc = state->session->decodeTo(payload, payloadSize,
                                            samplePresentationTime(sampleBuffer),
                                            sampleIsKeyframe(sampleBuffer), sink);
    CVPixelBufferUnlockBaseAddress(pixelBuffer, 0);
    if (rc != 0) {
        CVPixelBufferRelease(pixelBuffer);
        return fail(rc == -EINVAL ? kVTVideoDecoderBadDataErr : kVTVideoDecoderMalfunctionErr);
    }

    vt::OutputFrame output;
    if (!state->session->popFrame(output)) {
        // A decoder may legally produce nothing for one input; VT's contract is an explicit drop.
        CVPixelBufferRelease(pixelBuffer);
        emitFrameLocked(state, frame, noErr, kVTDecodeInfo_FrameDropped, nullptr);
        return noErr;
    }

    finishOutputBuffer(state, pixelBuffer, output.plan);
    emitFrameLocked(state, frame, noErr, 0, pixelBuffer);
    CVPixelBufferRelease(pixelBuffer);
    return noErr;
}

OSStatus decoderCopySupportedProperties(VTVideoDecoderRef object, CFDictionaryRef *out) {
    (void)object;
    if (!out)
        return kCMBaseObjectError_ValueNotAvailable;
    const void *booleanKeys[] = {kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey};
    const void *booleanValues[] = {kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly};
    CFDictionaryRef boolean = CFDictionaryCreate(
        kCFAllocatorDefault, booleanKeys, booleanValues, 2, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
    const void *keys[] = {kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder};
    const void *values[] = {boolean};
    *out = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                              &kCFTypeDictionaryKeyCallBacks,
                              &kCFTypeDictionaryValueCallBacks);
    CFRelease(boolean);
    return *out ? noErr : kCMBaseObjectError_ValueNotAvailable;
}

OSStatus decoderSetProperties(VTVideoDecoderRef object, CFDictionaryRef properties) {
    (void)object;
    (void)properties;
    return noErr;
}

OSStatus decoderCopySerializableProperties(VTVideoDecoderRef object, CFAllocatorRef allocator,
                                           CFDictionaryRef *out) {
    (void)object;
    (void)allocator;
    if (!out)
        return kCMBaseObjectError_ValueNotAvailable;
    *out = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
                              &kCFTypeDictionaryKeyCallBacks,
                              &kCFTypeDictionaryValueCallBacks);
    return *out ? noErr : kCMBaseObjectError_ValueNotAvailable;
}

Boolean decoderCanAcceptFormat(VTVideoDecoderRef object, CMFormatDescriptionRef format) {
    DecoderState *state = stateOf(reinterpret_cast<CMBaseObjectRef>(object));
    if (!state || !format)
        return false;
    std::lock_guard<Mutex> guard(state->lock);
    if (!state->started)
        return false;
    vt::FormatDescription next{};
    if (!descriptionFromFormat(reinterpret_cast<CMVideoFormatDescriptionRef>(format),
                               state->codec, next))
        return false;
    // Same geometry, profile and depth: the configured backend can keep decoding. Anything else
    // must restart the session (new coded size or pixel format).
    const vt::FormatDescription &current = state->description;
    return next.codec == current.codec && next.profile == current.profile &&
           next.codedWidth == current.codedWidth && next.codedHeight == current.codedHeight &&
           next.displayWidth == current.displayWidth &&
           next.displayHeight == current.displayHeight && next.cropLeft == current.cropLeft &&
           next.cropTop == current.cropTop && next.bitDepth == current.bitDepth;
}

OSStatus decoderFinishDelayedFrames(VTVideoDecoderRef object) {
    DecoderState *state = stateOf(reinterpret_cast<CMBaseObjectRef>(object));
    if (!state)
        return noErr;
    std::lock_guard<Mutex> guard(state->lock);
    if (!state->started || !state->session) {
        failPendingFramesLocked(state, kVTVideoDecoderMalfunctionErr);
        return noErr;
    }
    // The routing session decodes synchronously, so finish means "start a new generation": queued
    // output is dropped and anything from before the flush cannot be delivered again. Any token
    // still accepted-but-unemitted (a teardown race) must fail here so VT's flush returns.
    const int rc = state->session->seek();
    failPendingFramesLocked(state, kVTVideoDecoderMalfunctionErr);
    return rc == 0 ? noErr : kVTVideoDecoderMalfunctionErr;
}

// ---- CMBaseObject -----------------------------------------------------------------------------

OSStatus baseInvalidate(CMBaseObjectRef object) {
    DecoderState *state = stateOf(object);
    if (!state)
        return noErr;
    std::lock_guard<Mutex> guard(state->lock);
    // Invalidate must never strand a frame token: VideoToolbox would block forever waiting for it.
    failPendingFramesLocked(state, kVTVideoDecoderMalfunctionErr);
    if (state->session) {
        (void)state->session->close();
        state->session.reset();
    }
    if (state->format) {
        CFRelease(state->format);
        state->format = nullptr;
    }
    state->vtSession = nullptr;
    state->started = false;
    return noErr;
}

void baseFinalize(CMBaseObjectRef object) {
    DecoderState *state = stateOf(object);
    if (!state)
        return;
    (void)baseInvalidate(object);
    delete state;
    *static_cast<DecoderState **>(CMBaseObjectGetDerivedStorage(object)) = nullptr;
    gLiveDecoders.fetch_sub(1, std::memory_order_acq_rel);
}

CFStringRef baseCopyDebugDescription(CMBaseObjectRef object) {
    (void)object;
    return CFStringCreateWithCString(kCFAllocatorDefault, "libphxvcnvt VCN decoder",
                                     kCFStringEncodingUTF8);
}

Boolean baseEqual(CMBaseObjectRef first, CMBaseObjectRef second) {
    return first == second;
}

OSStatus baseCopyProperty(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator,
                          void *out) {
    (void)object;
    (void)allocator;
    if (!out)
        return kCMBaseObjectError_ValueNotAvailable;
    if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
        *static_cast<CFTypeRef *>(out) = kCFBooleanTrue;
        return noErr;
    }
    return kCMBaseObjectError_ValueNotAvailable;
}

OSStatus baseSetProperty(CMBaseObjectRef object, CFStringRef key, CFTypeRef value) {
    (void)object;
    (void)key;
    (void)value;
    return noErr;
}

OSStatus baseNotificationBarrier(CMBaseObjectRef object) {
    (void)object;
    return noErr;
}

// CoreMedia packs CMBaseClass to 4 bytes, so its pointers land at 12 + 8n. Holding the class 4
// bytes into an 8-byte-aligned wrapper puts every pointer on an 8-byte boundary, which the linker
// needs to bind them with chained fixups. VTVideoDecoderClass is packed the same way (4 + 8n).
struct AlignedBaseClass {
    uint32_t pad;
    CMBaseClass value;
} __attribute__((aligned(8)));

struct AlignedDecoderClass {
    uint32_t pad;
    VTVideoDecoderClass value;
} __attribute__((aligned(8)));

AlignedBaseClass gBaseClass = {
    0,
    {
        1,                                         // version
        sizeof(DecoderState *),                    // derivedStorageSize
        baseEqual,                                 // equal
        baseInvalidate,                            // invalidate
        baseFinalize,                              // finalize
        baseCopyDebugDescription,                  // copyDebugDescription
        baseCopyProperty,                          // copyProperty
        baseSetProperty,                           // setProperty
        baseNotificationBarrier,                   // notificationBarrier
        nullptr,                                   // protocolTable
    },
};

const AlignedDecoderClass gDecoderClass = {
    0,
    {
        1,                                // version
        decoderStartSession,              // startSession
        decoderDecodeFrame,               // decodeFrame
        decoderCopySupportedProperties,   // copySupportedPropertyDictionary
        decoderSetProperties,             // setProperties
        decoderCopySerializableProperties,// copySerializableProperties
        decoderCanAcceptFormat,           // canAcceptFormatDescription
        decoderFinishDelayedFrames,       // finishDelayedFrames
        nullptr,                          // reserved7
        nullptr,                          // reserved8
        nullptr,                          // reserved9
    },
};

const VTVideoDecoderVTable gDecoderVTable = {
    {nullptr, &gBaseClass.value},
    &gDecoderClass.value,
};

} // namespace

// ---------------------------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------------------------

extern "C" OSStatus PhxVcnVtCreateInstance(FourCharCode codecType, CFAllocatorRef allocator,
                                           void **instanceOut) {
    if (!instanceOut)
        return kVTVideoDecoderBadDataErr;
    *instanceOut = nullptr;

    FourCharCode codec = codecType;
    if (codec == 0x61766333u)  // 'avc3'
        codec = kCMVideoCodecType_H264;
    else if (codec == 0x68657631u)  // 'hev1'
        codec = kCMVideoCodecType_HEVC;
    if (codec == kCMVideoCodecType_VP9) {
        if (PhxVcnVtVp9Disabled())
            return kVTCouldNotFindVideoDecoderErr;
    } else if (codec == kCMVideoCodecType_AV1) {
        if (PhxVcnVtAv1Disabled())
            return kVTCouldNotFindVideoDecoderErr;
    } else if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC) {
        return kVTCouldNotFindVideoDecoderErr;
    }

    VcnTransport *transport = gInjectedTransport.load(std::memory_order_acquire);
    vt::RealTransportOpener *realOpener = gInjectedRealOpener.load(std::memory_order_acquire);
    if (!transport && !realOpener) {
        // Production: probe the kernel user client (fail closed if the gate is off or the live
        // kext has no VCN). VideoToolbox then falls back to Apple's decoder.
        if (phx_vcn::realModeEnabled() && phx_vcn::probeUserClientAbi())
            realOpener = &gProductionRealOpener;
    }
    if (!transport && !realOpener)
        return kVTCouldNotFindVideoDecoderErr;

    auto *state = new (std::nothrow) DecoderState();
    if (!state)
        return kVTVideoDecoderMalfunctionErr;
    state->codec = codec;
    state->transport = transport;
    state->realOpener = realOpener;
    state->registry = std::make_unique<vt::Registry>();
    vt::BackendFactory factory;
    if (transport) {
        VcnTransport *captured = transport;
        factory = [captured]() -> std::unique_ptr<vt::Backend> {
            return std::make_unique<vt::CvPixelBufferBackend>(*captured);
        };
    } else {
        vt::RealTransportOpener *captured = realOpener;
        factory = [captured]() -> std::unique_ptr<vt::Backend> {
            return std::make_unique<vt::CvPixelBufferBackend>(*captured);
        };
    }
    if (!vt::addVcnDecoderSet(*state->registry, factory)) {
        delete state;
        return kVTVideoDecoderMalfunctionErr;
    }

    CMBaseObjectRef object = nullptr;
    const OSStatus status = CMDerivedObjectCreate(allocator, &gDecoderVTable.base,
                                                  VTVideoDecoderGetClassID(), &object);
    if (status != noErr || !object) {
        delete state;
        return status != noErr ? status : kVTVideoDecoderMalfunctionErr;
    }
    *static_cast<DecoderState **>(CMBaseObjectGetDerivedStorage(object)) = state;
    gLiveDecoders.fetch_add(1, std::memory_order_acq_rel);
    *instanceOut = reinterpret_cast<void *>(object);
    return noErr;
}

extern "C" void PhxVcnVtSetTestTransport(void *transport) {
    gInjectedTransport.store(static_cast<VcnTransport *>(transport), std::memory_order_release);
}

// Not exported from the dylib (-fvisibility=hidden): source-linked tests use it to run the real
// decode path over a fake kernel.
extern "C" void PhxVcnVtSetTestRealOpener(void *opener) {
    gInjectedRealOpener.store(static_cast<vt::RealTransportOpener *>(opener),
                              std::memory_order_release);
}

extern "C" int PhxVcnVtDecoderAbiAvailable(void) {
    if (gInjectedTransport.load(std::memory_order_acquire))
        return 1;
    if (gInjectedRealOpener.load(std::memory_order_acquire))
        return 1;
    return (phx_vcn::realModeEnabled() && phx_vcn::probeUserClientAbi()) ? 1 : 0;
}

extern "C" int PhxVcnVtLiveDecoderObjects(void) {
    return gLiveDecoders.load(std::memory_order_acquire);
}
