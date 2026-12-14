//
//  test_phx_vcn_vt_session.mm — VideoToolbox end to end through libphxvcnvt.
//
//  The dylib is loaded in-process, registered through the private VTRegisterVideoDecoderWithInfo(),
//  and a MockVcnTransport is injected with PhxVcnVtSetTestTransport(). Real VTDecompressionSessions
//  are created with EnableHardwareAcceleratedVideoDecoder, and real VTDecompressionSessionDecodeFrame
//  calls drive the plug-in's decodeFrame. The test checks what the VT output callback receives:
//  pixel format ('420v' / 'x420'), coded dimensions, clean aperture, PTS, and the deterministic
//  pixel pattern the mock transport produced. The mock's totalDecodedFrames() must stay 1:1 with
//  the frames the callback delivered.
//
//  Run with --fail-closed (a separate process, before any transport is injected) to prove the
//  factory declines and VideoToolbox falls back cleanly when the M2 user client is absent.
//
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <chrono>
#include <mutex>
#include <vector>

#include "vcn/phx_vcn_transport.h"
#include "vcn/phx_vt_routing.h"

using namespace phx_vcn;
using namespace phx_vcn::vt;

namespace {

// ---- dylib surface ------------------------------------------------------------------------

typedef int (*RegisterFn)(int);
typedef int (*AbiFn)(void);
typedef void (*SetTransportFn)(void *);
typedef uint32_t (*CallsFn)(uint32_t);
typedef uint32_t (*SupportedCallsFn)(void);
typedef const char *(*ReasonFn)(void);
typedef int (*LiveFn)(void);

RegisterFn gRegister = nullptr;
AbiFn gAbiAvailable = nullptr;
SetTransportFn gSetTransport = nullptr;
CallsFn gFactoryCalls = nullptr;
SupportedCallsFn gSupportedCalls = nullptr;
ReasonFn gDeclineReason = nullptr;
LiveFn gLiveDecoders = nullptr;

MockVcnTransport *gTransport = nullptr;

bool loadProvider(const char *path) {
    void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        fprintf(stderr, "dlopen(%s) failed: %s\n", path, dlerror());
        return false;
    }
    gRegister = (RegisterFn)dlsym(handle, "NMXVT_Register");
    gAbiAvailable = (AbiFn)dlsym(handle, "PhxVcnVtDecoderAbiAvailable");
    gSetTransport = (SetTransportFn)dlsym(handle, "PhxVcnVtSetTestTransport");
    gFactoryCalls = (CallsFn)dlsym(handle, "PhxVcnVtFactoryCalls");
    gSupportedCalls = (SupportedCallsFn)dlsym(handle, "PhxVcnVtSupportedCodecCalls");
    gDeclineReason = (ReasonFn)dlsym(handle, "PhxVcnVtLastDeclineReason");
    gLiveDecoders = (LiveFn)dlsym(handle, "PhxVcnVtLiveDecoderObjects");
    return gRegister && gAbiAvailable && gSetTransport && gFactoryCalls && gSupportedCalls &&
           gDeclineReason && gLiveDecoders;
}

// ---- parameter-set builders ----------------------------------------------------------------

struct BitWriter {
    uint8_t bytes[512];
    size_t bitPos;
};

void bwPut(BitWriter &w, uint32_t value, unsigned bits) {
    for (unsigned i = 0; i < bits; i++) {
        const unsigned bit = (value >> (bits - 1 - i)) & 1u;
        const size_t byte = w.bitPos >> 3;
        const unsigned shift = 7u - (unsigned)(w.bitPos & 7u);
        if (bit)
            w.bytes[byte] |= (uint8_t)(1u << shift);
        w.bitPos++;
    }
}

void bwUe(BitWriter &w, uint32_t value) {
    const uint32_t codeNum = value + 1;
    unsigned bits = 0;
    while ((codeNum >> bits) > 1)
        bits++;
    bwPut(w, 0, bits);
    bwPut(w, codeNum, bits + 1);
}

void bwSe(BitWriter &w, int32_t value) {
    const uint32_t mapped = value <= 0 ? (uint32_t)(-2 * value) : (uint32_t)(2 * value - 1);
    bwUe(w, mapped);
}

size_t bwFinish(BitWriter &w) {
    bwPut(w, 1, 1);
    while ((w.bitPos & 7u) != 0)
        bwPut(w, 0, 1);
    return (w.bitPos + 7) / 8;
}

