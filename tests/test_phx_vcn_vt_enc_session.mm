//
//  test_phx_vcn_vt_enc_session.mm — end-to-end macOS VTCompressionSession test over
//  libphxvcnvt.dylib with an injected mock VCN 4.0 transport (ASan/UBSan).
//
//  Verifies:
//    1) Fail-closed when no transport is injected (Apple fallback or decline).
//    2) NVEncVT_Register() selects our VTVideoEncoder for both H.264 ('avc1') and HEVC ('hvc1'),
//       reporting UsingHardwareAcceleratedVideoEncoder == true.
//    3) NV12 (420v / 420f) and BGRA32 inputs encode cleanly, producing valid avcC/hvcC
//       CMVideoFormatDescriptions and 4-byte length-prefixed AVCC/HVCC sample buffers.
//    4) NullMoth keyframe sync-flag contract: IDR frames OMIT kCMSampleAttachmentKey_NotSync and
//       set DependsOnOthers=false; P frames set NotSync=true and DependsOnOthers=true.
//    5) Zero leaked encoder CMBaseObjects after session invalidation.
//
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <memory>
#include <limits>
#include <thread>
#include <vector>

#include "amd/phx_vcn_enc_msg.h"
#include "vcn/phx_hevc_parser.h"
#include "vcn/phx_vcn_session.h"

namespace {

using namespace phx_vcn;
using namespace phx_vcn_enc;

extern "C" OSStatus VTRegisterVideoEncoderWithInfo(FourCharCode codecType,
                                                    CFDictionaryRef info,
                                                    void *createInstance);

class VtMockEncodeTransport final : public Transport {
public:
    struct Alloc {
        uint64_t va = 0;
        std::vector<uint8_t> mem;
        bool live = true;
    };

    std::vector<std::unique_ptr<Alloc>> allocs;
    uint64_t nextVa = 0x800C600000ull;
    uint32_t nextSeq = 1u;
    uint32_t encodeCount = 0;
    bool emitAudOnly = false;
    uint32_t lastInputBitDepth = 0;
    uint32_t lastInputPacking = 0;
    uint32_t lastOutputBitDepth = 0;
    uint32_t lastCtxSwizzle = 0;
    bool failSubmit = false;
    bool failAllocate = false;
    bool failNextRcReinit = false;
    uint32_t lastRcTargetBps = 0;
    uint32_t lastRcPeakBps = 0;
    uint32_t lastRcFpsNum = 0;
    uint32_t lastRcFpsDen = 0;
    uint32_t lastRcVbvBits = 0;
    uint32_t lastLowLatency = 0;
    std::vector<uint64_t> submittedBitstreamVas;
    std::vector<uint64_t> submittedFeedbackVas;

    Buffer allocate(uint64_t size, uint32_t alignment) override {
        if (failAllocate)
            return Buffer{};
        const uint64_t a = alignment ? alignment : 4096u;
        nextVa = (nextVa + a - 1ull) & ~(a - 1ull);
        auto al = std::make_unique<Alloc>();
        al->va = nextVa;
        al->mem.assign(static_cast<size_t>(size), 0u);
        nextVa += size;
        Buffer b{al->va, al->mem.data(), size, static_cast<uint32_t>(allocs.size() + 1u)};
        allocs.push_back(std::move(al));
        return b;
    }

    void release(const Buffer &b) override {
        assert(b.handle >= 1u && b.handle <= allocs.size());
        allocs[b.handle - 1u]->live = false;
    }

    void flushCpuWrites(const Buffer &, uint64_t, uint64_t) override {}
    int readback(const Buffer &, uint64_t, uint64_t) override { return 0; }

    Alloc *findAlloc(uint64_t va) {
        for (auto &a : allocs) {
            if (a->live && va >= a->va && va < a->va + a->mem.size())
                return a.get();
        }
        return nullptr;
    }

    int submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) override {
        if (failSubmit)
            return -5;
        assert(dwords >= 4u && ib[2] == kEngineTypeEncode);
        uint32_t pos = 4u;
        bool isEncode = false;
        bool isHevc = false;
        uint32_t picType = kPicTypeI;
        uint64_t bsVa = 0;
        uint64_t fbVa = 0;
        bool initRc = false;

        while (pos < dwords) {
            const uint32_t bytes = ib[pos];
            const uint32_t cmd = ib[pos + 1u];
            if (cmd == kCmdSessionInit)
                isHevc = (ib[pos + 2u] == kStandardHevc);
            else if (cmd == kCmdEncParams)
                picType = ib[pos + 2u];
            else if (cmd == kCmdBitstream)
                bsVa = (static_cast<uint64_t>(ib[pos + 3u]) << 32) | ib[pos + 4u];
            else if (cmd == kCmdFeedback)
                fbVa = (static_cast<uint64_t>(ib[pos + 3u]) << 32) | ib[pos + 4u];
            else if (cmd == kCmdRcLayerInit) {
                lastRcTargetBps = ib[pos + 2u];
                lastRcPeakBps = ib[pos + 3u];
                lastRcFpsNum = ib[pos + 4u];
                lastRcFpsDen = ib[pos + 5u];
                lastRcVbvBits = ib[pos + 6u];
            } else if (cmd == kCmdEncLatency) {
                lastLowLatency = ib[pos + 2u];
            } else if (cmd == kOpInitRc) {
                initRc = true;
            }
            else if (cmd == kCmdInputFormat) {
                lastInputBitDepth = ib[pos + 2u + 5u];
                lastInputPacking = ib[pos + 2u + 6u];
            } else if (cmd == kCmdOutputFormat) {
                lastOutputBitDepth = ib[pos + 2u + 3u];
            } else if (cmd == kCmdCtx) {
                lastCtxSwizzle = ib[pos + 2u + 2u];
            } else if (cmd == kOpEncode)
                isEncode = true;
            pos += bytes / 4u;
        }

        if (initRc && failNextRcReinit) {
            failNextRcReinit = false;
            return -5;
        }
        if (isEncode) {
            encodeCount++;
            submittedBitstreamVas.push_back(bsVa);
            submittedFeedbackVas.push_back(fbVa);
            Alloc *bs = findAlloc(bsVa);
            Alloc *fb = findAlloc(fbVa);
            assert(bs != nullptr && fb != nullptr);

            std::vector<uint8_t> nalu = {0x00, 0x00, 0x00, 0x01};
            if (isHevc) {
                nalu.push_back(static_cast<uint8_t>((picType == kPicTypeI ? 19u : 1u) << 1));
                nalu.push_back(0x01u);
            } else {
                nalu.push_back(picType == kPicTypeI ? 0x65u : 0x41u);
            }
            for (int i = 0; i < 48; ++i)
                nalu.push_back(static_cast<uint8_t>(0x55 + i));
            if (emitAudOnly)
                nalu = {0, 0, 0, 1, 0x09, 0xf0}; // H.264 AUD stripped during packaging
            memcpy(bs->mem.data() + (bsVa - bs->va), nalu.data(), nalu.size());

            uint32_t fbw[kFeedbackPartitionDwords] = {};
            fbw[kFeedbackStatusIdx] = 1u;
            fbw[kFeedbackBsOffsetIdx] = 0u;
            fbw[kFeedbackBsSizeIdx] = static_cast<uint32_t>(nalu.size());
            fbw[kFeedbackBsPadIdx] = 0u;
            memcpy(fb->mem.data() + (fbVa - fb->va), fbw, sizeof(fbw));
        }

        seqOut = nextSeq++;
        return 0;
    }

    int isComplete(uint32_t) override { return 1; }
    uint64_t nowMs() override { return 0; }
    void sleepMs(uint32_t) override {}
};

struct EmittedSample {
    bool hasNotSyncKey = false;
    bool notSyncValue = false;
    bool hasDependsKey = false;
    bool dependsValue = false;
    FourCharCode subType = 0;
    size_t dataBytes = 0;
    uint8_t firstNalByte = 0;
    CMTime pts = kCMTimeInvalid;
    VTEncodeInfoFlags infoFlags = 0;
};

struct CaptureCtx {
    std::vector<EmittedSample> samples;
    std::vector<OSStatus> statuses;
    OSStatus lastStatus = noErr;
    std::vector<uint8_t> hevcSps;
    std::vector<std::vector<uint8_t>> parameterSets;
};

static std::vector<std::vector<uint8_t>> parameterSetsFromFormat(CMFormatDescriptionRef fmt) {
    std::vector<std::vector<uint8_t>> out;
    if (!fmt)
        return out;
    const FourCharCode subType = CMFormatDescriptionGetMediaSubType(fmt);
    if (subType == kCMVideoCodecType_H264) {
        for (size_t i = 0;; ++i) {
            const uint8_t *ptr = nullptr;
            size_t size = 0;
            size_t count = 0;
            int32_t nalHeaderLen = 0;
            if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    fmt, i, &ptr, &size, &count, &nalHeaderLen) != noErr)
                break;
            if (ptr && size)
                out.emplace_back(ptr, ptr + size);
        }
    } else if (subType == kCMVideoCodecType_HEVC) {
        for (size_t i = 0;; ++i) {
            const uint8_t *ptr = nullptr;
            size_t size = 0;
            size_t count = 0;
            int32_t nalHeaderLen = 0;
            if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                    fmt, i, &ptr, &size, &count, &nalHeaderLen) != noErr)
                break;
            if (ptr && size)
                out.emplace_back(ptr, ptr + size);
        }
    }
    return out;
}