size_t bwEbsp(const BitWriter &w, uint8_t *out, size_t capacity) {
    const size_t size = (w.bitPos + 7) / 8;
    size_t used = 0;
    unsigned zeros = 0;
    for (size_t i = 0; i < size; i++) {
        const uint8_t b = w.bytes[i];
        if (zeros == 2 && b <= 3) {
            assert(used < capacity);
            out[used++] = 0x03;
            zeros = 0;
        }
        assert(used < capacity);
        out[used++] = b;
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return used;
}

size_t makeH264Sps(uint8_t profileIdc, uint8_t chromaFormatIdc, uint8_t bitDepthLumaMinus8,
                   uint8_t bitDepthChromaMinus8, uint32_t widthMbs, uint32_t heightMapUnits,
                   uint32_t cropBottomUnits, uint8_t out[128]) {
    BitWriter w = {{0}, 0};
    bwPut(w, profileIdc, 8);
    bwPut(w, 0, 8);
    bwPut(w, 51, 8);  // level_idc 5.1
    bwUe(w, 0);       // sps_id
    const bool high = profileIdc == 100 || profileIdc == 110 || profileIdc == 122 ||
                      profileIdc == 244 || profileIdc == 44;
    if (high) {
        bwUe(w, chromaFormatIdc);
        if (chromaFormatIdc == 3)
            bwPut(w, 0, 1);
        bwUe(w, bitDepthLumaMinus8);
        bwUe(w, bitDepthChromaMinus8);
        bwPut(w, 0, 1);  // qpprime_y_zero_transform_bypass
        bwPut(w, 0, 1);  // seq_scaling_matrix_present
    }
    bwUe(w, 2);      // log2_max_frame_num_minus4
    bwUe(w, 0);      // pic_order_cnt_type
    bwUe(w, 4);      // log2_max_pic_order_cnt_lsb_minus4
    bwUe(w, 3);      // max_num_ref_frames
    bwPut(w, 0, 1);  // gaps_in_frame_num_value_allowed
    bwUe(w, widthMbs - 1);
    bwUe(w, heightMapUnits - 1);
    bwPut(w, 1, 1);  // frame_mbs_only_flag
    bwPut(w, 1, 1);  // direct_8x8_inference_flag
    if (cropBottomUnits) {
        bwPut(w, 1, 1);  // frame_cropping_flag
        bwUe(w, 0);
        bwUe(w, 0);
        bwUe(w, 0);
        bwUe(w, cropBottomUnits);
    } else {
        bwPut(w, 0, 1);
    }
    bwPut(w, 0, 1);  // vui_parameters_present_flag
    (void)bwFinish(w);
    out[0] = 0x67;
    return 1 + bwEbsp(w, out + 1, 127);
}

CMFormatDescriptionRef makeH264Format(uint8_t profileIdc, uint8_t chromaFormatIdc,
                                      uint8_t bitDepthLumaMinus8, uint8_t bitDepthChromaMinus8,
                                      uint32_t widthMbs, uint32_t heightMapUnits,
                                      uint32_t cropBottomUnits) {
    uint8_t sps[128];
    const size_t spsSize = makeH264Sps(profileIdc, chromaFormatIdc, bitDepthLumaMinus8,
                                       bitDepthChromaMinus8, widthMbs, heightMapUnits,
                                       cropBottomUnits, sps);
    const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    const uint8_t *params[2] = {sps, pps};
    const size_t sizes[2] = {spsSize, sizeof(pps)};
    CMFormatDescriptionRef fmt = NULL;
    const OSStatus rc = CMVideoFormatDescriptionCreateFromH264ParameterSets(
        kCFAllocatorDefault, 2, params, sizes, 4, &fmt);
    assert(rc == noErr && fmt != NULL);
    return fmt;
}

struct Nal {
    uint8_t bytes[512];
    size_t size;
};

Nal hevcNal(uint8_t nalType, const BitWriter &w) {
    Nal nal = {{0}, 0};
    nal.bytes[0] = (uint8_t)((nalType & 0x3fu) << 1);
    nal.bytes[1] = 0x01;
    nal.size = 2;
    const size_t size = (w.bitPos + 7) / 8;
    unsigned zeros = 0;
    for (size_t i = 0; i < size; i++) {
        const uint8_t b = w.bytes[i];
        if (zeros == 2 && b <= 3) {
            nal.bytes[nal.size++] = 0x03;
            zeros = 0;
        }
        nal.bytes[nal.size++] = b;
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return nal;
}

void writeHevcPtl(BitWriter &w, uint8_t profileIdc, uint8_t levelIdc) {
    bwPut(w, 0, 2);
    bwPut(w, 0, 1);
    bwPut(w, profileIdc, 5);
    bwPut(w, 0x60000000u, 32);
    bwPut(w, 0, 32);
    bwPut(w, 0, 16);
    bwPut(w, levelIdc, 8);
}

Nal makeHevcVps(bool tenBit) {
    BitWriter w = {{0}, 0};
    bwPut(w, 0, 4);
    bwPut(w, 3, 2);
    bwPut(w, 0, 6);
    bwPut(w, 0, 3);
    bwPut(w, 1, 1);
    bwPut(w, 0xffffu, 16);
    writeHevcPtl(w, tenBit ? 2u : 1u, 120);
    bwPut(w, 0, 1);
    bwUe(w, 4);
    bwUe(w, 2);
    bwUe(w, 0);
    bwPut(w, 0, 6);
    bwUe(w, 0);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    (void)bwFinish(w);
    return hevcNal(32, w);
}

Nal makeHevcSps(uint8_t profileIdc, bool tenBit, uint32_t width, uint32_t height) {
    BitWriter w = {{0}, 0};
    bwPut(w, 0, 4);
    bwPut(w, 0, 3);
    bwPut(w, 1, 1);
    writeHevcPtl(w, profileIdc, 120);
    bwUe(w, 0);
    bwUe(w, 1);  // chroma_format_idc 4:2:0
    bwUe(w, width);
    bwUe(w, height);
    bwPut(w, 0, 1);  // conformance_window_flag
    bwUe(w, tenBit ? 2u : 0u);
    bwUe(w, tenBit ? 2u : 0u);
    bwUe(w, 4);
    bwPut(w, 0, 1);
    bwUe(w, 4);
    bwUe(w, 2);
    bwUe(w, 0);
    bwUe(w, 0);
    bwUe(w, 3);
    bwUe(w, 0);
    bwUe(w, 3);
    bwUe(w, 2);
    bwUe(w, 2);
    bwPut(w, 1, 1);
    bwPut(w, 0, 1);
    bwPut(w, 1, 1);
    bwPut(w, 1, 1);
    bwPut(w, 0, 1);
    bwUe(w, 2);
    bwUe(w, 1);
    bwUe(w, 0);
    bwUe(w, 1);
    bwPut(w, 1, 1);
    bwPut(w, 0, 1);
    bwUe(w, 1);
    bwUe(w, 1);
    bwUe(w, 0);
    bwPut(w, 1, 1);
    bwUe(w, 0);
    bwPut(w, 1, 1);
    bwPut(w, 0, 1);
    bwPut(w, 1, 1);
    bwPut(w, 1, 1);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    (void)bwFinish(w);
    return hevcNal(33, w);
}

Nal makeHevcPps() {
    BitWriter w = {{0}, 0};
    bwUe(w, 0);
    bwUe(w, 0);
    bwPut(w, 1, 1);
    bwPut(w, 0, 1);
    bwPut(w, 0, 3);
    bwPut(w, 1, 1);
    bwPut(w, 0, 1);
    bwUe(w, 2);
    bwUe(w, 1);
    bwSe(w, -2);
    bwPut(w, 0, 1);
    bwPut(w, 1, 1);
    bwPut(w, 1, 1);
    bwUe(w, 1);
    bwSe(w, -1);
    bwSe(w, 1);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    bwPut(w, 1, 1);
    bwPut(w, 1, 1);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    bwSe(w, 0);
    bwSe(w, 0);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    bwUe(w, 0);
    bwPut(w, 0, 1);
    bwPut(w, 0, 1);
    (void)bwFinish(w);
    return hevcNal(34, w);
}

CMFormatDescriptionRef makeHevcFormat(uint8_t profileIdc, bool tenBit, uint32_t width,
                                      uint32_t height) {
    const Nal vps = makeHevcVps(tenBit);
    const Nal sps = makeHevcSps(profileIdc, tenBit, width, height);
    const Nal pps = makeHevcPps();
    const uint8_t *params[3] = {vps.bytes, sps.bytes, pps.bytes};
    const size_t sizes[3] = {vps.size, sps.size, pps.size};
    CMFormatDescriptionRef fmt = NULL;
    const OSStatus rc = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        kCFAllocatorDefault, 3, params, sizes, 4, NULL, &fmt);
    assert(rc == noErr && fmt != NULL);
    return fmt;
}

// ---- expected routing format ---------------------------------------------------------------

FormatDescription routingFormat(Codec codec, Profile profile, uint32_t codedWidth,
                                uint32_t codedHeight, uint32_t displayWidth,
                                uint32_t displayHeight, uint32_t cropTop, uint8_t bitDepth) {
    FormatDescription f{};
    f.codec = codec;
    f.profile = profile;
    f.codedWidth = codedWidth;
    f.codedHeight = codedHeight;
    f.displayWidth = displayWidth;
    f.displayHeight = displayHeight;
    f.cropLeft = 0;
    f.cropTop = cropTop;
    f.bitDepth = bitDepth;
    f.chromaFormat = 1;
    return f;
}

// ---- VT output recording -------------------------------------------------------------------

struct FrameRecord {
    OSStatus status = 0;
    VTDecodeInfoFlags flags = 0;
    bool hasImage = false;
    int64_t pts = 0;
    uint32_t pixelFormat = 0;
    size_t width = 0;
    size_t height = 0;
    bool hasCleanAperture = false;
    double apertureWidth = 0, apertureHeight = 0, apertureHOffset = 0, apertureVOffset = 0;
    size_t lumaStride = 0, lumaRows = 0;
    std::vector<uint8_t> luma;
    size_t chromaStride = 0, chromaRows = 0;
    std::vector<uint8_t> chroma;
};

struct Recorder {
    std::mutex lock;
    std::vector<FrameRecord> frames;
};

int64_t cmTimeMilliseconds(CMTime time) {
    if (!CMTIME_IS_VALID(time) || time.timescale <= 0)
        return 0;
    return (int64_t)llround((double)time.value * 1000.0 / (double)time.timescale);
}

void outputCallback(void *refcon, void *sourceRefcon, OSStatus status, VTDecodeInfoFlags flags,
                    CVImageBufferRef imageBuffer, CMTime pts, CMTime duration) {
    (void)sourceRefcon;
    (void)duration;
    auto *recorder = static_cast<Recorder *>(refcon);
    FrameRecord record;
    record.status = status;
    record.flags = flags;
    record.hasImage = imageBuffer != nullptr;
    record.pts = cmTimeMilliseconds(pts);
    if (imageBuffer) {
        CVPixelBufferRef pixelBuffer = (CVPixelBufferRef)imageBuffer;
        record.pixelFormat = CVPixelBufferGetPixelFormatType(pixelBuffer);
        record.width = CVPixelBufferGetWidth(pixelBuffer);
        record.height = CVPixelBufferGetHeight(pixelBuffer);
        CFDictionaryRef aperture = (CFDictionaryRef)CVBufferCopyAttachment(
            pixelBuffer, kCVImageBufferCleanApertureKey, NULL);
        if (getenv("PHXVCNVT_DEBUG")) {
            CFDictionaryRef all = CVBufferCopyAttachments(pixelBuffer,
                                                          kCVAttachmentMode_ShouldPropagate);
            fprintf(stderr, "callback buffer %zux%zu fmt=%u surface=%p attachments=%ld aperture=%p\n",
                    record.width, record.height, record.pixelFormat,
                    (void *)CVPixelBufferGetIOSurface(pixelBuffer),
                    all ? (long)CFDictionaryGetCount(all) : -1L, (void *)aperture);
            if (all) {
                CFStringRef description = CFCopyDescription(all);
                if (description) {
                    char text[1024] = {0};
                    CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
                    fprintf(stderr, "  %s\n", text);
                    CFRelease(description);
                }
                CFRelease(all);
            }
        }
        if (aperture) {
            record.hasCleanAperture = true;
            CFNumberRef number = nullptr;
            number = (CFNumberRef)CFDictionaryGetValue(
                aperture, kCVImageBufferCleanApertureWidthKey);
            if (number)
                CFNumberGetValue(number, kCFNumberDoubleType, &record.apertureWidth);
            number = (CFNumberRef)CFDictionaryGetValue(
                aperture, kCVImageBufferCleanApertureHeightKey);
            if (number)
                CFNumberGetValue(number, kCFNumberDoubleType, &record.apertureHeight);
            number = (CFNumberRef)CFDictionaryGetValue(
                aperture, kCVImageBufferCleanApertureHorizontalOffsetKey);
            if (number)
                CFNumberGetValue(number, kCFNumberDoubleType, &record.apertureHOffset);
            number = (CFNumberRef)CFDictionaryGetValue(
                aperture, kCVImageBufferCleanApertureVerticalOffsetKey);
            if (number)
                CFNumberGetValue(number, kCFNumberDoubleType, &record.apertureVOffset);
            CFRelease(aperture);
        }
        CVPixelBufferLockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly);
        if (CVPixelBufferGetPlaneCount(pixelBuffer) >= 2) {
            record.lumaStride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 0);
            record.lumaRows = CVPixelBufferGetHeightOfPlane(pixelBuffer, 0);
            const uint8_t *luma =
                (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 0);
            if (luma && record.lumaStride && record.lumaRows)
                record.luma.assign(luma, luma + record.lumaStride * record.lumaRows);
            record.chromaStride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 1);
            record.chromaRows = CVPixelBufferGetHeightOfPlane(pixelBuffer, 1);
            const uint8_t *chroma =
                (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 1);
            if (chroma && record.chromaStride && record.chromaRows)
                record.chroma.assign(chroma, chroma + record.chromaStride * record.chromaRows);
        }
        CVPixelBufferUnlockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly);
    }
    std::lock_guard<std::mutex> guard(recorder->lock);
    recorder->frames.push_back(std::move(record));
}

// ---- VT session helpers --------------------------------------------------------------------

VTDecompressionSessionRef createSession(CMFormatDescriptionRef fmt, uint32_t pixelFormat,
                                        Recorder &recorder, OSStatus *statusOut) {
    NSDictionary *spec = @{
        (__bridge NSString *)
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(pixelFormat),
    };
    VTDecompressionOutputCallbackRecord record = {outputCallback, &recorder};
    VTDecompressionSessionRef session = NULL;
    const OSStatus rc = VTDecompressionSessionCreate(
        kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)spec,
        (__bridge CFDictionaryRef)attrs, &record, &session);
    if (statusOut)
        *statusOut = rc;
    return rc == noErr ? session : NULL;
}

OSStatus submitOne(VTDecompressionSessionRef session, CMFormatDescriptionRef fmt,
                   const uint8_t *data, size_t size, int64_t pts,
                   VTDecodeInfoFlags *infoFlagsOut) {
    CMBlockBufferRef block = NULL;
    OSStatus rc = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, size,
                                                     kCFAllocatorDefault, NULL, 0, size, 0,
                                                     &block);
    if (rc != noErr || !block)
        return rc;
    rc = CMBlockBufferReplaceDataBytes(data, block, 0, size);
    if (rc != noErr) {
        CFRelease(block);
        return rc;
    }
    CMSampleTimingInfo timing = {CMTimeMake(1, 1000), CMTimeMake(pts, 1000), kCMTimeInvalid};
    CMSampleBufferRef sample = NULL;
    rc = CMSampleBufferCreateReady(kCFAllocatorDefault, block, fmt, 1, 1, &timing, 1, &size,
                                   &sample);
    CFRelease(block);
    if (rc != noErr || !sample)
        return rc;
    VTDecodeInfoFlags infoFlags = 0;
    rc = VTDecompressionSessionDecodeFrame(session, sample, 0, NULL, &infoFlags);
    CFRelease(sample);
    if (infoFlagsOut)
        *infoFlagsOut = infoFlags;
    return rc;
}