void onEncodedFrame(void *refCon, void *, OSStatus status, VTEncodeInfoFlags infoFlags,
                    CMSampleBufferRef sb) {
    auto *ctx = static_cast<CaptureCtx *>(refCon);
    ctx->lastStatus = status;
    ctx->statuses.push_back(status);
    if (status != noErr || !sb)
        return;

    EmittedSample es{};
    es.infoFlags = infoFlags;
    es.pts = CMSampleBufferGetPresentationTimeStamp(sb);
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
    assert(fmt != nullptr);
    es.subType = CMFormatDescriptionGetMediaSubType(fmt);
    ctx->parameterSets = parameterSetsFromFormat(fmt);
    if (es.subType == kCMVideoCodecType_HEVC) {
        const uint8_t *sps = nullptr;
        size_t spsSize = 0;
        size_t count = 0;
        int32_t idx = 0;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 1, &sps, &spsSize, &count,
                                                               &idx) == noErr && sps && spsSize) {
            ctx->hevcSps.assign(sps, sps + spsSize);
        }
    }

    CFArrayRef attArr = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    assert(attArr != nullptr && CFArrayGetCount(attArr) == 1);
    CFDictionaryRef att = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attArr, 0));
    es.hasNotSyncKey = CFDictionaryContainsKey(att, kCMSampleAttachmentKey_NotSync);
    if (es.hasNotSyncKey) {
        CFBooleanRef b =
            static_cast<CFBooleanRef>(CFDictionaryGetValue(att, kCMSampleAttachmentKey_NotSync));
        es.notSyncValue = CFBooleanGetValue(b);
    }
    es.hasDependsKey = CFDictionaryContainsKey(att, kCMSampleAttachmentKey_DependsOnOthers);
    if (es.hasDependsKey) {
        CFBooleanRef b = static_cast<CFBooleanRef>(
            CFDictionaryGetValue(att, kCMSampleAttachmentKey_DependsOnOthers));
        es.dependsValue = CFBooleanGetValue(b);
    }

    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    assert(bb != nullptr);
    size_t totalLen = 0;
    char *ptr = nullptr;
    assert(CMBlockBufferGetDataPointer(bb, 0, nullptr, &totalLen, &ptr) == noErr);
    assert(totalLen > 4u);
    const uint32_t nalLen = (static_cast<uint8_t>(ptr[0]) << 24) |
                            (static_cast<uint8_t>(ptr[1]) << 16) |
                            (static_cast<uint8_t>(ptr[2]) << 8) |
                            static_cast<uint8_t>(ptr[3]);
    assert(nalLen + 4u == totalLen);
    es.dataBytes = totalLen;
    es.firstNalByte = static_cast<uint8_t>(ptr[4]);
    ctx->samples.push_back(es);
}

CVPixelBufferRef makeTestPixelBuffer(uint32_t w, uint32_t h, OSType pf) {
    CVPixelBufferRef pb = nullptr;
    assert(CVPixelBufferCreate(kCFAllocatorDefault, w, h, pf, nullptr, &pb) == kCVReturnSuccess);
    assert(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
    if (pf == kCVPixelFormatType_32BGRA) {
        memset(CVPixelBufferGetBaseAddress(pb), 0x80, CVPixelBufferGetBytesPerRow(pb) * h);
    } else {
        memset(CVPixelBufferGetBaseAddressOfPlane(pb, 0), 0x60,
               CVPixelBufferGetBytesPerRowOfPlane(pb, 0) * h);
        memset(CVPixelBufferGetBaseAddressOfPlane(pb, 1), 0x80,
               CVPixelBufferGetBytesPerRowOfPlane(pb, 1) * (h / 2));
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

void runCodecSession(FourCharCode codec, VtMockEncodeTransport &transport) {
    CaptureCtx cap;
    const void *specKeys[1] = {
        kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
    };
    const void *specVals[1] = {kCFBooleanTrue};
    CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, specKeys, specVals, 1,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);

    VTCompressionSessionRef session = nullptr;
    OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, 640, 360, codec, spec, nullptr,
                                             kCFAllocatorDefault, &onEncodedFrame, &cap, &session);
    CFRelease(spec);
    assert(st == noErr && session != nullptr);

    // Verify VideoToolbox selected our hardware-accelerated encoder.
    CFBooleanRef hwUsed = nullptr;
    assert(VTSessionCopyProperty(session,
                                 kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                 kCFAllocatorDefault, &hwUsed) == noErr);
    assert(hwUsed == kCFBooleanTrue);
    CFRelease(hwUsed);

    const CFStringRef requestedProfile = codec == kCMVideoCodecType_H264
        ? kVTProfileLevel_H264_Main_4_1 : kVTProfileLevel_HEVC_Main_AutoLevel;
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, requestedProfile) == noErr);
    CFTypeRef profileReadback = nullptr;
    assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_ProfileLevel,
                                 kCFAllocatorDefault, &profileReadback) == noErr);
    assert(CFEqual(profileReadback, requestedProfile));
    CFRelease(profileReadback);
    int32_t maxDelay = -1;
    CFNumberRef delayNum = CFNumberCreate(nullptr, kCFNumberSInt32Type, &maxDelay);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxFrameDelayCount, delayNum) == noErr);
    CFRelease(delayNum);
    double baseRate = 29.97;
    CFNumberRef rateNum = CFNumberCreate(nullptr, kCFNumberDoubleType, &baseRate);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_BaseLayerFrameRate, rateNum) == noErr);
    CFRelease(rateNum);
    CFTypeRef rateReadback = nullptr;
    assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_BaseLayerFrameRate,
                                 kCFAllocatorDefault, &rateReadback) == noErr);
    double actualRate = 0.0;
    assert(CFNumberGetValue(static_cast<CFNumberRef>(rateReadback), kCFNumberDoubleType, &actualRate));
    assert(actualRate == baseRate);
    CFRelease(rateReadback);
    double limitValues[2] = {500000.0, 1.0};
    CFNumberRef limitBytes = CFNumberCreate(nullptr, kCFNumberDoubleType, &limitValues[0]);
    CFNumberRef limitSecs = CFNumberCreate(nullptr, kCFNumberDoubleType, &limitValues[1]);
    const void *limitItems[2] = {limitBytes, limitSecs};
    CFArrayRef limits = CFArrayCreate(nullptr, limitItems, 2, &kCFTypeArrayCallBacks);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, limits) == noErr);
    CFRelease(limits);
    CFRelease(limitBytes);
    CFRelease(limitSecs);
    CFTypeRef limitsReadback = nullptr;
    assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_DataRateLimits,
                                 kCFAllocatorDefault, &limitsReadback) == noErr);
    assert(CFArrayGetCount(static_cast<CFArrayRef>(limitsReadback)) == 2);
    CFRelease(limitsReadback);
    const double invalidNumbers[] = {-2.0, 1.5, NAN};
    for (double invalid : invalidNumbers) {
        CFNumberRef bad = CFNumberCreate(nullptr, kCFNumberDoubleType, &invalid);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxFrameDelayCount, bad) ==
               kVTParameterErr);
        CFRelease(bad);
    }
    const double invalidRates[] = {0.0, -30.0, NAN};
    for (double invalid : invalidRates) {
        CFNumberRef bad = CFNumberCreate(nullptr, kCFNumberDoubleType, &invalid);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_BaseLayerFrameRate, bad) ==
               kVTParameterErr);
        CFRelease(bad);
    }
    if (codec == kCMVideoCodecType_H264) {
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_H264EntropyMode,
                                    kVTH264EntropyMode_CAVLC) == noErr);
        CFTypeRef entropy = nullptr;
        assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_H264EntropyMode,
                                     kCFAllocatorDefault, &entropy) == noErr);
        assert(CFEqual(entropy, kVTH264EntropyMode_CAVLC));
        CFRelease(entropy);
    } else {
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_H264EntropyMode,
                                    kVTH264EntropyMode_CAVLC) == kVTPropertyNotSupportedErr);
    }

    int32_t bitrate = 2500000;
    CFNumberRef brNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bitrate);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, brNum) == noErr);
    CFRelease(brNum);

    int32_t keyInt = 10;
    CFNumberRef kiNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &keyInt);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, kiNum) ==
           noErr);
    CFRelease(kiNum);

    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) ==
           noErr);
    assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);

    const OSType formats[4] = {
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        kCVPixelFormatType_32BGRA,
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
    };
    const uint32_t beforeEnc = transport.encodeCount;
    // Variable-rate capture: a timestamp gap reaches the time cap before the
    // frame cap. The forced key at frame 3 must restart both deadlines.
    const int ticks[] = {0, 1, 2, 3, 7, 9, 10, 11, 17};
    constexpr int count = sizeof(ticks) / sizeof(ticks[0]);
    auto setDuration = [&](double seconds) {
        CFNumberRef num = CFNumberCreate(nullptr, kCFNumberDoubleType, &seconds);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
                                    num) == noErr);
        CFRelease(num);
        CFNumberRef value = nullptr;
        assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
                                     nullptr, &value) == noErr);
        double actual = -1;
        assert(value && CFNumberGetValue(value, kCFNumberDoubleType, &actual));
        assert(actual == seconds);
        CFRelease(value);
    };
    setDuration(0.2);
    for (int i = 0; i < count; ++i) {
        if (i == 6) {
            setDuration(0.0);
            keyInt = 2;
            kiNum = CFNumberCreate(nullptr, kCFNumberSInt32Type, &keyInt);
            assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval,
                                        kiNum) == noErr);
            CFRelease(kiNum);
        }
        CVPixelBufferRef pb = makeTestPixelBuffer(640, 360, formats[i % 4]);
        CFDictionaryRef fprops = nullptr;
        if (i == 3) {
            const void *fk[1] = {kVTEncodeFrameOptionKey_ForceKeyFrame};
            const void *fv[1] = {kCFBooleanTrue};
            fprops = CFDictionaryCreate(kCFAllocatorDefault, fk, fv, 1,
                                        &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
        }
        st = VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(ticks[i], 30), CMTimeMake(1, 30),
                                             fprops, nullptr, nullptr);
        assert(st == noErr);
        if (fprops)
            CFRelease(fprops);
        CVPixelBufferRelease(pb);
    }
    assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
    VTCompressionSessionInvalidate(session);
    CFRelease(session);

    assert(transport.encodeCount - beforeEnc == count);
    assert(cap.lastStatus == noErr);
    assert(cap.samples.size() == count);

    for (size_t i = 0; i < count; ++i) {
        const auto &s = cap.samples[i];
        const bool expectIdr = (i == 0 || i == 3 || i == 5 || i == 7);
        assert(s.subType == codec);
        assert(s.hasDependsKey && s.dependsValue == !expectIdr);
        if (expectIdr) {
            // NullMoth keyframe sync-flag contract: key MUST be absent on keyframes!
            assert(!s.hasNotSyncKey);
        } else {
            assert(s.hasNotSyncKey && s.notSyncValue == true);
        }
        if (codec == kCMVideoCodecType_H264)
            assert(s.firstNalByte == (expectIdr ? 0x65u : 0x41u));
        else
            assert(((s.firstNalByte >> 1) & 0x3Fu) == (expectIdr ? 19u : 1u));
    }

    // 8-bit sessions must stay on the NV12 / 256B_D swizzle path.
    assert(transport.lastInputBitDepth == kColorBitDepth8);
    assert(transport.lastInputPacking == kColorPackingNv12);
    assert(transport.lastOutputBitDepth == kColorBitDepth8);
    assert(transport.lastCtxSwizzle == kRecSwizzle256BD);
}

void verifyRegisteredEncoderList() {
    // Host x86_64 VideoToolbox omits SupportedSelectionProperties from list results even though
    // static Info.plist metadata and registration supply it, and rejects LTRC before factory selection.
    CFArrayRef list = nullptr;
    assert(VTCopyVideoEncoderList(nullptr, &list) == noErr && list != nullptr);
    bool foundAvc = false;
    bool foundHevc = false;
    for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
        CFDictionaryRef entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, i));
        CFStringRef encoderId = static_cast<CFStringRef>(
            CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderID));
        if (!encoderId)
            continue;
        const bool avc = CFEqual(encoderId, CFSTR("org.nullarc.phxvcnvt.encoder.avc"));
        const bool hevc = CFEqual(encoderId, CFSTR("org.nullarc.phxvcnvt.encoder.hevc"));
        if (!avc && !hevc)
            continue;
        CFBooleanRef hardware = static_cast<CFBooleanRef>(
            CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated));
        assert(hardware && CFBooleanGetValue(hardware));
        foundAvc = foundAvc || avc;
        foundHevc = foundHevc || hevc;
    }
    CFRelease(list);
    assert(foundAvc && foundHevc);
}

void runHevcMain10Session(VtMockEncodeTransport &transport) {
    CaptureCtx cap;
    const void *specKeys[1] = {
        kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
    };
    const void *specVals[1] = {kCFBooleanTrue};
    CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, specKeys, specVals, 1,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);

    VTCompressionSessionRef session = nullptr;
    OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, 640, 360,
                                             kCMVideoCodecType_HEVC, spec, nullptr,
                                             kCFAllocatorDefault, &onEncodedFrame, &cap, &session);
    CFRelease(spec);
    assert(st == noErr && session != nullptr);

    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel,
                                kVTProfileLevel_HEVC_Main10_AutoLevel) == noErr);
    CFTypeRef prof = nullptr;
    assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_ProfileLevel,
                                 kCFAllocatorDefault, &prof) == noErr);
    assert(prof && CFEqual(prof, kVTProfileLevel_HEVC_Main10_AutoLevel));
    CFRelease(prof);

    int32_t bitrate = 2500000;
    CFNumberRef brNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bitrate);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, brNum) == noErr);
    CFRelease(brNum);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) ==
           noErr);
    assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);

    const uint32_t beforeEnc = transport.encodeCount;
    for (int i = 0; i < 2; ++i) {
        CVPixelBufferRef pb =
            makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
        assert(pb != nullptr);
        assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                               nullptr, nullptr, nullptr) == noErr);
        CVPixelBufferRelease(pb);
    }
    assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
    VTCompressionSessionInvalidate(session);
    CFRelease(session);

    assert(transport.encodeCount - beforeEnc == 2u);
    assert(cap.lastStatus == noErr);
    assert(cap.samples.size() == 2u);
    assert(cap.samples[0].subType == kCMVideoCodecType_HEVC);
    assert(cap.samples[0].hasNotSyncKey == false);
    assert(cap.samples[1].hasNotSyncKey && cap.samples[1].notSyncValue);
    assert(((cap.samples[0].firstNalByte >> 1) & 0x3Fu) == 19u);
    assert(((cap.samples[1].firstNalByte >> 1) & 0x3Fu) == 1u);

    // hvcC / SPS must describe HEVC Main10 (profile_idc 2, 10-bit luma/chroma).
    assert(!cap.hevcSps.empty());
    phx_vcn::HevcParser parser;
    assert(parser.parseNal(cap.hevcSps.data(), cap.hevcSps.size()).ok);
    const phx_vcn::HevcSps &sps = parser.sps(0);
    assert(sps.valid);
    assert(sps.generalProfileIdc == 2u);
    assert(sps.bitDepthLumaMinus8 == 2u && sps.bitDepthChromaMinus8 == 2u);
    assert(sps.maxBitDepth() == 10u);
    assert(sps.picWidthInLumaSamples == 640u && sps.picHeightInLumaSamples == 368u);

    // VCN 4.0.2 IB must use P010 input, 10-bit output and the 10-bit reconstruct swizzle.
    assert(transport.lastInputBitDepth == kColorBitDepth10);
    assert(transport.lastInputPacking == kColorPackingP010);
    assert(transport.lastOutputBitDepth == kColorBitDepth10);
    assert(transport.lastCtxSwizzle == kRecSwizzle10BitVcn4);
}

static CFNumberRef number(double value) {
    return CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &value);
}

static void setMaxDelay(VTCompressionSessionRef session, double value) {
    CFNumberRef n = number(value);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxFrameDelayCount, n) == noErr);
    CFRelease(n);
}

static int32_t copiedInt(VTCompressionSessionRef session, CFStringRef key) {
    CFTypeRef value = nullptr;
    assert(VTSessionCopyProperty(session, key, kCFAllocatorDefault, &value) == noErr);
    int32_t result = 0;
    assert(CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberSInt32Type, &result));
    CFRelease(value);
    return result;
}

static VTCompressionSessionRef createTestSession(FourCharCode codec, CaptureCtx *cap) {
    const void *keys[] = {kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder};
    const void *values[] = {kCFBooleanTrue};
    CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    VTCompressionSessionRef session = nullptr;
    assert(VTCompressionSessionCreate(kCFAllocatorDefault, 640, 360, codec, spec, nullptr,
                                      kCFAllocatorDefault, &onEncodedFrame, cap, &session) == noErr);
    CFRelease(spec);
    assert(session != nullptr);
    return session;
}

static void runP2AsyncAndRateControlTests(VtMockEncodeTransport &transport) {
    {
        CaptureCtx cap;
        auto session = createTestSession(kCMVideoCodecType_H264, &cap);
        const double badValues[] = {-2.0, 2.0, 1.5, std::numeric_limits<double>::quiet_NaN()};
        for (double badValue : badValues) {
            CFNumberRef bad = number(badValue);
            assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxFrameDelayCount, bad) ==
                   kVTParameterErr);
            CFRelease(bad);
        }
        for (double accepted : {0.0, 1.0, -1.0}) {
            setMaxDelay(session, accepted);
            assert(copiedInt(session, kVTCompressionPropertyKey_MaxFrameDelayCount) ==
                   static_cast<int32_t>(accepted));
        }
        CFRelease(session);
    }
    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        for (int32_t delay : {1, -1}) {
            CaptureCtx cap;
            auto session = createTestSession(codec, &cap);
            setMaxDelay(session, delay);
            assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);
            std::vector<VTEncodeInfoFlags> flags;
            const size_t vaStart = transport.submittedBitstreamVas.size();
            for (int i = 0; i < 4; ++i) {
                auto pb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
                VTEncodeInfoFlags info = 0;
                assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(i, 30),
                                                       CMTimeMake(1, 30), nullptr, nullptr, &info) == noErr);
                flags.push_back(info);
                CVPixelBufferRelease(pb);
                assert(copiedInt(session, kVTCompressionPropertyKey_NumberOfPendingFrames) == 1);
                assert(cap.samples.size() == static_cast<size_t>(i));
            }
            assert((flags[0] & kVTEncodeInfo_Asynchronous) != 0);
            assert(cap.samples.size() == 3u);
            assert(cap.samples[0].pts.value == 0 && cap.samples[0].pts.timescale == 30);
            assert(!cap.samples[0].hasNotSyncKey && cap.samples[0].hasDependsKey &&
                   !cap.samples[0].dependsValue);
            assert(transport.submittedBitstreamVas[vaStart] !=
                   transport.submittedBitstreamVas[vaStart + 1]);
            assert(transport.submittedFeedbackVas[vaStart] !=
                   transport.submittedFeedbackVas[vaStart + 1]);
            assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
            assert(cap.samples.size() == 4u);
            for (int i = 0; i < 4; ++i) {
                assert(cap.samples[i].pts.value == i);
                if (i > 0)
                    assert(cap.samples[i].hasNotSyncKey && cap.samples[i].dependsValue);
            }
            VTCompressionSessionInvalidate(session);
            CFRelease(session);
        }
    }

    {
        CaptureCtx cap;
        auto session = createTestSession(kCMVideoCodecType_H264, &cap);
        setMaxDelay(session, 1);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);
        auto pb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        VTEncodeInfoFlags info = 0;
        assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 30), CMTimeMake(1, 30),
                                               nullptr, nullptr, &info) == noErr);
        CVPixelBufferRelease(pb);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
        assert(cap.samples.size() == 1u);
    }

    {
        CaptureCtx cap;
        auto session = createTestSession(kCMVideoCodecType_H264, &cap);
        setMaxDelay(session, 1);
        CFNumberRef seconds = number(1.0);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
                                    seconds) == noErr);
        CFRelease(seconds);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);
        const double times[] = {0.0, 0.033, 0.066, 1.05};
        for (double t : times) {
            auto pb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMakeWithSeconds(t, 1000),
                                                   CMTimeMake(1, 30), nullptr, nullptr, nullptr) == noErr);
            CVPixelBufferRelease(pb);
        }
        assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
        assert(cap.samples.size() == 4u);
        assert(!cap.samples[0].hasNotSyncKey && cap.samples[1].hasNotSyncKey &&
               cap.samples[2].hasNotSyncKey && !cap.samples[3].hasNotSyncKey);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
    }

    {
        CaptureCtx cap;
        auto session = createTestSession(kCMVideoCodecType_H264, &cap);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
        setMaxDelay(session, 1);
        int32_t bitrate = 4000000;
        CFNumberRef br = CFNumberCreate(nullptr, kCFNumberSInt32Type, &bitrate);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, br) == noErr);
        CFRelease(br);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);
        auto pb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 30), CMTimeMake(1, 30),
                                               nullptr, nullptr, nullptr) == noErr);
        CVPixelBufferRelease(pb);
        assert(transport.lastLowLatency == 1000u);
        assert(transport.lastRcPeakBps == 5000000u && transport.lastRcVbvBits == 800000u);
        assert(copiedInt(session, kVTCompressionPropertyKey_NumberOfPendingFrames) == 0);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
    }

    {
        CaptureCtx cap;
        auto session = createTestSession(kCMVideoCodecType_H264, &cap);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate,
                                    number(4000000.0)) == noErr);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);
        auto pb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 30), CMTimeMake(1, 30),
                                               nullptr, nullptr, nullptr) == noErr);
        CVPixelBufferRelease(pb);
        assert(transport.lastRcPeakBps == 6000000u && transport.lastRcVbvBits == 4000000u);
        int32_t fps = 60;
        CFNumberRef fpsNum = CFNumberCreate(nullptr, kCFNumberSInt32Type, &fps);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, fpsNum) == noErr);
        CFRelease(fpsNum);
        assert(transport.lastRcFpsNum == 60u && transport.lastRcFpsDen == 1u);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
    }

    {
        CaptureCtx cap;
        auto session = createTestSession(kCMVideoCodecType_H264, &cap);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate,
                                    number(4000000.0)) == noErr);
        double limitsData[] = {1000000.0, 1.0};
        CFNumberRef bytes = number(limitsData[0]);
        CFNumberRef secs = number(limitsData[1]);
        const void *items[] = {bytes, secs};
        CFArrayRef limits = CFArrayCreate(nullptr, items, 2, &kCFTypeArrayCallBacks);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, limits) == noErr);
        CFRelease(limits);
        CFRelease(bytes);
        CFRelease(secs);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);
        auto pb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 30), CMTimeMake(1, 30),
                                               nullptr, nullptr, nullptr) == noErr);
        CVPixelBufferRelease(pb);
        assert(transport.lastRcPeakBps == 8000000u && transport.lastRcVbvBits == 4000000u);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
    }

    {
        CaptureCtx cap;
        auto session = createTestSession(kCMVideoCodecType_H264, &cap);
        setMaxDelay(session, 1);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);
        auto pb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 30), CMTimeMake(1, 30),
                                               nullptr, nullptr, nullptr) == noErr);
        CVPixelBufferRelease(pb);
        double limitsData[] = {750000.0, 0.5};
        CFNumberRef bytes = number(limitsData[0]);
        CFNumberRef secs = number(limitsData[1]);
        const void *items[] = {bytes, secs};
        CFArrayRef limits = CFArrayCreate(nullptr, items, 2, &kCFTypeArrayCallBacks);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, limits) == noErr);
        CFRelease(limits);
        CFRelease(bytes);
        CFRelease(secs);
        assert(cap.samples.size() == 1u);
        assert(transport.lastRcPeakBps == 12000000u && transport.lastRcVbvBits == 6000000u);
        int32_t fps = 60;
        CFNumberRef fpsNum = CFNumberCreate(nullptr, kCFNumberSInt32Type, &fps);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, fpsNum) == noErr);
        CFRelease(fpsNum);
        assert(transport.lastRcFpsNum == 60u);
        const int32_t previous = copiedInt(session, kVTCompressionPropertyKey_AverageBitRate);
        transport.failNextRcReinit = true;
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate,
                                    number(9000000.0)) == kVTVideoEncoderMalfunctionErr);
        assert(copiedInt(session, kVTCompressionPropertyKey_AverageBitRate) == previous);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
    }
}