OSStatus decodeOne(VTDecompressionSessionRef session, CMFormatDescriptionRef fmt,
                   const uint8_t *data, size_t size, int64_t pts) {
    const OSStatus rc = submitOne(session, fmt, data, size, pts, NULL);
    if (rc != noErr)
        return rc;
    (void)VTDecompressionSessionWaitForAsynchronousFrames(session);
    return rc;
}

void invalidateSession(VTDecompressionSessionRef &session) {
    if (!session)
        return;
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    session = NULL;
}

// D4: a decoder that fails without emitting leaves the VideoToolbox frame token pending, and
// WaitForAsynchronousFrames / Invalidate block forever. Every call that must complete runs under
// an alarm, so a regression fails the test instead of wedging it; the elapsed time is asserted
// against the 2 s contract too.
void onHangWatchdog(int) {
    const char message[] =
        "test_phx_vcn_vt_session: VideoToolbox call hung (frame token left pending)\n";
    const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
    (void)written;
    _exit(2);
}

struct HangWatchdog {
    explicit HangWatchdog(unsigned seconds) {
        signal(SIGALRM, onHangWatchdog);
        alarm(seconds);
    }
    ~HangWatchdog() { alarm(0); }
    HangWatchdog(const HangWatchdog &) = delete;
    HangWatchdog &operator=(const HangWatchdog &) = delete;
};