// Stage 3C-2 regression: encEncodeFrame() MUST return noErr after calling
// VTEncoderSessionEmitEncodedFrame(..., errStatus, 0, nullptr). Returning a non-zero OSStatus after
// emitting causes VideoToolbox to double-claim the already-completed frame token (logging
// "Unrecognised VTVideoEncoderFrame token") and surface an error from VTCompressionSessionEncodeFrame
// in addition to delivering the error status via the output callback.
void runEncoderErrorPathTokenContract(VtMockEncodeTransport &transport) {
    // Case 1: openEncoderLocked() fails on frame 0 (e.g., transport allocation / session open failure)
    // -> frame 0 and subsequent frames hit s->failed, emit malfunction error once per frame, and
    // VTCompressionSessionEncodeFrame still receives noErr from encEncodeFrame().
    {
        CaptureCtx cap;
        const void *specKeys[1] = {
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
        };
        const void *specVals[1] = {kCFBooleanTrue};
        CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, specKeys, specVals, 1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
        VTCompressionSessionRef session = nullptr;
        OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, 640, 360,
                                                 kCMVideoCodecType_HEVC, spec, nullptr,
                                                 kCFAllocatorDefault, &onEncodedFrame, &cap,
                                                 &session);
        CFRelease(spec);
        assert(st == noErr && session != nullptr);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);

        transport.failAllocate = true;
        for (int i = 0; i < 4; ++i) {
            CVPixelBufferRef pb =
                makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            st = VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                                 nullptr, nullptr, nullptr);
            assert(st == noErr);
            CVPixelBufferRelease(pb);
        }
        assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
        transport.failAllocate = false;

        assert(cap.samples.empty());
        assert(cap.statuses.size() == 4u);
        for (OSStatus s : cap.statuses)
            assert(s == kVTVideoEncoderMalfunctionErr);
    }

    // Case 2: session opens cleanly, then per-frame submit fails -> error emitted once per frame
    // and encEncodeFrame() still returns noErr to VideoToolbox.
    {
        CaptureCtx cap;
        const void *specKeys[1] = {
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
        };
        const void *specVals[1] = {kCFBooleanTrue};
        CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, specKeys, specVals, 1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
        VTCompressionSessionRef session = nullptr;
        OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, 640, 360,
                                                 kCMVideoCodecType_H264, spec, nullptr,
                                                 kCFAllocatorDefault, &onEncodedFrame, &cap,
                                                 &session);
        CFRelease(spec);
        assert(st == noErr && session != nullptr);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);

        // Encode frame 0 cleanly to open the encoder session.
        CVPixelBufferRef pb0 =
            makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        assert(VTCompressionSessionEncodeFrame(session, pb0, CMTimeMake(0, 30), CMTimeMake(1, 30),
                                               nullptr, nullptr, nullptr) == noErr);
        CVPixelBufferRelease(pb0);

        // Now fail transport submit for frames 1 and 2.
        transport.failSubmit = true;
        for (int i = 1; i <= 2; ++i) {
            CVPixelBufferRef pb =
                makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            st = VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                                 nullptr, nullptr, nullptr);
            assert(st == noErr);
            CVPixelBufferRelease(pb);
        }
        transport.failSubmit = false;
        assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);

        assert(cap.samples.size() == 1u);
        assert(cap.statuses.size() == 3u);
        assert(cap.statuses[0] == noErr);
        assert(cap.statuses[1] == kVTVideoEncoderMalfunctionErr);
        assert(cap.statuses[2] == kVTVideoEncoderMalfunctionErr);
    }

    // VCN completed a frame, but VT cannot deliver a sample without a slice.
    // Resume with an IDR, then allow prediction from that delivered frame.
    {
        CaptureCtx cap;
        VTCompressionSessionRef session = nullptr;
        assert(VTCompressionSessionCreate(nullptr, 640, 360, kCMVideoCodecType_H264,
                                           nullptr, nullptr, nullptr, onEncodedFrame, &cap,
                                           &session) == noErr);
        for (int i = 0; i < 4; ++i) {
            transport.emitAudOnly = i == 1;
            CVPixelBufferRef pb = makeTestPixelBuffer(
                640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(i, 30),
                                                   CMTimeMake(1, 30), nullptr, nullptr,
                                                   nullptr) == noErr);
            CVPixelBufferRelease(pb);
        }
        assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
        assert(cap.statuses.size() == 4 && cap.statuses[1] == kVTVideoEncoderMalfunctionErr);
        assert(cap.samples.size() == 3);
        assert(cap.samples[0].firstNalByte == 0x65 && cap.samples[1].firstNalByte == 0x65);
        assert(cap.samples[2].firstNalByte == 0x41);
    }
}

// UU Remote host geometry matrix: the server requests 1728x1080 (ScreenCaptureKit 1280x800
// @2x cropped/scaled rate-control geometry) and ordinary 1080p. Both must select the VCN hardware
// encoder and encode a frame at H.264 and HEVC separately through the public VTCompressionSession
// property/selection path, with all standard low-latency-without-LTRC properties accepted.
void runResolutionMatrix(VtMockEncodeTransport &transport) {
    const struct {
        FourCharCode codec;
        uint32_t width;
        uint32_t height;
        CFStringRef profile;
    } cases[] = {
        {kCMVideoCodecType_H264, 1728, 1080, kVTProfileLevel_H264_High_AutoLevel},
        {kCMVideoCodecType_H264, 1920, 1080, kVTProfileLevel_H264_High_AutoLevel},
        {kCMVideoCodecType_HEVC, 1728, 1080, kVTProfileLevel_HEVC_Main_AutoLevel},
        {kCMVideoCodecType_HEVC, 1920, 1080, kVTProfileLevel_HEVC_Main_AutoLevel},
    };
    for (const auto &c : cases) {
        CaptureCtx cap;
        const void *specKeys[1] = {
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
        };
        const void *specVals[1] = {kCFBooleanTrue};
        CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, specKeys, specVals, 1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
        VTCompressionSessionRef session = nullptr;
        OSStatus st = VTCompressionSessionCreate(
            kCFAllocatorDefault, static_cast<int32_t>(c.width), static_cast<int32_t>(c.height),
            c.codec, spec, nullptr, kCFAllocatorDefault, &onEncodedFrame, &cap, &session);
        CFRelease(spec);
        assert(st == noErr && session != nullptr);

        CFBooleanRef hw = nullptr;
        assert(VTSessionCopyProperty(session,
                                     kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                     kCFAllocatorDefault, &hw) == noErr);
        assert(hw == kCFBooleanTrue);
        CFRelease(hw);

        int32_t bitrate = 4000000;
        CFNumberRef br = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bitrate);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, br) ==
               noErr);
        CFRelease(br);
        int32_t fps = 60;
        CFNumberRef fnum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fps);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, fnum) ==
               noErr);
        CFRelease(fnum);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) ==
               noErr);
        assert(VTSessionSetProperty(
                   session, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                   kCFBooleanTrue) == noErr);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering,
                                    kCFBooleanFalse) == noErr);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, c.profile) ==
               noErr);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);

        const uint32_t beforeEnc = transport.encodeCount;
        CVPixelBufferRef pb = makeTestPixelBuffer(c.width, c.height,
                                                  kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 60), CMTimeMake(1, 60),
                                               nullptr, nullptr, nullptr) == noErr);
        CVPixelBufferRelease(pb);
        assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);

        assert(transport.encodeCount - beforeEnc == 1u);
        assert(cap.statuses.size() == 1u && cap.statuses[0] == noErr);
        assert(cap.samples.size() == 1u && cap.samples[0].subType == c.codec);
    }
}

// Platform boundary regression (verified against the macOS 26 SDK): -12902 is kVTParameterErr.
// VideoProcessing's VCPRateControlSession runs before encoder factory selection and rejects
// EnableLowLatencyRateControl on this x86 host ("Hardware support is not available" for H.264,
// "hvc1 is not supported on x86" for HEVC). This test is explicitly the FORCED-REGISTRATION
// path: main() calls NVEncVT_Register first and injects the mock transport, then requests LTRC
// and verifies the rejection leaves no factory call/transport use before creating the normal
// (non-LTRC) fallback session at the same geometry and encoding one mock frame.
void runForcedFallbackAfterLtrc(VtMockEncodeTransport &transport,
                                uint32_t (*factoryCalls)(uint32_t)) {
    const struct {
        FourCharCode codec;
        uint32_t width;
        uint32_t height;
        CFStringRef profile;
    } cases[] = {
        {kCMVideoCodecType_H264, 1728, 1080, kVTProfileLevel_H264_High_AutoLevel},
        {kCMVideoCodecType_H264, 1920, 1080, kVTProfileLevel_H264_High_AutoLevel},
        {kCMVideoCodecType_HEVC, 1728, 1080, kVTProfileLevel_HEVC_Main_AutoLevel},
        {kCMVideoCodecType_HEVC, 1920, 1080, kVTProfileLevel_HEVC_Main_AutoLevel},
    };
    for (const auto &c : cases) {
        // 1. Low-latency request must fail closed before the encoder factory runs.
        CaptureCtx llCap;
        const void *llKeys[2] = {
            kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
        };
        const void *llVals[2] = {kCFBooleanTrue, kCFBooleanTrue};
        CFDictionaryRef llSpec = CFDictionaryCreate(kCFAllocatorDefault, llKeys, llVals, 2,
                                                    &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
        VTCompressionSessionRef llSession = nullptr;
        const uint32_t callsBefore = factoryCalls(static_cast<uint32_t>(c.codec));
        const uint32_t encBefore = transport.encodeCount;
        OSStatus st = VTCompressionSessionCreate(
            kCFAllocatorDefault, static_cast<int32_t>(c.width), static_cast<int32_t>(c.height),
            c.codec, llSpec, nullptr, kCFAllocatorDefault, &onEncodedFrame, &llCap, &llSession);
        CFRelease(llSpec);
        if (st == noErr && llSession != nullptr) {
            // If a future OS makes LTRC selectable, accept and clean it up; the fallback session
            // below is still exercised separately.
            CFBooleanRef hw = nullptr;
            assert(VTSessionCopyProperty(
                       llSession, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                       kCFAllocatorDefault, &hw) == noErr);
            assert(hw == kCFBooleanTrue);
            if (hw)
                CFRelease(hw);
            VTCompressionSessionInvalidate(llSession);
            CFRelease(llSession);
        } else {
            assert(st == kVTParameterErr);
            assert(llSession == nullptr);
            assert(factoryCalls(static_cast<uint32_t>(c.codec)) == callsBefore);
            assert(transport.encodeCount == encBefore);
            assert(llCap.samples.empty() && llCap.statuses.empty());
        }

        // 2. Normal hardware fallback after that rejection: selects our VCN encoder and reaches
        // the CPU mock transport through the public VTCompressionSession property path.
        CaptureCtx cap;
        const void *fbKeys[1] = {
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
        };
        const void *fbVals[1] = {kCFBooleanTrue};
        CFDictionaryRef fbSpec = CFDictionaryCreate(kCFAllocatorDefault, fbKeys, fbVals, 1,
                                                    &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
        VTCompressionSessionRef session = nullptr;
        const uint32_t fbCallsBefore = factoryCalls(static_cast<uint32_t>(c.codec));
        const uint32_t fbEncBefore = transport.encodeCount;
        st = VTCompressionSessionCreate(
            kCFAllocatorDefault, static_cast<int32_t>(c.width), static_cast<int32_t>(c.height),
            c.codec, fbSpec, nullptr, kCFAllocatorDefault, &onEncodedFrame, &cap, &session);
        CFRelease(fbSpec);
        assert(st == noErr && session != nullptr);

        CFBooleanRef hw = nullptr;
        assert(VTSessionCopyProperty(session,
                                     kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                     kCFAllocatorDefault, &hw) == noErr);
        assert(hw == kCFBooleanTrue);
        CFRelease(hw);

        int32_t bitrate = 4000000;
        CFNumberRef br = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bitrate);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, br) ==
               noErr);
        CFRelease(br);
        int32_t fps = 60;
        CFNumberRef fnum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fps);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, fnum) ==
               noErr);
        CFRelease(fnum);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) ==
               noErr);
        assert(VTSessionSetProperty(
                   session, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                   kCFBooleanTrue) == noErr);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering,
                                    kCFBooleanFalse) == noErr);
        assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, c.profile) ==
               noErr);
        assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);

        CVPixelBufferRef pb = makeTestPixelBuffer(c.width, c.height,
                                                  kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 60), CMTimeMake(1, 60),
                                               nullptr, nullptr, nullptr) == noErr);
        CVPixelBufferRelease(pb);
        assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);

        assert(transport.encodeCount - fbEncBefore == 1u);
        assert(factoryCalls(static_cast<uint32_t>(c.codec)) == fbCallsBefore + 1u);
        assert(cap.statuses.size() == 1u && cap.statuses[0] == noErr);
        assert(cap.samples.size() == 1u && cap.samples[0].subType == c.codec);
    }
}

// No-registration / no-staged-install boundary. This mode does NOT call NVEncVT_Register and
// does NOT call a static factory directly; it only injects the mock transport so any accidental
// factory reach would be visible. Main() sets NVMTL_VCNVT=0 so the live NVMTLDriver does not
// auto-register a provider and the static plug-in gate would also fail closed. This documents
// that ordinary VideoToolbox selection cannot reach the staged encoder entries without the
// bundle being installed in /Library/Video/Plug-Ins (or an equivalent stock scan path).
void runNoRegistrationFallbackMatrix(VtMockEncodeTransport &transport,
                                     uint32_t (*factoryCalls)(uint32_t),
                                     int (*liveObjects)(void)) {
    const struct {
        FourCharCode codec;
        uint32_t width;
        uint32_t height;
    } cases[] = {
        {kCMVideoCodecType_H264, 1728, 1080},
        {kCMVideoCodecType_H264, 1920, 1080},
        {kCMVideoCodecType_HEVC, 1728, 1080},
        {kCMVideoCodecType_HEVC, 1920, 1080},
    };
    for (const auto &c : cases) {
        for (int lowLatency = 1; lowLatency >= 0; --lowLatency) {
            CaptureCtx cap;
            const void *specKeys[2] = {
                kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
                kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
            };
            const void *specVals[2] = {kCFBooleanTrue, kCFBooleanTrue};
            CFDictionaryRef spec = CFDictionaryCreate(
                kCFAllocatorDefault, specKeys, specVals, lowLatency ? 2 : 1,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            VTCompressionSessionRef session = nullptr;
            const uint32_t callsBefore = factoryCalls(static_cast<uint32_t>(c.codec));
            const uint32_t encBefore = transport.encodeCount;
            const OSStatus st = VTCompressionSessionCreate(
                kCFAllocatorDefault, static_cast<int32_t>(c.width),
                static_cast<int32_t>(c.height), c.codec, spec, nullptr, kCFAllocatorDefault,
                &onEncodedFrame, &cap, &session);
            CFRelease(spec);
            if (lowLatency) {
                assert(st == kVTParameterErr);
            } else {
                // No encoder is registered/discovered in this hermetic mode: RequireHardware
                // must fail closed rather than selecting a software encoder or touching mock VCN.
                assert(st != noErr);
            }
            assert(session == nullptr);
            assert(transport.encodeCount == encBefore);
            assert(factoryCalls(static_cast<uint32_t>(c.codec)) == callsBefore);
            assert(liveObjects() == 0);
            assert(cap.samples.empty() && cap.statuses.empty());
        }
    }
}


// ---- Independent-process production late-registration verification ----------------------------
// These helpers use the real VTCompressionSessionCreate call chain. A tiny probe VTVideoEncoder
// registered through VTRegisterVideoEncoderWithInfo is requested by explicit EncoderID; its
// factory runs inside VideoToolbox's session-creation call and invokes the production one-shot
// NMXVT_Register entry once. No synthetic function/stack name is used. All actual VCN sessions
// below use the CPU mock transport; the probe factory always returns -12908 and never encodes.

using LateRegisterFn = int (*)(int);
static LateRegisterFn g_prodLateRegister = nullptr;
static std::atomic<int> g_prodLateRegisterCalls{0};
static std::atomic<int> g_prodLateRegisterRc{-9999};
static std::atomic<int> g_prodActualRegisterCalls{0};
static std::atomic<int> g_prodProbeFactoryCalls{0};

static OSStatus productionLateProbeFactory(FourCharCode codec, CFAllocatorRef allocator,
                                           void **instanceOut) {
    (void)codec;
    (void)allocator;
    if (instanceOut)
        *instanceOut = nullptr;
    g_prodProbeFactoryCalls.fetch_add(1, std::memory_order_acq_rel);
    if (g_prodLateRegister && g_prodLateRegisterCalls.fetch_add(1, std::memory_order_acq_rel) == 0) {
        g_prodActualRegisterCalls.fetch_add(1, std::memory_order_acq_rel);
        g_prodLateRegisterRc.store(g_prodLateRegister(1500), std::memory_order_release);
    }
    return kVTCouldNotFindVideoEncoderErr;
}

static constexpr const char *kProductionLateProbeID = "org.nullarc.item320.late-probe.avc";

static void installProductionLateProbe(void) {
    CFMutableDictionaryRef info = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    assert(info != nullptr);
    CFDictionarySetValue(info, CFSTR("CMClassImplementationID"),
                         CFSTR("org.nullarc.item320.late-probe.avc"));
    int rating = 1;
    CFNumberRef ratingNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &rating);
    assert(ratingNum != nullptr);
    CFDictionarySetValue(info, CFSTR("VTRating"), ratingNum);
    CFRelease(ratingNum);
    CFDictionarySetValue(info, CFSTR("VTIsHardwareAccelerated"), kCFBooleanFalse);
    const OSStatus st = VTRegisterVideoEncoderWithInfo(
        kCMVideoCodecType_H264, info, reinterpret_cast<void *>(&productionLateProbeFactory));
    CFRelease(info);
    assert(st == noErr);
}