using Clock = std::chrono::steady_clock;

int64_t elapsedMilliseconds(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

bool hasHardwareProperty(VTDecompressionSessionRef session) {
    CFBooleanRef value = NULL;
    const OSStatus rc = VTSessionCopyProperty(
        session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
        kCFAllocatorDefault, &value);
    const bool result = rc == noErr && value == kCFBooleanTrue;
    fprintf(stderr, "UsingHardwareAcceleratedVideoDecoder: rc=%d value=%s\n", (int)rc,
            value == kCFBooleanTrue ? "true" : (value == kCFBooleanFalse ? "false" : "null"));
    if (value)
        CFRelease(value);
    return result;
}

const uint8_t kSlice[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};

void verifyFrame(const FrameRecord &frame, const FormatDescription &format, PixelFormat pixelFormat,
                 uint32_t seed, int64_t expectedPts) {
    assert(frame.status == noErr);
    assert(frame.pts == expectedPts);
    assert(frame.pixelFormat == cvPixelFormatType(pixelFormat));

    PixelBufferPlan plan{};
    assert(computePixelBufferPlan(format, pixelFormat, plan));
    std::vector<uint8_t> expected(plan.totalSize);
    assert(fillPixelBufferPattern(expected, plan, seed));

    assert(frame.width == plan.codedWidth);
    assert(frame.height == plan.codedHeight);
    // VideoToolbox owns the output buffer's attachments: it replaces ours with the session's own
    // (colour info, and a clean aperture only when the coded size differs from the display size).
    // Coded == display must have no crop; a cropped stream must publish it.
    const bool cropped = plan.displayWidth != plan.codedWidth ||
                         plan.displayHeight != plan.codedHeight ||
                         plan.cropLeft != 0 || plan.cropTop != 0;
    if (cropped) {
        assert(frame.hasCleanAperture);
        assert(fabs(frame.apertureWidth - (double)plan.displayWidth) < 0.001);
        assert(fabs(frame.apertureHeight - (double)plan.displayHeight) < 0.001);
    } else if (frame.hasCleanAperture) {
        assert(fabs(frame.apertureWidth - (double)plan.displayWidth) < 0.001);
        assert(fabs(frame.apertureHeight - (double)plan.displayHeight) < 0.001);
    }

    const size_t bytesPerSample = pixelFormat == PixelFormat::P010 ? 2 : 1;
    // Luma: every display pixel, at its position in the coded frame.
    for (uint32_t y = 0; y < plan.displayHeight; y++) {
        const uint8_t *got = frame.luma.data() +
                             (size_t)(plan.cropTop + y) * frame.lumaStride +
                             bytesPerSample * plan.cropLeft;
        const uint8_t *want = expected.data() +
                              (size_t)(plan.cropTop + y) * plan.lumaStride +
                              bytesPerSample * plan.cropLeft;
        for (uint32_t x = 0; x < plan.displayWidth; x++) {
            for (size_t b = 0; b < bytesPerSample; b++) {
                if (got[bytesPerSample * x + b] != want[bytesPerSample * x + b]) {
                    fprintf(stderr, "luma mismatch at %u,%u: got %u want %u\n", x, y,
                            got[bytesPerSample * x + b], want[bytesPerSample * x + b]);
                    assert(false);
                }
            }
        }
    }
    // Chroma: interleaved U/V, 2 bytes per sample for NV12 and 4 for P010.
    const size_t chromaSampleBytes = pixelFormat == PixelFormat::P010 ? 2 : 1;
    const size_t pairBytes = 2 * chromaSampleBytes;
    const uint32_t chromaCols = (plan.displayWidth + 1) / 2;
    const uint32_t chromaRows = (plan.displayHeight + 1) / 2;
    for (uint32_t y = 0; y < chromaRows; y++) {
        const size_t gotRow = (size_t)(plan.cropTop / 2 + y) * frame.chromaStride;
        const size_t wantRow = plan.chromaOffset + (size_t)(plan.cropTop / 2 + y) * plan.chromaStride;
        for (uint32_t x = 0; x < chromaCols; x++) {
            for (size_t b = 0; b < pairBytes; b++) {
                const size_t at = gotRow + pairBytes * (plan.cropLeft / 2 + x) + b;
                const size_t wantAt = wantRow + pairBytes * (plan.cropLeft / 2 + x) + b;
                if (frame.chroma[at] != expected[wantAt]) {
                    fprintf(stderr, "chroma mismatch at %u,%u byte %zu\n", x, y, b);
                    assert(false);
                }
            }
        }
    }
}

// The deterministic pattern the mock VCN transport produces for frame `decodedIndex` (1-based
// within a decoder instance).
uint32_t frameSeed(uint32_t decodedIndex) { return decodedIndex; }

// ---- tests ---------------------------------------------------------------------------------

void testFailClosed() {
    assert(gAbiAvailable() == 0);
    CMFormatDescriptionRef fmt = makeH264Format(100, 1, 0, 0, 11, 9, 0);  // 176x144
    const uint32_t before = gFactoryCalls(0x61766331u);
    Recorder recorder;
    OSStatus status = 0;
    VTDecompressionSessionRef session = createSession(
        fmt, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, recorder, &status);
    assert(gFactoryCalls(0x61766331u) > before);
    assert(gSupportedCalls() >= 1);
    assert(strcmp(gDeclineReason(), "decoder-abi-unavailable") == 0);
    // VideoToolbox either falls back to its own decoder or refuses; both are clean.
    if (session) {
        (void)hasHardwareProperty(session);  // must not claim our (declined) decoder
        invalidateSession(session);
    }
    CFRelease(fmt);
    assert(gLiveDecoders() == 0);
    fprintf(stderr, "fail-closed: factory declined (rc=%d), VT fallback clean\n", (int)status);
}

void testAvcHighNv12AndFlush() {
    CMFormatDescriptionRef fmt = makeH264Format(100, 1, 0, 0, 20, 15, 0);  // 320x240
    const FormatDescription format =
        routingFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 320, 240, 0, 8);
    Recorder recorder;
    OSStatus status = 0;
    VTDecompressionSessionRef session =
        createSession(fmt, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, recorder, &status);
    assert(status == noErr && session);
    assert(gFactoryCalls(0x61766331u) >= 1);
    assert(strcmp(gDeclineReason(), "none") == 0);
    (void)hasHardwareProperty(session);

    assert(decodeOne(session, fmt, kSlice, sizeof(kSlice), 1000) == noErr);
    assert(decodeOne(session, fmt, kSlice, sizeof(kSlice), 2000) == noErr);
    assert(decodeOne(session, fmt, kSlice, sizeof(kSlice), 3000) == noErr);
    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 3);
        verifyFrame(recorder.frames[0], format, PixelFormat::Nv12, frameSeed(1), 1000);
        verifyFrame(recorder.frames[1], format, PixelFormat::Nv12, frameSeed(2), 2000);
        verifyFrame(recorder.frames[2], format, PixelFormat::Nv12, frameSeed(3), 3000);
    }

    // Flush starts a new generation; a lower PTS must be delivered and no older frame may reappear.
    assert(VTDecompressionSessionFinishDelayedFrames(session) == noErr);
    assert(decodeOne(session, fmt, kSlice, sizeof(kSlice), 500) == noErr);
    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 4);
        verifyFrame(recorder.frames[3], format, PixelFormat::Nv12, frameSeed(4), 500);
    }
    invalidateSession(session);
    CFRelease(fmt);
    fprintf(stderr, "H.264 High 320x240 -> '420v': 4 frames, PTS 1000/2000/3000 + flush 500\n");
}