static void resetProductionLateProbeState(LateRegisterFn registerFn) {
    g_prodLateRegister = registerFn;
    g_prodLateRegisterCalls.store(0);
    g_prodLateRegisterRc.store(-9999);
    g_prodActualRegisterCalls.store(0);
    g_prodProbeFactoryCalls.store(0);
}

// First real VTCompressionSessionCreate in this process requests the probe encoder by explicit ID;
// VideoToolbox invokes productionLateProbeFactory inside the create call, which runs the production
// one-shot NMXVT_Register path on the real call stack.
static void triggerProductionOneShotRegistration(LateRegisterFn registerFn) {
    resetProductionLateProbeState(registerFn);
    installProductionLateProbe();

    CFMutableDictionaryRef spec = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    assert(spec != nullptr);
    CFStringRef probeId = CFStringCreateWithCString(kCFAllocatorDefault, kProductionLateProbeID,
                                                    kCFStringEncodingUTF8);
    assert(probeId != nullptr);
    CFDictionarySetValue(spec, kVTVideoEncoderSpecification_EncoderID, probeId);
    CFRelease(probeId);

    CaptureCtx cap;
    VTCompressionSessionRef session = nullptr;
    const OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, 1728, 1080, kCMVideoCodecType_H264, spec, nullptr,
        kCFAllocatorDefault, &onEncodedFrame, &cap, &session);
    CFRelease(spec);
    if (session) {
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
    }
    assert(g_prodProbeFactoryCalls.load() >= 1);
    assert(g_prodActualRegisterCalls.load() == 1);
    assert(g_prodLateRegisterRc.load() == 0);
    assert(cap.samples.empty());
    printf("production_late_trigger create_status=%d probe_calls=%d nmxvt_calls=%d actual_register_calls=%d nmxvt_rc=%d\n",
           (int)st, g_prodProbeFactoryCalls.load(), g_prodLateRegisterCalls.load(),
           g_prodActualRegisterCalls.load(), g_prodLateRegisterRc.load());
}

enum class EncoderSpecMode { Default, Explicit, EnableHW, RequireHW };

static CFDictionaryRef makeEncoderSpec(EncoderSpecMode mode, FourCharCode codec) {
    if (mode == EncoderSpecMode::Default)
        return nullptr;
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    assert(d != nullptr);
    if (mode == EncoderSpecMode::Explicit) {
        const char *id = codec == kCMVideoCodecType_H264
                             ? "org.nullarc.phxvcnvt.encoder.avc"
                             : "org.nullarc.phxvcnvt.encoder.hevc";
        CFStringRef sid = CFStringCreateWithCString(kCFAllocatorDefault, id, kCFStringEncodingUTF8);
        assert(sid != nullptr);
        CFDictionarySetValue(d, kVTVideoEncoderSpecification_EncoderID, sid);
        CFRelease(sid);
    } else if (mode == EncoderSpecMode::EnableHW) {
        CFDictionarySetValue(d, kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
                             kCFBooleanTrue);
    } else {
        CFDictionarySetValue(d, kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
                             kCFBooleanTrue);
    }
    return d;
}

static void assertSelectedEncoder(VTCompressionSessionRef session, const char *expectedId,
                                  bool expectHardware) {
    CFTypeRef idVal = nullptr;
    assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, kCFAllocatorDefault,
                                 &idVal) == noErr &&
           idVal && CFGetTypeID(idVal) == CFStringGetTypeID());
    char idBuf[256] = {0};
    assert(CFStringGetCString(static_cast<CFStringRef>(idVal), idBuf, sizeof(idBuf),
                              kCFStringEncodingUTF8));
    CFRelease(idVal);
    assert(strcmp(idBuf, expectedId) == 0);
    CFBooleanRef hw = nullptr;
    assert(VTSessionCopyProperty(session,
                                 kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                 kCFAllocatorDefault, &hw) == noErr &&
           hw != nullptr);
    assert((hw == kCFBooleanTrue) == expectHardware);
    CFRelease(hw);
}

static std::vector<std::vector<uint8_t>> runSelectionAndMockEncode(
    FourCharCode codec, uint32_t width, uint32_t height, EncoderSpecMode mode,
    VtMockEncodeTransport &transport, uint32_t (*factoryCalls)(uint32_t),
    int (*liveObjects)(void)) {
    CFDictionaryRef spec = makeEncoderSpec(mode, codec);
    CaptureCtx cap;
    const uint32_t callsBefore = factoryCalls(static_cast<uint32_t>(codec));
    const uint32_t encBefore = transport.encodeCount;
    VTCompressionSessionRef session = nullptr;
    const OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, static_cast<int32_t>(width), static_cast<int32_t>(height), codec,
        spec, nullptr, kCFAllocatorDefault, &onEncodedFrame, &cap, &session);
    if (spec)
        CFRelease(spec);
    assert(st == noErr && session != nullptr);
    const char *want = codec == kCMVideoCodecType_H264 ? "org.nullarc.phxvcnvt.encoder.avc"
                                                       : "org.nullarc.phxvcnvt.encoder.hevc";
    assertSelectedEncoder(session, want, true);

    int32_t bitrate = 4000000;
    CFNumberRef br = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bitrate);
    assert(br != nullptr);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, br) == noErr);
    CFRelease(br);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) ==
           noErr);
    assert(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);

    CVPixelBufferRef pb =
        makeTestPixelBuffer(width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 60), CMTimeMake(1, 60),
                                           nullptr, nullptr, nullptr) == noErr);
    CVPixelBufferRelease(pb);
    assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
    VTCompressionSessionInvalidate(session);
    CFRelease(session);

    assert(transport.encodeCount - encBefore == 1u);
    assert(factoryCalls(static_cast<uint32_t>(codec)) == callsBefore + 1u);
    assert(liveObjects() == 0);
    assert(cap.statuses.size() == 1u && cap.statuses[0] == noErr);
    assert(cap.samples.size() == 1u && cap.samples[0].subType == codec);
    assert(!cap.parameterSets.empty());
    return cap.parameterSets;
}

static void runLtrcRejectThenAutoFallback(FourCharCode codec, uint32_t width, uint32_t height,
                                          VtMockEncodeTransport &transport,
                                          uint32_t (*factoryCalls)(uint32_t),
                                          int (*liveObjects)(void)) {
    // UU's low-latency request is rejected -12902 before encoder selection; both the LTRC-only
    // and LTRC+RequireHardware forms must leave state untouched, then a normal nil-spec session
    // must auto-select VCN and encode through the mock transport.
    for (int includeRequireHW = 0; includeRequireHW <= 1; ++includeRequireHW) {
        const void *keys[2] = {
            kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
        };
        const void *vals[2] = {kCFBooleanTrue, kCFBooleanTrue};
        CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, keys, vals,
                                                  includeRequireHW ? 2 : 1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
        assert(spec != nullptr);
        CaptureCtx cap;
        VTCompressionSessionRef session = nullptr;
        const uint32_t callsBefore = factoryCalls(static_cast<uint32_t>(codec));
        const uint32_t encBefore = transport.encodeCount;
        const OSStatus st = VTCompressionSessionCreate(
            kCFAllocatorDefault, static_cast<int32_t>(width), static_cast<int32_t>(height), codec,
            spec, nullptr, kCFAllocatorDefault, &onEncodedFrame, &cap, &session);
        CFRelease(spec);
        assert(st == kVTParameterErr && session == nullptr);
        assert(factoryCalls(static_cast<uint32_t>(codec)) == callsBefore);
        assert(transport.encodeCount == encBefore);
        assert(liveObjects() == 0);
        assert(cap.samples.empty() && cap.statuses.empty());
    }
    const auto sets =
        runSelectionAndMockEncode(codec, width, height, EncoderSpecMode::Default, transport,
                                  factoryCalls, liveObjects);
    assert(!sets.empty());
}

static void assertDefaultAppleSelection(FourCharCode codec, uint32_t width, uint32_t height,
                                        VtMockEncodeTransport &transport,
                                        uint32_t (*factoryCalls)(uint32_t),
                                        int (*liveObjects)(void)) {
    const uint32_t callsBefore = factoryCalls(static_cast<uint32_t>(codec));
    const uint32_t encBefore = transport.encodeCount;
    CaptureCtx cap;
    VTCompressionSessionRef session = nullptr;
    const OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, static_cast<int32_t>(width), static_cast<int32_t>(height), codec,
        nullptr, nullptr, kCFAllocatorDefault, &onEncodedFrame, &cap, &session);
    assert(st == noErr && session != nullptr);
    CFTypeRef idVal = nullptr;
    if (VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, kCFAllocatorDefault,
                              &idVal) == noErr &&
        idVal && CFGetTypeID(idVal) == CFStringGetTypeID()) {
        char idBuf[256] = {0};
        assert(CFStringGetCString(static_cast<CFStringRef>(idVal), idBuf, sizeof(idBuf),
                                  kCFStringEncodingUTF8));
        assert(strncmp(idBuf, "org.nullarc", 11) != 0);
        CFRelease(idVal);
    } else {
        assert(idVal == nullptr);
    }
    CFBooleanRef hw = nullptr;
    if (VTSessionCopyProperty(session,
                              kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                              kCFAllocatorDefault, &hw) == noErr &&
        hw) {
        assert(hw != kCFBooleanTrue);
        CFRelease(hw);
    }
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
    assert(factoryCalls(static_cast<uint32_t>(codec)) <= callsBefore + 1u);
    assert(transport.encodeCount == encBefore);
    assert(liveObjects() == 0);
    assert(cap.samples.empty() && cap.statuses.empty());
}

static void runProductionLateAllowed(const char *processName, LateRegisterFn nmxvtRegister,
                                     void (*setTransport)(void *), int (*isRegistered)(void),
                                     uint32_t (*factoryCalls)(uint32_t),
                                     int (*liveObjects)(void)) {
    setprogname(processName);
    printf("production_late_process=%s\n", getprogname());
    assert(isRegistered() == 0);
    triggerProductionOneShotRegistration(nmxvtRegister);
    assert(isRegistered() == 1);
    assert(factoryCalls(0) == 0);
    assert(liveObjects() == 0);

    VtMockEncodeTransport transport;
    setTransport(&transport);

    // First and subsequent real sessions after late one-shot registration: auto/default and
    // explicit EncoderID, plus EnableHW/RequireHW, for both H.264 and HEVC at both UU geometries.
    // The first successful session per codec/geometry defines the parameter-set baseline for all
    // later sessions at that geometry (same encoder and identical SPS/PPS/VPS).
    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        for (uint32_t widthHeight : {1728u, 1920u}) {
            const auto firstSets = runSelectionAndMockEncode(
                codec, widthHeight, 1080, EncoderSpecMode::Default, transport, factoryCalls,
                liveObjects);
            assert(!firstSets.empty());
            for (EncoderSpecMode mode : {EncoderSpecMode::Default, EncoderSpecMode::Explicit,
                                         EncoderSpecMode::EnableHW, EncoderSpecMode::RequireHW}) {
                const auto sets = runSelectionAndMockEncode(codec, widthHeight, 1080, mode,
                                                            transport, factoryCalls, liveObjects);
                assert(sets == firstSets);
            }
        }
    }

    // Existing end-to-end CPU-mock encode paths (multi-frame, P010, sync flags, error paths).
    runCodecSession(kCMVideoCodecType_H264, transport);
    runCodecSession(kCMVideoCodecType_HEVC, transport);
    runHevcMain10Session(transport);
    runP2AsyncAndRateControlTests(transport);
    runResolutionMatrix(transport);

    // LTRC + RequireHardware still fails -12902 before selection; the normal non-LTRC fallback
    // then selects VCN and encodes through the mock transport for all four geometries. Also check
    // LTRC-only rejection followed by automatic nil-spec selection at both UU geometries.
    runForcedFallbackAfterLtrc(transport, factoryCalls);
    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        for (uint32_t widthHeight : {1728u, 1920u}) {
            runLtrcRejectThenAutoFallback(codec, widthHeight, 1080, transport, factoryCalls,
                                         liveObjects);
        }
    }
    assert(liveObjects() == 0);

    // Duplicate registration is safe and does not touch factory/transport/live state.
    const uint32_t callsBeforeDup = factoryCalls(0);
    assert(nmxvtRegister(1500) == 0);
    assert(nmxvtRegister(1500) == 0);
    assert(isRegistered() == 1);
    assert(factoryCalls(0) == callsBeforeDup);
    assert(liveObjects() == 0);
    runSelectionAndMockEncode(kCMVideoCodecType_H264, 1728, 1080, EncoderSpecMode::Default,
                              transport, factoryCalls, liveObjects);

    // Failure fallback: with the transport removed, the registered VCN factory declines
    // (PhxVcnVtEncoderAbiAvailable false) and VideoToolbox continues with Apple's encoder.
    setTransport(nullptr);
    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        assertDefaultAppleSelection(codec, 1728, 1080, transport, factoryCalls, liveObjects);
    }
    printf("production_late_parameter_sets=consistent\n");
    printf("production-late-allowed: OK process=%s\n", getprogname());
}

static void runProductionLateBlocked(const char *processName, LateRegisterFn nmxvtRegister,
                                     void (*setTransport)(void *), int (*isRegistered)(void),
                                     uint32_t (*factoryCalls)(uint32_t),
                                     int (*liveObjects)(void)) {
    setprogname(processName);
    printf("production_late_process=%s\n", getprogname());
    assert(isRegistered() == 0);

    VtMockEncodeTransport transport;
    setTransport(&transport);
    // Baseline first auto-selected H.264/HEVC sessions select Apple's encoder before any late
    // registration (the ffmpeg parameter-set session in upstream T7.06).
    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        assertDefaultAppleSelection(codec, 1728, 1080, transport, factoryCalls, liveObjects);
    }

    triggerProductionOneShotRegistration(nmxvtRegister);
    // Upstream nvencvt.c guard preserved for generic processes: late registration is refused
    // (NMXVT_Register still returns 0 for decoder registration, encoder registration stays off).
    assert(isRegistered() == 0);
    assert(factoryCalls(0) == 0);
    assert(liveObjects() == 0);

    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        // Subsequent default sessions stay on Apple's encoder (no Apple -> VCN switch).
        assertDefaultAppleSelection(codec, 1728, 1080, transport, factoryCalls, liveObjects);
        assertDefaultAppleSelection(codec, 1920, 1080, transport, factoryCalls, liveObjects);

        // LTRC + RequireHardware is rejected -12902 before selection and unchanged by this guard.
        const void *llKeys[2] = {
            kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
        };
        const void *llVals[2] = {kCFBooleanTrue, kCFBooleanTrue};
        CFDictionaryRef llSpec = CFDictionaryCreate(kCFAllocatorDefault, llKeys, llVals, 2,
                                                    &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
        VTCompressionSessionRef llSession = nullptr;
        const OSStatus llSt = VTCompressionSessionCreate(
            kCFAllocatorDefault, 1728, 1080, codec, llSpec, nullptr, kCFAllocatorDefault,
            nullptr, nullptr, &llSession);
        CFRelease(llSpec);
        assert(llSt == kVTParameterErr && llSession == nullptr);

        // RequireHW and an explicit NullArc ID fail closed because no late encoder registered.
        CFDictionaryRef reqSpec = makeEncoderSpec(EncoderSpecMode::RequireHW, codec);
        VTCompressionSessionRef reqSession = nullptr;
        const OSStatus reqSt = VTCompressionSessionCreate(
            kCFAllocatorDefault, 1728, 1080, codec, reqSpec, nullptr, kCFAllocatorDefault,
            nullptr, nullptr, &reqSession);
        CFRelease(reqSpec);
        assert(reqSt == kVTCouldNotFindVideoEncoderErr && reqSession == nullptr);

        CFDictionaryRef idSpec = makeEncoderSpec(EncoderSpecMode::Explicit, codec);
        VTCompressionSessionRef idSession = nullptr;
        const OSStatus idSt = VTCompressionSessionCreate(
            kCFAllocatorDefault, 1728, 1080, codec, idSpec, nullptr, kCFAllocatorDefault,
            nullptr, nullptr, &idSession);
        CFRelease(idSpec);
        assert(idSt == kVTCouldNotFindVideoEncoderErr && idSession == nullptr);
        assert(factoryCalls(static_cast<uint32_t>(codec)) == 0);
        assert(transport.encodeCount == 0);
        assert(liveObjects() == 0);
    }
    setTransport(nullptr);
    printf("production-late-blocked: OK process=%s\n", getprogname());
}

static void runProductionLateConcurrent(LateRegisterFn nmxvtRegister, void (*setTransport)(void *),
                                        int (*isRegistered)(void),
                                        uint32_t (*factoryCalls)(uint32_t),
                                        int (*liveObjects)(void)) {
    setprogname("UURemoteServer");
    constexpr int kThreads = 8;
    std::atomic<int> ok{0};
    std::atomic<int> bad{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&]() {
            const int rc = nmxvtRegister(1500);
            if (rc == 0)
                ok.fetch_add(1, std::memory_order_relaxed);
            else
                bad.fetch_add(1, std::memory_order_relaxed);
        });
    }
    for (auto &t : threads)
        t.join();
    assert(ok.load() == kThreads && bad.load() == 0);
    assert(isRegistered() == 1);
    assert(factoryCalls(0) == 0);
    assert(liveObjects() == 0);

    VtMockEncodeTransport transport;
    setTransport(&transport);
    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        runSelectionAndMockEncode(codec, 1728, 1080, EncoderSpecMode::Default, transport,
                                  factoryCalls, liveObjects);
    }
    setTransport(nullptr);
    printf("production-late-concurrent: OK threads=%d\n", kThreads);
}

// Concurrent real create calls each request the probe encoder; exactly one runs the production
// one-shot NMXVT_Register from inside VideoToolbox, while other threads remain safe (no deadlock).
static void runProductionLateConcurrentCreate(LateRegisterFn nmxvtRegister,
                                              void (*setTransport)(void *),
                                              int (*isRegistered)(void),
                                              uint32_t (*factoryCalls)(uint32_t),
                                              int (*liveObjects)(void)) {
    setprogname("UURemoteServer");
    resetProductionLateProbeState(nmxvtRegister);
    installProductionLateProbe();
    constexpr int kThreads = 4;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&]() {
            CFMutableDictionaryRef spec = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                &kCFTypeDictionaryValueCallBacks);
            CFStringRef probeId = CFStringCreateWithCString(
                kCFAllocatorDefault, kProductionLateProbeID, kCFStringEncodingUTF8);
            CFDictionarySetValue(spec, kVTVideoEncoderSpecification_EncoderID, probeId);
            CFRelease(probeId);
            CaptureCtx cap;
            VTCompressionSessionRef session = nullptr;
            VTCompressionSessionCreate(kCFAllocatorDefault, 1728, 1080, kCMVideoCodecType_H264,
                                       spec, nullptr, kCFAllocatorDefault, &onEncodedFrame, &cap,
                                       &session);
            CFRelease(spec);
            if (!g_prodProbeFactoryCalls.load())
                failures.fetch_add(1, std::memory_order_relaxed);
            if (session) {
                VTCompressionSessionInvalidate(session);
                CFRelease(session);
            }
        });
    }
    for (auto &t : threads)
        t.join();
    assert(g_prodProbeFactoryCalls.load() >= 1);
    assert(g_prodActualRegisterCalls.load() == 1);
    assert(g_prodLateRegisterRc.load() == 0);
    assert(isRegistered() == 1);
    assert(factoryCalls(0) == 0);
    assert(liveObjects() == 0);

    VtMockEncodeTransport transport;
    setTransport(&transport);
    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        runSelectionAndMockEncode(codec, 1728, 1080, EncoderSpecMode::Default, transport,
                                  factoryCalls, liveObjects);
    }
    setTransport(nullptr);
    printf("production-late-concurrent-create: OK threads=%d\n", kThreads);
}