void testResolutionSwitch() {
    CMFormatDescriptionRef small = makeH264Format(100, 1, 0, 0, 20, 15, 0);    // 320x240
    CMFormatDescriptionRef large = makeH264Format(100, 1, 0, 0, 120, 68, 4);   // 1920x1088, 1080 shown
    Recorder smallRecorder, largeRecorder;
    OSStatus status = 0;
    VTDecompressionSessionRef session = createSession(
        small, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, smallRecorder, &status);
    assert(status == noErr && session);
    assert(decodeOne(session, small, kSlice, sizeof(kSlice), 1000) == noErr);

    // A different coded size must not be accepted in place: VT has to restart the session.
    assert(VTDecompressionSessionCanAcceptFormatDescription(session, large) == false);
    invalidateSession(session);
    CFRelease(small);

    session = createSession(large, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, largeRecorder,
                            &status);
    assert(status == noErr && session);
    assert(decodeOne(session, large, kSlice, sizeof(kSlice), 1100) == noErr);
    const FormatDescription format =
        routingFormat(Codec::Avc1, Profile::AvcHigh, 1920, 1088, 1920, 1080, 0, 8);
    {
        std::lock_guard<std::mutex> guard(largeRecorder.lock);
        assert(largeRecorder.frames.size() == 1);
        verifyFrame(largeRecorder.frames[0], format, PixelFormat::Nv12, frameSeed(1), 1100);
        assert(fabs(largeRecorder.frames[0].apertureHeight - 1080.0) < 0.001);
        assert(fabs(largeRecorder.frames[0].apertureVOffset + 4.0) < 0.001);
    }
    invalidateSession(session);
    CFRelease(large);
    fprintf(stderr, "resolution switch: 320x240 -> 1920x1088 (1080 shown, vOffset -4)\n");
}