void runPropertyAndLifecycleChecks(VtMockEncodeTransport &transport) {
    const void *specKeys[1] = {
        kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
    };
    const void *specVals[1] = {kCFBooleanTrue};
    CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, specKeys, specVals, 1,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    CaptureCtx cap;
    VTCompressionSessionRef session = nullptr;
    OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, 640, 360, kCMVideoCodecType_H264,
                                             spec, nullptr, kCFAllocatorDefault, &onEncodedFrame,
                                             &cap, &session);
    CFRelease(spec);
    assert(st == noErr && session != nullptr);

    // Invalid numeric properties must fail cleanly with kVTParameterErr.
    double nanVal = NAN;
    CFNumberRef nanNum = CFNumberCreate(nullptr, kCFNumberDoubleType, &nanVal);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, nanNum) ==
           kVTParameterErr);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ConstantBitRate, nanNum) ==
           kVTParameterErr);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_Quality, nanNum) ==
           kVTParameterErr);
    CFRelease(nanNum);

    // CBR -> VBR transition clears ConstantBitRate reporting.
    int32_t cbr = 3000000;
    CFNumberRef cbrNum = CFNumberCreate(nullptr, kCFNumberSInt32Type, &cbr);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ConstantBitRate, cbrNum) ==
           noErr);
    CFRelease(cbrNum);
    CFNumberRef cbrRead = nullptr;
    assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_ConstantBitRate,
                                 kCFAllocatorDefault, &cbrRead) == noErr);
    assert(cbrRead != nullptr);
    CFRelease(cbrRead);

    int32_t abr = 4000000;
    CFNumberRef abrNum = CFNumberCreate(nullptr, kCFNumberSInt32Type, &abr);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, abrNum) ==
           noErr);
    CFRelease(abrNum);
    CFNumberRef cbrAfter = nullptr;
    assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_ConstantBitRate,
                                 kCFAllocatorDefault, &cbrAfter) != noErr);
    assert(cbrAfter == nullptr);

    // CopyProperty matches declared RW properties.
    double q = 0.75;
    CFNumberRef qNum = CFNumberCreate(nullptr, kCFNumberDoubleType, &q);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_Quality, qNum) == noErr);
    CFRelease(qNum);
    CFNumberRef qRead = nullptr;
    assert(VTSessionCopyProperty(session, kVTCompressionPropertyKey_Quality, kCFAllocatorDefault,
                                 &qRead) == noErr);
    double qActual = -1.0;
    assert(qRead && CFNumberGetValue(qRead, kCFNumberDoubleType, &qActual) && qActual == 0.75);
    CFRelease(qRead);

    assert(VTSessionSetProperty(session,
                                kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                                kCFBooleanTrue) == noErr);
    CFBooleanRef spRead = nullptr;
    assert(VTSessionCopyProperty(session,
                                 kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                                 kCFAllocatorDefault, &spRead) == noErr);
    assert(spRead == kCFBooleanTrue);
    CFRelease(spRead);

    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_H264EntropyMode,
                                kVTH264EntropyMode_CABAC) == noErr);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel,
                                kVTProfileLevel_H264_High_AutoLevel) == noErr);

    // Open session by encoding one frame, then confirm immutable SPS/PPS properties are rejected.
    CVPixelBufferRef pb =
        makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    assert(VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(0, 30), CMTimeMake(1, 30),
                                           nullptr, nullptr, nullptr) == noErr);
    CVPixelBufferRelease(pb);
    assert(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid) == noErr);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_H264EntropyMode,
                                kVTH264EntropyMode_CAVLC) == kVTPropertyNotSupportedErr);
    assert(VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel,
                                kVTProfileLevel_H264_Main_AutoLevel) == kVTPropertyNotSupportedErr);
    (void)transport;
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
}

}  // namespace

int main(int argc, char **argv) {
    assert(argc >= 2);
    // Keep this offline test hermetic even if the invoking shell exported VCN gates or the live
    // host has NVMTL_VCNVT=1 in /Library/GPUBundles/nvmtl/nvrm610.conf: an exact NVMTL_VCNVT=0
    // in the environment wins over the conf file and prevents implicit NVMTLDriver provider
    // registration during VideoToolbox init from contaminating the selection matrix.
    setenv("NVMTL_VCNVT", "0", 1);
    unsetenv("NVMTL_VCN_VT");
    unsetenv("NMXVT");
    unsetenv("PHXVCNVT_REAL");
    const char *mode = argc >= 3 ? argv[2] : "";
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    assert(h != nullptr);

    using RegFn = int (*)(int);
    using SetFn = void (*)(void *);
    using IntFn = int (*)(void);
    using CallsFn = uint32_t (*)(uint32_t);
    using EncCreateFn = OSStatus (*)(FourCharCode, CFAllocatorRef, void **);

    auto reg = reinterpret_cast<RegFn>(dlsym(h, "NVEncVT_Register"));
    auto nmReg = reinterpret_cast<RegFn>(dlsym(h, "NMXVT_Register"));
    auto setTr = reinterpret_cast<SetFn>(dlsym(h, "PhxVcnVtSetTestEncodeTransport"));
    auto abiAvail = reinterpret_cast<IntFn>(dlsym(h, "PhxVcnVtEncoderAbiAvailable"));
    auto isReg = reinterpret_cast<IntFn>(dlsym(h, "PhxVcnVtIsEncoderRegistered"));
    auto liveObj = reinterpret_cast<IntFn>(dlsym(h, "PhxVcnVtLiveEncoderObjects"));
    auto calls = reinterpret_cast<CallsFn>(dlsym(h, "PhxVcnVtEncoderFactoryCalls"));
    auto createEnc = reinterpret_cast<EncCreateFn>(dlsym(h, "PhxVcnVtCreateEncoderInstance"));
    assert(reg && nmReg && setTr && abiAvail && isReg && liveObj && calls && createEnc);

    if (strcmp(mode, "--production-late-allowed") == 0) {
        assert(argc >= 4);
        runProductionLateAllowed(argv[3], nmReg, setTr, isReg, calls, liveObj);
        return 0;
    }
    if (strcmp(mode, "--production-late-blocked") == 0) {
        assert(argc >= 4);
        runProductionLateBlocked(argv[3], nmReg, setTr, isReg, calls, liveObj);
        return 0;
    }
    if (strcmp(mode, "--production-late-concurrent") == 0) {
        runProductionLateConcurrent(nmReg, setTr, isReg, calls, liveObj);
        return 0;
    }
    if (strcmp(mode, "--production-late-concurrent-create") == 0) {
        runProductionLateConcurrentCreate(nmReg, setTr, isReg, calls, liveObj);
        return 0;
    }
    if (strcmp(mode, "--no-register-discovery") == 0) {
        // Ordinary selection boundary: no NVEncVT_Register, no direct factory call, no live
        // installation; mock transport is injected only to detect accidental factory reach.
        assert(isReg() == 0);
        VtMockEncodeTransport transport;
        setTr(&transport);
        runNoRegistrationFallbackMatrix(transport, calls, liveObj);
        setTr(nullptr);
        assert(liveObj() == 0);
        printf("test_phx_vcn_vt_enc_session --no-register-discovery: OK (H.264/HEVC 1728x1080 + "
               "1920x1080 LTRC=-12902, missing-provider fallback fail-closed, 0 factory/transport "
               "calls; staged static-plugin discovery remains unproven without live install)\n");
        return 0;
    }
    if (strcmp(mode, "--forced-fallback") == 0) {
        // Isolated forced-registration process: register explicitly, then verify LTRC rejection
        // and the subsequent non-LTRC fallback session for H.264 and HEVC separately with the
        // CPU mock transport.
        assert(reg(1500) == 0);
        assert(isReg() == 1);
        VtMockEncodeTransport transport;
        setTr(&transport);
        runForcedFallbackAfterLtrc(transport, calls);
        assert(liveObj() == 0);
        setTr(nullptr);
        printf("test_phx_vcn_vt_enc_session --forced-fallback: OK (H.264 + HEVC 1728x1080 + "
               "1920x1080 LTRC rejected -12902, fallback selects VCN encoder + mock transport, "
               "0 leaked objects)\n");
        return 0;
    }

    // Initialize the process's one-time real-mode gate while the VCN env is explicitly off; this
    // keeps the no-transport fail-closed check below offline even if VideoToolbox later maps
    // NVMTLDriver/nvrm610.conf into the process.
    assert(abiAvail() == 0);

    // Register with high rating above Apple's encoders.
    assert(reg(1500) == 0);
    assert(isReg() == 1);
    verifyRegisteredEncoderList();

    // Inject mock VCN 4.0 transport and drive real VTCompressionSessions for H.264 & HEVC.
    VtMockEncodeTransport transport;
    setTr(&transport);
    assert(abiAvail() == 1);

    runCodecSession(kCMVideoCodecType_H264, transport);
    runCodecSession(kCMVideoCodecType_HEVC, transport);
    runHevcMain10Session(transport);
    runP2AsyncAndRateControlTests(transport);
    runEncoderErrorPathTokenContract(transport);
    runResolutionMatrix(transport);
    runForcedFallbackAfterLtrc(transport, calls);
    runPropertyAndLifecycleChecks(transport);

    // Static CoreMedia encoder factory contract (used by PhxVcnVideoEncoder_CreateInstance in the
    // plug-in shim). Unsupported/null calls fail closed; H.264 and HEVC return a real object and
    // release it cleanly through the shared CMBaseObject finalizer.
    assert(createEnc(kCMVideoCodecType_H264, nullptr, nullptr) == kVTParameterErr);
    {
        void *out = reinterpret_cast<void *>(0x1234);
        assert(createEnc(0x76703039u, kCFAllocatorDefault, &out) ==
               kVTCouldNotFindVideoEncoderErr);
        assert(out == nullptr);
    }
    const uint32_t avcBefore = calls(kCMVideoCodecType_H264);
    const uint32_t hevcBefore = calls(kCMVideoCodecType_HEVC);
    for (FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        void *out = nullptr;
        assert(createEnc(codec, kCFAllocatorDefault, &out) == noErr);
        assert(out != nullptr);
        CFRelease(reinterpret_cast<CFTypeRef>(out));
    }
    assert(calls(kCMVideoCodecType_H264) == avcBefore + 1u);
    assert(calls(kCMVideoCodecType_HEVC) == hevcBefore + 1u);
    assert(liveObj() == 0);

    assert(calls(kCMVideoCodecType_H264) >= 1u);
    assert(calls(kCMVideoCodecType_HEVC) >= 1u);

    setTr(nullptr);
    {
        // No injected transport and no VCN gate: the static factory must fail closed so VT can
        // fall back to software encode rather than returning a broken object.
        void *out = reinterpret_cast<void *>(0x1234);
        assert(createEnc(kCMVideoCodecType_H264, kCFAllocatorDefault, &out) ==
               kVTCouldNotFindVideoEncoderErr);
        assert(out == nullptr);
        assert(liveObj() == 0);
    }
    printf("test_phx_vcn_vt_enc_session: OK (H.264 + HEVC 8-bit + HEVC Main10 P010 VTCompressionSession, "
           "1728x1080 + 1920x1080 selection, LTRC failure boundary, static encoder factory, "
           "keyframe NotSync-absent contract, 0 leaked objects)\n");
    return 0;
}