void testHevcMainNv12() {
    CMFormatDescriptionRef fmt = makeHevcFormat(1, false, 320, 240);
    const FormatDescription format =
        routingFormat(Codec::Hvc1, Profile::HevcMain, 320, 240, 320, 240, 0, 8);
    Recorder recorder;
    OSStatus status = 0;
    VTDecompressionSessionRef session =
        createSession(fmt, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, recorder, &status);
    assert(status == noErr && session);
    assert(gFactoryCalls(0x68766331u) >= 1);
    assert(decodeOne(session, fmt, kSlice, sizeof(kSlice), 7000) == noErr);
    assert(decodeOne(session, fmt, kSlice, sizeof(kSlice), 8000) == noErr);
    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 2);
        verifyFrame(recorder.frames[0], format, PixelFormat::Nv12, frameSeed(1), 7000);
        verifyFrame(recorder.frames[1], format, PixelFormat::Nv12, frameSeed(2), 8000);
    }
    invalidateSession(session);
    CFRelease(fmt);
    fprintf(stderr, "HEVC Main 320x240 -> '420v': 2 frames, PTS 7000/8000\n");
}

void testHevcMain10P010() {
    CMFormatDescriptionRef fmt = makeHevcFormat(2, true, 320, 240);
    const FormatDescription format =
        routingFormat(Codec::Hvc1, Profile::HevcMain10, 320, 240, 320, 240, 0, 10);
    Recorder recorder;
    OSStatus status = 0;
    VTDecompressionSessionRef session =
        createSession(fmt, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, recorder, &status);
    assert(status == noErr && session);
    assert(decodeOne(session, fmt, kSlice, sizeof(kSlice), 9000) == noErr);
    assert(decodeOne(session, fmt, kSlice, sizeof(kSlice), 10000) == noErr);
    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 2);
        verifyFrame(recorder.frames[0], format, PixelFormat::P010, frameSeed(1), 9000);
        verifyFrame(recorder.frames[1], format, PixelFormat::P010, frameSeed(2), 10000);
    }
    invalidateSession(session);
    CFRelease(fmt);
    fprintf(stderr, "HEVC Main10 320x240 -> 'x420': 2 frames, PTS 9000/10000\n");
}

// D4 regression: a backend failure must still complete the VideoToolbox frame token. The mock
// injects a submit error (-EIO) or a deferred wait that times out (-ETIMEDOUT); decodeFrame must
// emit exactly one failure result (non-zero status, NULL image), and both
// WaitForAsynchronousFrames and Invalidate must return promptly instead of blocking forever.
void testDecodeFailureEmitsErrorFrame(bool timeout) {
    const char *name = timeout ? "-ETIMEDOUT" : "-EIO";

    CMFormatDescriptionRef fmt = makeH264Format(100, 1, 0, 0, 20, 15, 0);  // 320x240
    Recorder recorder;
    OSStatus status = 0;
    VTDecompressionSessionRef session =
        createSession(fmt, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, recorder, &status);
    assert(status == noErr && session);
    assert(gLiveDecoders() == 1);

    if (timeout) {
        gTransport->setDeferCompletion(true);  // submit leaves the fence outstanding
        gTransport->injectWaitTimeout(-ETIMEDOUT);
    } else {
        gTransport->injectSubmitFailure(-EIO);
    }

    VTDecodeInfoFlags infoFlags = 0;
    {
        HangWatchdog watchdog(5);
        const Clock::time_point start = Clock::now();
        const OSStatus decodeStatus =
            submitOne(session, fmt, kSlice, sizeof(kSlice), 1000, &infoFlags);
        const int64_t decodeMs = elapsedMilliseconds(start);
        fprintf(stderr, "decode failure %s: DecodeFrame rc=%d flags=0x%x in %lld ms\n", name,
                (int)decodeStatus, infoFlags, (long long)decodeMs);
        assert(decodeStatus == noErr);
        assert(decodeMs < 2000);
    }

    {
        HangWatchdog watchdog(5);
        const Clock::time_point start = Clock::now();
        const OSStatus waitStatus = VTDecompressionSessionWaitForAsynchronousFrames(session);
        const int64_t waitMs = elapsedMilliseconds(start);
        fprintf(stderr, "decode failure %s: WaitForAsynchronousFrames rc=%d in %lld ms\n", name,
                (int)waitStatus, (long long)waitMs);
        assert(waitStatus == noErr);
        assert(waitMs < 2000);
    }

    {
        std::lock_guard<std::mutex> guard(recorder.lock);
        assert(recorder.frames.size() == 1);  // one completion, never zero and never two
        const FrameRecord &frame = recorder.frames[0];
        fprintf(stderr, "decode failure %s: callback status=%d flags=0x%x image=%d\n", name,
                (int)frame.status, frame.flags, (int)frame.hasImage);
        assert(frame.status != noErr);
        assert(!frame.hasImage);
    }

    {
        HangWatchdog watchdog(5);
        const Clock::time_point start = Clock::now();
        VTDecompressionSessionInvalidate(session);
        const int64_t invalidateMs = elapsedMilliseconds(start);
        fprintf(stderr, "decode failure %s: Invalidate returned in %lld ms\n", name,
                (long long)invalidateMs);
        assert(invalidateMs < 2000);
    }
    CFRelease(session);

    gTransport->setDeferCompletion(false);
    CFRelease(fmt);
    assert(gLiveDecoders() == 0);
}

void testUnsupportedProfileDeclined() {
    CMFormatDescriptionRef fmt = makeH264Format(110, 1, 2, 2, 20, 15, 0);  // High 10
    Recorder recorder;
    OSStatus status = 0;
    const uint64_t before = gTransport->totalDecodedFrames();
    VTDecompressionSessionRef session =
        createSession(fmt, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, recorder, &status);
    if (session) {
        (void)decodeOne(session, fmt, kSlice, sizeof(kSlice), 1000);
        invalidateSession(session);
    }
    // Our decoder refused the profile in startSession, so it cannot have produced a mock frame.
    // VideoToolbox may then fall back to its own decoder (which reports an error for this sample
    // or nothing at all); the mock counter is the proof that the frame did not come from us.
    assert(gTransport->totalDecodedFrames() == before);
    for (const FrameRecord &frame : recorder.frames) {
        fprintf(stderr, "High10 fallback callback: status=%d pts=%lld\n", (int)frame.status,
                (long long)frame.pts);
    }
    CFRelease(fmt);
    fprintf(stderr,
            "H.264 High10 declined cleanly (VT rc=%d, callback frames=%zu), mock counter unchanged\n",
            (int)status, recorder.frames.size());
}

} // namespace

int main(int argc, char **argv) {
    const char *dylibPath = "build/libphxvcnvt.dylib";
    bool failClosedOnly = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fail-closed") == 0)
            failClosedOnly = true;
        else
            dylibPath = argv[i];
    }
    assert(loadProvider(dylibPath));

    if (failClosedOnly) {
        assert(gRegister(1500) == 0);
        testFailClosed();
        fprintf(stderr, "test_phx_vcn_vt_session --fail-closed: all checks passed\n");
        return 0;
    }

    MockVcnTransport transport;
    gTransport = &transport;
    gSetTransport(&transport);
    assert(gAbiAvailable() == 1);

    assert(gRegister(1500) == 0);

    testAvcHighNv12AndFlush();
    testResolutionSwitch();
    testHevcMainNv12();
    testHevcMain10P010();
    testDecodeFailureEmitsErrorFrame(false);
    testDecodeFailureEmitsErrorFrame(true);
    testUnsupportedProfileDeclined();

    // One accepted mock submit per successfully decoded frame. The injected submit failure never
    // reaches the counter; the injected wait timeout counts one accepted submit whose error the
    // callback reported (the error tests' callbacks are recorded in their own recorders).
    {
        // AVC 320x240: 3 frames + 1 after flush; resolution switch: 1 in each session; HEVC Main:
        // 2; HEVC Main10: 2. The High10 fallback never reaches the mock.
        const uint32_t successCallbacks = 4 + 2 + 2 + 2;
        assert(transport.totalDecodedFrames() == successCallbacks + 1);
        fprintf(stderr, "mock counter: %llu accepted submits == %u decoded + 1 timed-out submit\n",
                (unsigned long long)transport.totalDecodedFrames(), successCallbacks);
    }
    assert(transport.openContexts() == 0);
    assert(gLiveDecoders() == 0);

    gSetTransport(NULL);
    fprintf(stderr, "test_phx_vcn_vt_session: all checks passed\n");
    return 0;
}
