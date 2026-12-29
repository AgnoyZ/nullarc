//
//  phxvcnvt_encoder.mm — real VTVideoEncoder CMBaseObject behind libphxvcnvt.dylib (Item #49).
//
//  Routes macOS VideoToolbox H.264 ('avc1') and HEVC ('hvc1') hardware compression sessions to
//  AMD Radeon 780M VCN 4.0.2 via phx_vcn::EncodeSession over PhxBringupVcnTransport
//  (PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE).
//
//  Registration, vtable packing, and keyframe sync-flag semantics follow
//  nullmoth/nvidia-macos-driver vendor/nvenc/vt/nvencvt.c (MIT, Copyright (c) 2026 mickys).
//  Late registration during VTCompressionSessionCreate follows upstream nvencvt.c's guard by
//  default: a process whose first session already selected Apple's encoder must not switch to a
//  different encoder for a later session (ffmpeg's parameter-set/frame two-session pattern).
//  Only the exact UURemoteServer host process is allowed to register late, because NVMTLDriver
//  maps during its first VideoToolbox call and there is no earlier injection point. The generic
//  VTEncoderXPCService is intentionally not allow-listed: it is a shared system service whose
//  process name does not identify the client application.
//
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

#include "phxbringup/PhxVcnABI.h"
#include "phxvcnvt.h"
#include "phxvcnvt_spi.h"

#include "amd/phx_vcn_enc_msg.h"
#include "vcn/phx_vcn_enc_session.h"
#include "vcn/phx_vcn_userclient_transport.h"

namespace {

std::atomic<phx_vcn::Transport *> gInjectedEncodeTransport{nullptr};
std::atomic<uint32_t> gEncFactoryCallsAvc{0};
std::atomic<uint32_t> gEncFactoryCallsHevc{0};
std::atomic<uint32_t> gEncFactoryCallsOther{0};
std::atomic<int> gEncRegistered{0};
std::atomic<int> gLiveEncoders{0};

struct Mutex {
    pthread_mutex_t handle;
    Mutex() { pthread_mutex_init(&handle, nullptr); }
    ~Mutex() { pthread_mutex_destroy(&handle); }
    Mutex(const Mutex &) = delete;
    Mutex &operator=(const Mutex &) = delete;
    void lock() { pthread_mutex_lock(&handle); }
    void unlock() { pthread_mutex_unlock(&handle); }
};

struct EncoderState {
    Mutex lock;
    FourCharCode codec = 0;  // kCMVideoCodecType_H264 or kCMVideoCodecType_HEVC
    bool isHevc = false;
    VTEncoderSessionRef vtSession = nullptr;
    CMVideoFormatDescriptionRef formatDesc = nullptr;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bitDepth = 8;           // 8-bit (NV12/BGRA) or 10-bit HEVC Main10 (P010)
    bool bitDepthExplicit = false;   // set by ProfileLevel selection (Main / Main10)
    CFStringRef selectedProfile = nullptr;

    // VideoToolbox properties
    uint32_t bitrateBps = 0;
    uint32_t maxBitrateBps = 0;
    uint32_t vbvBufferMs = 0;
    uint32_t maxKeyInterval = 60;
    double maxKeySeconds = 0.0;
    double dataRateLimitBytes = 0.0;
    double dataRateLimitSecs = 0.0;
    int32_t maxFrameDelayCount = 0;
    double baseLayerFrameRate = 0.0;
    CMTime lastIdrPts = kCMTimeInvalid;
    bool needsRefresh = false;
    uint32_t fps = 30;
    bool fpsKnown = false;
    bool cbr = false;
    bool constantQp = false;
    uint32_t qp = 26;
    double quality = -1.0;
    bool realTime = false;
    bool lowLatency = false;
    bool speedPriority = false;
    bool fullRange = false;
    uint32_t h264ProfileIdc = 100;  // High
    int h264Entropy = -1;           // -1 default (CABAC except Baseline), 0 CAVLC, 1 CABAC
    uint32_t colorPrimaries = 0;    // H.273
    uint32_t transferChars = 0;
    uint32_t matrixCoeffs = 0;

    std::unique_ptr<phx_vcn::Transport> ownedTransport;
    phx_vcn::Transport *transport = nullptr;
    phx_vcn::EncodeSession session;
    bool opened = false;
    bool failed = false;
    struct PendingVtFrame {
        bool active = false;
        uint32_t slot = 0;
        VTEncoderFrameRef frame = nullptr;
        CMTime pts = kCMTimeInvalid;
        CMTime dur = kCMTimeInvalid;
    };
    PendingVtFrame pending{};

    ~EncoderState() {
        pending = {};
        session.close();
        ownedTransport.reset();
        transport = nullptr;
        if (formatDesc) {
            CFRelease(formatDesc);
            formatDesc = nullptr;
        }
        if (selectedProfile) {
            CFRelease(selectedProfile);
            selectedProfile = nullptr;
        }
    }
};

EncoderState *stateOf(CMBaseObjectRef obj) {
    if (!obj)
        return nullptr;
    return *static_cast<EncoderState **>(CMBaseObjectGetDerivedStorage(obj));
}

void emitCollectedFrameLocked(EncoderState *s);

// ---- H.273 colour string mapping (mirrors nvencvt.c) ----
struct ColourMapEntry {
    int kind;  // 0 primaries, 1 transfer, 2 matrix
    uint32_t code;
    const CFStringRef *str;
};

static const ColourMapEntry kColourMap[] = {
    {0, 1, &kCVImageBufferColorPrimaries_ITU_R_709_2},
    {0, 5, &kCVImageBufferColorPrimaries_EBU_3213},
    {0, 6, &kCVImageBufferColorPrimaries_SMPTE_C},
    {0, 9, &kCVImageBufferColorPrimaries_ITU_R_2020},
    {0, 11, &kCVImageBufferColorPrimaries_DCI_P3},
    {0, 12, &kCVImageBufferColorPrimaries_P3_D65},
    {1, 1, &kCVImageBufferTransferFunction_ITU_R_709_2},
    {1, 7, &kCVImageBufferTransferFunction_SMPTE_240M_1995},
    {1, 8, &kCVImageBufferTransferFunction_Linear},
    {1, 13, &kCVImageBufferTransferFunction_sRGB},
    {1, 14, &kCVImageBufferTransferFunction_ITU_R_2020},
    {1, 16, &kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ},
    {1, 18, &kCVImageBufferTransferFunction_ITU_R_2100_HLG},
    {2, 1, &kCVImageBufferYCbCrMatrix_ITU_R_709_2},
    {2, 6, &kCVImageBufferYCbCrMatrix_ITU_R_601_4},
    {2, 7, &kCVImageBufferYCbCrMatrix_SMPTE_240M_1995},
    {2, 9, &kCVImageBufferYCbCrMatrix_ITU_R_2020},
};

uint32_t colourCodeFromCF(int kind, CFTypeRef v) {
    if (!v || CFGetTypeID(v) != CFStringGetTypeID())
        return 0;
    for (const auto &e : kColourMap) {
        if (e.kind == kind && e.str && *e.str && CFEqual(v, *e.str))
            return e.code;
    }
    return 0;
}

CFStringRef cfFromColourCode(int kind, uint32_t code) {
    for (const auto &e : kColourMap) {
        if (e.kind == kind && e.code == code && e.str && *e.str)
            return *e.str;
    }
    return nullptr;
}

double cfNumberToDouble(CFTypeRef v, double dflt) {
    double out = dflt;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberDoubleType, &out);
    return out;
}

bool cfBoolValue(CFTypeRef v, bool dflt) {
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID())
        return CFBooleanGetValue(static_cast<CFBooleanRef>(v));
    return dflt;
}

// ---- Supported profiles & properties ----
CFArrayRef supportedProfiles(bool hevc) {
    static CFArrayRef lists[2] = {nullptr, nullptr};
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, []() {
        CFMutableArrayRef h264 =
            CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
        static const char *const kProf[] = {"Baseline", "Main", "High"};
        static const char *const kLev[] = {"1_3", "3_0", "3_1", "3_2", "4_0", "4_1",
                                           "4_2", "5_0", "5_1", "5_2", "AutoLevel"};
        for (const char *p : kProf) {
            for (const char *l : kLev) {
                CFStringRef s = CFStringCreateWithFormat(kCFAllocatorDefault, nullptr,
                                                         CFSTR("H264_%s_%s"), p, l);
                if (s) {
                    CFArrayAppendValue(h264, s);
                    CFRelease(s);
                }
            }
        }
        CFArrayAppendValue(h264, CFSTR("H264_ConstrainedBaseline_AutoLevel"));
        CFArrayAppendValue(h264, CFSTR("H264_ConstrainedHigh_AutoLevel"));

        CFMutableArrayRef h265 =
            CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
        CFArrayAppendValue(h265, kVTProfileLevel_HEVC_Main_AutoLevel);
        CFArrayAppendValue(h265, kVTProfileLevel_HEVC_Main10_AutoLevel);

        lists[0] = h264;
        lists[1] = h265;
    });
    return lists[hevc ? 1 : 0];
}

bool profileSupported(bool hevc, CFTypeRef v) {
    if (!v || CFGetTypeID(v) != CFStringGetTypeID())
        return false;
    CFArrayRef list = supportedProfiles(hevc);
    return CFArrayContainsValue(list, CFRangeMake(0, CFArrayGetCount(list)), v);
}

CFDictionaryRef makePropDesc(CFStringRef type, CFStringRef rw) {
    const void *k[2] = {kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey};
    const void *v[2] = {type, rw};
    return CFDictionaryCreate(kCFAllocatorDefault, k, v, 2, &kCFTypeDictionaryKeyCallBacks,
                              &kCFTypeDictionaryValueCallBacks);
}

CFDictionaryRef supportedPropertiesDict() {
    static CFDictionaryRef dict = nullptr;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, []() {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFDictionaryRef numRW =
            makePropDesc(kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadWrite);
        CFDictionaryRef numRO =
            makePropDesc(kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadOnly);
        CFDictionaryRef boolRW =
            makePropDesc(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadWrite);
        CFDictionaryRef boolRO =
            makePropDesc(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly);
        CFDictionaryRef enumRW =
            makePropDesc(kVTPropertyType_Enumeration, kVTPropertyReadWriteStatus_ReadWrite);

        CFDictionarySetValue(d, kVTCompressionPropertyKey_AverageBitRate, numRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_ConstantBitRate, numRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_DataRateLimits, enumRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_MaxFrameDelayCount, numRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_BaseLayerFrameRate, numRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_MaxKeyFrameInterval, numRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, numRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_ExpectedFrameRate, numRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_Quality, numRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_RealTime, boolRW);
        CFDictionarySetValue(d, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, boolRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_AllowFrameReordering, boolRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_ProfileLevel, enumRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_H264EntropyMode, enumRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_ColorPrimaries, enumRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_TransferFunction, enumRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_YCbCrMatrix, enumRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                             boolRW);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_NumberOfPendingFrames, numRO);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                             boolRO);

        CFRelease(numRW);
        CFRelease(numRO);
        CFRelease(boolRW);
        CFRelease(boolRO);
        CFRelease(enumRW);
        dict = d;
    });
    return dict;
}

uint32_t defaultBitrateFor(uint32_t w, uint32_t h, uint32_t fps, bool isHevc) {
    const uint64_t pixelsPerSec = static_cast<uint64_t>(w) * h * (fps ? fps : 30u);
    // ~0.12 bits/pixel for H.264, ~0.08 bits/pixel for HEVC, clamped to [500 kbps, 60 Mbps].
    const uint64_t bps = isHevc ? (pixelsPerSec / 12u) : (pixelsPerSec / 8u);
    return static_cast<uint32_t>(std::min<uint64_t>(std::max<uint64_t>(bps, 500000ull), 60000000ull));
}

bool effectiveLowLatency(const EncoderState *s) { return s->lowLatency || s->realTime; }

uint32_t effectiveFps(const EncoderState *s) {
    if (s->fpsKnown)
        return s->fps ? s->fps : 30u;
    if (s->baseLayerFrameRate >= 1.0 && s->baseLayerFrameRate <= 240.0)
        return static_cast<uint32_t>(s->baseLayerFrameRate + 0.5);
    return s->fps ? s->fps : 30u;
}

uint32_t effectiveVbvMs(const EncoderState *s) {
    return s->vbvBufferMs ? s->vbvBufferMs : (effectiveLowLatency(s) ? 200u : 1000u);
}

uint32_t effectivePeakBps(const EncoderState *s, uint32_t targetBps) {
    if (s->cbr)
        return targetBps;
    if (s->maxBitrateBps)
        return std::max(s->maxBitrateBps, targetBps);
    return targetBps * (effectiveLowLatency(s) ? 5u : 6u) / 4u;
}

OSStatus setAcceptedPixelFormats(EncoderState *s) {
    if (!s || !s->vtSession)
        return noErr;
    const OSType fmts[4] = {
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        kCVPixelFormatType_32BGRA,
        kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,  // 'x420' (HEVC Main10 P010)
    };
    const size_t nfmts = s->isHevc ? 4u : 3u;  // H.264 hardware encode is 8-bit only
    CFMutableArrayRef arr = CFArrayCreateMutable(kCFAllocatorDefault, nfmts,
                                                 &kCFTypeArrayCallBacks);
    for (size_t i = 0; i < nfmts; ++i) {
        int32_t v = static_cast<int32_t>(fmts[i]);
        CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
        CFArrayAppendValue(arr, n);
        CFRelease(n);
    }
    const int32_t w = static_cast<int32_t>(s->width);
    const int32_t h = static_cast<int32_t>(s->height);
    CFNumberRef nw = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &w);
    CFNumberRef nh = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &h);
    const void *keys[3] = {
        kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferWidthKey,
        kCVPixelBufferHeightKey,
    };
    const void *vals[3] = {arr, nw, nh};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    const OSStatus st = VTEncoderSessionSetPixelBufferAttributes(s->vtSession, attrs);
    CFRelease(attrs);
    CFRelease(nw);
    CFRelease(nh);
    CFRelease(arr);
    return st;
}

OSStatus buildFormatDescription(EncoderState *s) {
    if (s->formatDesc) {
        CFRelease(s->formatDesc);
        s->formatDesc = nullptr;
    }
    if (s->isHevc) {
        const uint8_t *ps[3] = {
            s->session.hevcVps().data(),
            s->session.hevcSps().data(),
            s->session.hevcPps().data(),
        };
        const size_t sz[3] = {
            s->session.hevcVps().size(),
            s->session.hevcSps().size(),
            s->session.hevcPps().size(),
        };
        return CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            kCFAllocatorDefault, 3, ps, sz, 4, nullptr, &s->formatDesc);
    }
    const uint8_t *ps[2] = {
        s->session.h264Sps().data(),
        s->session.h264Pps().data(),
    };
    const size_t sz[2] = {
        s->session.h264Sps().size(),
        s->session.h264Pps().size(),
    };
    return CMVideoFormatDescriptionCreateFromH264ParameterSets(
        kCFAllocatorDefault, 2, ps, sz, 4, &s->formatDesc);
}

OSStatus openEncoderLocked(EncoderState *s) {
    if (s->opened)
        return noErr;
    if (s->width < 16 || s->height < 16 || (s->width & 1u) != 0 || (s->height & 1u) != 0)
        return kVTParameterErr;

    phx_vcn::EncodeConfig cfg{};
    cfg.codec = s->isHevc ? phx_vcn::Codec::Hevc : phx_vcn::Codec::H264;
    cfg.width = s->width;
    cfg.height = s->height;
    cfg.bitDepth = s->bitDepth;
    cfg.fpsNum = effectiveFps(s);
    cfg.fpsDen = 1u;
    cfg.bitrateBps =
        s->bitrateBps ? s->bitrateBps : defaultBitrateFor(s->width, s->height, cfg.fpsNum, s->isHevc);
    const bool lowLatency = effectiveLowLatency(s);
    cfg.maxBitrateBps = effectivePeakBps(s, cfg.bitrateBps);
    cfg.vbvBufferMs = effectiveVbvMs(s);
    cfg.lowLatency = lowLatency;
    cfg.pipelineDepth = (!lowLatency && s->maxFrameDelayCount != 0) ? 2u : 1u;
    if (s->cbr)
        cfg.rateControl = phx_vcn::RateControlMode::Cbr;
    else if (s->constantQp)
        cfg.rateControl = phx_vcn::RateControlMode::ConstantQp;
    else
        cfg.rateControl = phx_vcn::RateControlMode::Vbr;
    cfg.qp = std::min<uint32_t>(std::max<uint32_t>(s->qp, 10u), 51u);
    cfg.gopLength = s->maxKeyInterval;
    cfg.h264ProfileIdc = s->h264ProfileIdc ? s->h264ProfileIdc : 100u;
    cfg.cabac = (cfg.h264ProfileIdc == 66u) ? false : (s->h264Entropy != 0);
    cfg.preset = s->speedPriority ? phx_vcn::EncodePreset::Speed : phx_vcn::EncodePreset::Balance;
    cfg.fullRange = s->fullRange;
    cfg.colorPrimaries = s->colorPrimaries ? s->colorPrimaries : 1u;
    cfg.transferChars = s->transferChars ? s->transferChars : 1u;
    cfg.matrixCoeffs = s->matrixCoeffs ? s->matrixCoeffs : 1u;
    cfg.waitTimeoutMs = 2000u;

    phx_vcn::EncodeMemoryPlan plan{};
    if (!phx_vcn::planEncodeMemory(cfg, plan))
        return kVTParameterErr;

    phx_vcn::Transport *injected = gInjectedEncodeTransport.load(std::memory_order_acquire);
    if (injected) {
        s->transport = injected;
    } else {
        phx_vcn::UserClientConfig uc{};
        uc.codecFourcc = s->isHevc ? PHXN_VCN_CODEC_HVC1 : PHXN_VCN_CODEC_AVC1;
        uc.codedWidth = plan.alignedWidth;
        uc.codedHeight = plan.alignedHeight;
        uc.bitDepth = s->bitDepth;
        // Size kernel ctxArenaBytes() to cover plan.totalBytes (sessionCtx + 2 DPB + input +
        // bitstream + feedback) plus 2 MiB headroom for per-frame IBs and 4K alignment.
        // Kernel formula: fixed(656 KiB) + (dpb_slots + 1) * frame_bytes, where frame_bytes is
        // NV12 (w*h*3/2) for 8-bit and P010 (w*h*3) for 10-bit (vcn_device.cpp).
        const uint64_t frameBytesRaw =
            (s->bitDepth == 10u)
                ? (static_cast<uint64_t>(plan.alignedWidth) * plan.alignedHeight * 3u)
                : ((static_cast<uint64_t>(plan.alignedWidth) * plan.alignedHeight * 3u) / 2u);
        const uint64_t frameBytes = (frameBytesRaw + 4095u) & ~4095ull;
        uint64_t needBytes = plan.totalBytes + (2ull << 20);
        uint64_t reqFrames = (needBytes + frameBytes - 1u) / frameBytes;
        const uint64_t maxKernelArenaBytes = (656ull << 10) + 17ull * frameBytes;
        if (cfg.pipelineDepth == 2u &&
            (reqFrames > 16u || needBytes > maxKernelArenaBytes)) {
            cfg.pipelineDepth = 1u;
            if (!phx_vcn::planEncodeMemory(cfg, plan))
                return kVTParameterErr;
            needBytes = plan.totalBytes + (2ull << 20);
            reqFrames = (needBytes + frameBytes - 1u) / frameBytes;
        }
        const uint64_t slots = std::max<uint64_t>(plan.dpbSlots, reqFrames);
        uc.dpbSlots = static_cast<uint32_t>(std::min<uint64_t>(slots, 16u));
        uc.waitTimeoutMs = cfg.waitTimeoutMs;
        uc.flags = PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE;

        auto real = phx_vcn::openRealTransport(uc);
        if (!real)
            return kVTVideoEncoderMalfunctionErr;
        s->ownedTransport = std::move(real);
        s->transport = s->ownedTransport.get();
    }

    const int rc = s->session.open(*s->transport, cfg);
    if (rc != 0) {
        s->ownedTransport.reset();
        s->transport = nullptr;
        return kVTVideoEncoderMalfunctionErr;
    }

    const OSStatus fst = buildFormatDescription(s);
    if (fst != noErr) {
        s->session.close();
        s->ownedTransport.reset();
        s->transport = nullptr;
        return fst;
    }

    s->opened = true;
    return noErr;
}

// ---- CMBaseObject callbacks ----
OSStatus encSetProperty(CMBaseObjectRef o, CFStringRef key, CFTypeRef value) {
    EncoderState *s = stateOf(o);
    if (!s || !key)
        return kVTParameterErr;
    std::lock_guard<Mutex> guard(s->lock);

    const uint32_t oldBitrate = s->bitrateBps;
    const uint32_t oldMaxBitrate = s->maxBitrateBps;
    const uint32_t oldVbvMs = s->vbvBufferMs;
    const double oldDrlBytes = s->dataRateLimitBytes;
    const double oldDrlSecs = s->dataRateLimitSecs;
    const bool oldCbr = s->cbr;
    const bool oldConstQp = s->constantQp;
    const uint32_t oldFps = s->fps;
    const bool oldFpsKnown = s->fpsKnown;
    const double oldBaseLayerFps = s->baseLayerFrameRate;
    bool rcChanged = false;
    if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
        const double v = cfNumberToDouble(value, -1.0);
        if (!std::isfinite(v) || v <= 0.0)
            return kVTParameterErr;
        s->bitrateBps = static_cast<uint32_t>(std::min(v, 100000000.0));
        s->cbr = false;
        s->constantQp = false;
        rcChanged = true;
    } else if (CFEqual(key, kVTCompressionPropertyKey_ConstantBitRate)) {
        const double v = cfNumberToDouble(value, -1.0);
        if (!std::isfinite(v) || v <= 0.0)
            return kVTParameterErr;
        s->bitrateBps = static_cast<uint32_t>(std::min(v, 100000000.0));
        s->maxBitrateBps = s->bitrateBps;
        s->cbr = true;
        s->constantQp = false;
        rcChanged = true;
    } else if (CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) {
        if (!value || CFGetTypeID(value) != CFArrayGetTypeID() ||
            CFArrayGetCount(static_cast<CFArrayRef>(value)) < 2)
            return kVTParameterErr;
        CFArrayRef arr = static_cast<CFArrayRef>(value);
        const double bytes = cfNumberToDouble(CFArrayGetValueAtIndex(arr, 0), -1.0);
        const double secs = cfNumberToDouble(CFArrayGetValueAtIndex(arr, 1), -1.0);
        if (!std::isfinite(bytes) || !std::isfinite(secs) || bytes <= 0.0 || secs <= 0.0)
            return kVTParameterErr;
        const double bps = (bytes * 8.0) / secs;
        s->maxBitrateBps = static_cast<uint32_t>(std::min(bps, 100000000.0));
        s->dataRateLimitBytes = bytes;
        s->dataRateLimitSecs = secs;
        if (s->bitrateBps == 0)
            s->bitrateBps = s->maxBitrateBps;
        s->vbvBufferMs =
            static_cast<uint32_t>(std::min(std::max(secs * 1000.0, 200.0), 4000.0));
        rcChanged = true;
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
        const double v = cfNumberToDouble(value, -1.0);
        if (!std::isfinite(v) || v < 0 || v > INT32_MAX || std::floor(v) != v)
            return kVTParameterErr;
        s->maxKeyInterval = static_cast<uint32_t>(v);
        if (s->opened)
            s->session.setGopLength(s->maxKeyInterval);
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount)) {
        const double v = cfNumberToDouble(value, -2.0);
        if (!std::isfinite(v) || std::floor(v) != v || v < -1.0 || v > 1.0)
            return kVTParameterErr;
        s->maxFrameDelayCount = static_cast<int32_t>(v);
    } else if (CFEqual(key, kVTCompressionPropertyKey_BaseLayerFrameRate)) {
        const double v = cfNumberToDouble(value, -1.0);
        if (!std::isfinite(v) || v <= 0.0 || v > 240.0)
            return kVTParameterErr;
        s->baseLayerFrameRate = v;
        if (!s->fpsKnown && v >= 1.0)
            rcChanged = true;
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) {
        const double secs = cfNumberToDouble(value, -1.0);
        if (!std::isfinite(secs) || secs < 0)
            return kVTParameterErr;
        s->maxKeySeconds = secs;
    } else if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
        const double v = cfNumberToDouble(value, -1.0);
        if (!std::isfinite(v) || v < 0.0)
            return kVTParameterErr;
        if (v >= 1.0 && v <= 240.0) {
            s->fps = static_cast<uint32_t>(v + 0.5);
            s->fpsKnown = true;
            rcChanged = true;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_Quality)) {
        const double q = cfNumberToDouble(value, -1.0);
        if (!std::isfinite(q) || q < 0.0 || q > 1.0)
            return kVTParameterErr;
        // Map VideoToolbox quality [0.0..1.0] to QP [42..16].
        s->quality = q;
        s->qp = static_cast<uint32_t>(42.0 - q * 26.0 + 0.5);
        if (s->bitrateBps == 0 && !s->cbr)
            s->constantQp = true;
    } else if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        s->realTime = cfBoolValue(value, false);
    } else if (CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl)) {
        s->lowLatency = cfBoolValue(value, false);
        if (s->lowLatency)
            s->realTime = true;
    } else if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        // IPPP encoder always has 0 reorder frames; accept both true/false cleanly.
    } else if (CFEqual(key, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality)) {
        s->speedPriority = cfBoolValue(value, false);
    } else if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        if (!profileSupported(s->isHevc, value))
            return kVTPropertyNotSupportedErr;
        if (!s->isHevc) {
            CFStringRef ps = static_cast<CFStringRef>(value);
            uint32_t nextProfile = 100u;
            if (CFStringFind(ps, CFSTR("Baseline"), 0).location != kCFNotFound)
                nextProfile = 66u;
            else if (CFStringFind(ps, CFSTR("Main"), 0).location != kCFNotFound)
                nextProfile = 77u;
            if (s->opened && nextProfile != s->h264ProfileIdc)
                return kVTPropertyNotSupportedErr;
            s->h264ProfileIdc = nextProfile;
        } else {
            const bool main10 = CFEqual(static_cast<CFStringRef>(value),
                                        kVTProfileLevel_HEVC_Main10_AutoLevel);
            if (s->opened && ((main10 ? 10u : 8u) != s->bitDepth))
                return kVTPropertyNotSupportedErr;
            s->bitDepth = main10 ? 10u : 8u;
            s->bitDepthExplicit = true;
        }
        if (s->selectedProfile)
            CFRelease(s->selectedProfile);
        s->selectedProfile = static_cast<CFStringRef>(CFRetain(value));
    } else if (CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode)) {
        if (s->isHevc)
            return kVTPropertyNotSupportedErr;
        if (value && CFGetTypeID(value) == CFStringGetTypeID()) {
            CFStringRef es = static_cast<CFStringRef>(value);
            int nextEntropy = s->h264Entropy;
            if (CFEqual(es, kVTH264EntropyMode_CAVLC))
                nextEntropy = 0;
            else if (CFEqual(es, kVTH264EntropyMode_CABAC))
                nextEntropy = 1;
            if (s->opened && nextEntropy != s->h264Entropy)
                return kVTPropertyNotSupportedErr;
            s->h264Entropy = nextEntropy;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries)) {
        const uint32_t nextCode = colourCodeFromCF(0, value);
        if (s->opened && nextCode != s->colorPrimaries)
            return kVTPropertyNotSupportedErr;
        s->colorPrimaries = nextCode;
    } else if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction)) {
        const uint32_t nextCode = colourCodeFromCF(1, value);
        if (s->opened && nextCode != s->transferChars)
            return kVTPropertyNotSupportedErr;
        s->transferChars = nextCode;
    } else if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix)) {
        const uint32_t nextCode = colourCodeFromCF(2, value);
        if (s->opened && nextCode != s->matrixCoeffs)
            return kVTPropertyNotSupportedErr;
        s->matrixCoeffs = nextCode;
    } else {
        return kVTPropertyNotSupportedErr;
    }

    if (rcChanged && s->opened && !s->failed) {
        if (s->pending.active)
            emitCollectedFrameLocked(s);
        const uint32_t target = s->bitrateBps
                                    ? s->bitrateBps
                                    : defaultBitrateFor(s->width, s->height, effectiveFps(s), s->isHevc);
        const uint32_t peak = effectivePeakBps(s, target);
        const phx_vcn::RateControlMode mode =
            s->cbr ? phx_vcn::RateControlMode::Cbr
                   : (s->constantQp ? phx_vcn::RateControlMode::ConstantQp
                                    : phx_vcn::RateControlMode::Vbr);
        if (s->session.reconfigureRateControl(target, peak, mode, effectiveVbvMs(s),
                                              effectiveFps(s), 1u) != 0) {
            s->bitrateBps = oldBitrate;
            s->maxBitrateBps = oldMaxBitrate;
            s->vbvBufferMs = oldVbvMs;
            s->dataRateLimitBytes = oldDrlBytes;
            s->dataRateLimitSecs = oldDrlSecs;
            s->cbr = oldCbr;
            s->constantQp = oldConstQp;
            s->fps = oldFps;
            s->fpsKnown = oldFpsKnown;
            s->baseLayerFrameRate = oldBaseLayerFps;
            s->failed = true;
            return kVTVideoEncoderMalfunctionErr;
        }
    }
    return noErr;
}

OSStatus encCopyProperty(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef alloc, void *out) {
    EncoderState *s = stateOf(o);
    if (!s || !key || !out)
        return kVTParameterErr;
    std::lock_guard<Mutex> guard(s->lock);

    if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) {
        *static_cast<CFTypeRef *>(out) = CFRetain(kCFBooleanTrue);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_NumberOfPendingFrames)) {
        int32_t value = s->pending.active ? static_cast<int32_t>(s->session.pendingFrames()) : 0;
        *static_cast<CFTypeRef *>(out) = CFNumberCreate(alloc, kCFNumberSInt32Type, &value);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount)) {
        *static_cast<CFTypeRef *>(out) =
            CFNumberCreate(alloc, kCFNumberSInt32Type, &s->maxFrameDelayCount);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_BaseLayerFrameRate) && s->baseLayerFrameRate > 0.0) {
        *static_cast<CFTypeRef *>(out) = CFNumberCreate(alloc, kCFNumberDoubleType, &s->baseLayerFrameRate);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_DataRateLimits) && s->dataRateLimitBytes > 0.0) {
        CFNumberRef bytes = CFNumberCreate(alloc, kCFNumberDoubleType, &s->dataRateLimitBytes);
        CFNumberRef secs = CFNumberCreate(alloc, kCFNumberDoubleType, &s->dataRateLimitSecs);
        const void *values[2] = {bytes, secs};
        *static_cast<CFTypeRef *>(out) = CFArrayCreate(alloc, values, 2, &kCFTypeArrayCallBacks);
        CFRelease(bytes);
        CFRelease(secs);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
        int32_t v = static_cast<int32_t>(s->bitrateBps);
        *static_cast<CFTypeRef *>(out) = CFNumberCreate(alloc, kCFNumberSInt32Type, &v);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ConstantBitRate) && s->cbr) {
        int32_t v = static_cast<int32_t>(s->bitrateBps);
        *static_cast<CFTypeRef *>(out) = CFNumberCreate(alloc, kCFNumberSInt32Type, &v);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_Quality) && s->quality >= 0.0) {
        *static_cast<CFTypeRef *>(out) = CFNumberCreate(alloc, kCFNumberDoubleType, &s->quality);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
        int32_t v = static_cast<int32_t>(s->maxKeyInterval);
        *static_cast<CFTypeRef *>(out) = CFNumberCreate(alloc, kCFNumberSInt32Type, &v);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) {
        *static_cast<CFTypeRef *>(out) = CFNumberCreate(alloc, kCFNumberDoubleType, &s->maxKeySeconds);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
        int32_t v = static_cast<int32_t>(s->fps);
        *static_cast<CFTypeRef *>(out) = CFNumberCreate(alloc, kCFNumberSInt32Type, &v);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        *static_cast<CFTypeRef *>(out) = CFRetain(s->realTime ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl)) {
        *static_cast<CFTypeRef *>(out) = CFRetain(s->lowLatency ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality)) {
        *static_cast<CFTypeRef *>(out) =
            CFRetain(s->speedPriority ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        CFStringRef profile = s->selectedProfile;
        if (!profile && s->isHevc)
            profile = s->bitDepth == 10u ? kVTProfileLevel_HEVC_Main10_AutoLevel
                                         : kVTProfileLevel_HEVC_Main_AutoLevel;
        if (!profile && !s->isHevc) {
            profile = s->h264ProfileIdc == 66u ? kVTProfileLevel_H264_Baseline_AutoLevel
                     : s->h264ProfileIdc == 77u ? kVTProfileLevel_H264_Main_AutoLevel
                                                : kVTProfileLevel_H264_High_AutoLevel;
        }
        *static_cast<CFTypeRef *>(out) = CFRetain(profile);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode)) {
        if (s->isHevc)
            return kCMBaseObjectError_ValueNotAvailable;
        const bool baseline = s->h264ProfileIdc == 66u;
        const bool cavlc = s->h264Entropy == 0 || (s->h264Entropy < 0 && baseline);
        *static_cast<CFTypeRef *>(out) = CFRetain(cavlc ? kVTH264EntropyMode_CAVLC
                                                       : kVTH264EntropyMode_CABAC);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        *static_cast<CFTypeRef *>(out) = CFRetain(kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries) && s->colorPrimaries) {
        if (CFStringRef cs = cfFromColourCode(0, s->colorPrimaries)) {
            *static_cast<CFTypeRef *>(out) = CFRetain(cs);
            return noErr;
        }
    }
    if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction) && s->transferChars) {
        if (CFStringRef cs = cfFromColourCode(1, s->transferChars)) {
            *static_cast<CFTypeRef *>(out) = CFRetain(cs);
            return noErr;
        }
    }
    if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix) && s->matrixCoeffs) {
        if (CFStringRef cs = cfFromColourCode(2, s->matrixCoeffs)) {
            *static_cast<CFTypeRef *>(out) = CFRetain(cs);
            return noErr;
        }
    }
    return kCMBaseObjectError_ValueNotAvailable;
}

OSStatus encInvalidate(CMBaseObjectRef o) {
    EncoderState *s = stateOf(o);
    if (!s)
        return noErr;
    std::lock_guard<Mutex> guard(s->lock);
    if (s->pending.active)
        emitCollectedFrameLocked(s);
    s->pending = {};
    s->session.close();
    s->ownedTransport.reset();
    s->transport = nullptr;
    s->opened = false;
    s->needsRefresh = false;
    s->lastIdrPts = kCMTimeInvalid;
    return noErr;
}

void encFinalize(CMBaseObjectRef o) {
    EncoderState *s = stateOf(o);
    if (!s)
        return;
    delete s;
    *static_cast<EncoderState **>(CMBaseObjectGetDerivedStorage(o)) = nullptr;
    gLiveEncoders.fetch_sub(1, std::memory_order_acq_rel);
}

CFStringRef encCopyDebugDescription(CMBaseObjectRef o) {
    EncoderState *s = stateOf(o);
    return (s && s->isHevc) ? CFSTR("PhxVcnVt HEVC hardware encoder")
                            : CFSTR("PhxVcnVt H.264 hardware encoder");
}

// ---- VTVideoEncoder class callbacks ----
OSStatus encStartSession(VTVideoEncoderRef e, VTEncoderSessionRef session,
                         CMVideoDimensions dims) {
    EncoderState *s = stateOf(e);
    if (!s || dims.width < 16 || dims.height < 16 || dims.width > 4096 || dims.height > 2304 ||
        (dims.width & 1) != 0 || (dims.height & 1) != 0)
        return kVTParameterErr;
    std::lock_guard<Mutex> guard(s->lock);
    s->vtSession = session;
    s->width = static_cast<uint32_t>(dims.width);
    s->height = static_cast<uint32_t>(dims.height);
    return setAcceptedPixelFormats(s);
}

void emitEncodedOutputLocked(EncoderState *s, VTEncoderFrameRef frame, CMTime pts, CMTime dur,
                             VTEncodeInfoFlags emitFlags, int encRc,
                             const phx_vcn::EncodeFrameOutput &out) {
    OSStatus st = noErr;
    CMSampleBufferRef sb = nullptr;
    CMBlockBufferRef bb = nullptr;
    std::vector<uint8_t> avcc;
    if (encRc != 0 || out.annexB.empty()) {
        st = kVTVideoEncoderMalfunctionErr;
    } else {
        avcc = phx_vcn_enc::annexBToLengthPrefixed(out.annexB.data(), out.annexB.size(),
                                                   s->isHevc, true);
        if (avcc.empty()) {
            st = kVTVideoEncoderMalfunctionErr;
        } else {
            void *buf = malloc(avcc.size());
            if (!buf) {
                st = kVTAllocationFailedErr;
            } else {
                memcpy(buf, avcc.data(), avcc.size());
                st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, buf, avcc.size(),
                                                        kCFAllocatorMalloc, nullptr, 0, avcc.size(),
                                                        0, &bb);
                if (st != noErr) {
                    free(buf);
                } else {
                    const CMSampleTimingInfo timing = {dur, pts, pts};
                    const size_t sampleSize = avcc.size();
                    st = CMSampleBufferCreateReady(kCFAllocatorDefault, bb, s->formatDesc, 1, 1,
                                                   &timing, 1, &sampleSize, &sb);
                    if (st == noErr && sb) {
                        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sb, true);
                        if (attachments && CFArrayGetCount(attachments) > 0) {
                            CFMutableDictionaryRef att = const_cast<CFMutableDictionaryRef>(
                                static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0)));
                            if (!out.isIdr)
                                CFDictionarySetValue(att, kCMSampleAttachmentKey_NotSync,
                                                     kCFBooleanTrue);
                            CFDictionarySetValue(att, kCMSampleAttachmentKey_DependsOnOthers,
                                                 out.isIdr ? kCFBooleanFalse : kCFBooleanTrue);
                        }
                    }
                }
            }
        }
    }

    const OSStatus emitted = VTEncoderSessionEmitEncodedFrame(
        s->vtSession, frame, st, emitFlags, st == noErr ? sb : nullptr);
    if (st == noErr && sb && emitted == noErr) {
        if (emitFlags == 0)
            s->needsRefresh = false;
        if (out.isIdr && CMTIME_IS_NUMERIC(pts))
            s->lastIdrPts = pts;
    } else {
        s->needsRefresh = true;
    }
    if (sb)
        CFRelease(sb);
    if (bb)
        CFRelease(bb);
}

void emitCollectedFrameLocked(EncoderState *s) {
    if (!s->pending.active)
        return;
    const EncoderState::PendingVtFrame p = s->pending;
    s->pending = {};
    phx_vcn::EncodeFrameOutput out{};
    const int rc = s->session.collectFrame(p.slot, out);
    emitEncodedOutputLocked(s, p.frame, p.pts, p.dur, kVTEncodeInfo_Asynchronous, rc, out);
}

OSStatus encEncodeFrame(VTVideoEncoderRef e, VTEncoderFrameRef frame, CVImageBufferRef img,
                        CMTime pts, CMTime dur, CFDictionaryRef frameProps,
                        VTEncodeInfoFlags *infoFlagsOut) {
    EncoderState *s = stateOf(e);
    if (!s)
        return kVTParameterErr;

    std::lock_guard<Mutex> guard(s->lock);
    if (!img) {
        if (s->pending.active)
            emitCollectedFrameLocked(s);
        return kVTParameterErr;
    }
    const OSType pf = CVPixelBufferGetPixelFormatType(img);
    const bool isNv12Video = (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    const bool isNv12Full = (pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    const bool isBgra = (pf == kCVPixelFormatType_32BGRA);
    const bool isP010 = (pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);

    if (!isNv12Video && !isNv12Full && !isBgra && !isP010) {
        if (s->pending.active) emitCollectedFrameLocked(s);
        VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, kVTPixelTransferNotSupportedErr, 0,
                                         nullptr);
        return noErr;
    }
    if (isP010 && !s->isHevc) {
        if (s->pending.active) emitCollectedFrameLocked(s);
        VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, kVTPixelTransferNotSupportedErr, 0,
                                         nullptr);
        return noErr;
    }
    if (CVPixelBufferGetWidth(img) < s->width || CVPixelBufferGetHeight(img) < s->height) {
        if (s->pending.active) emitCollectedFrameLocked(s);
        VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, kVTParameterErr, 0, nullptr);
        return noErr;
    }

    const uint32_t inputDepth = isP010 ? 10u : 8u;
    if (s->bitDepthExplicit && s->bitDepth != inputDepth) {
        if (s->pending.active) emitCollectedFrameLocked(s);
        VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, kVTPixelTransferNotSupportedErr, 0,
                                         nullptr);
        return noErr;
    }
    if (s->opened && s->bitDepth != inputDepth) {
        if (s->pending.active) emitCollectedFrameLocked(s);
        VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, kVTPixelTransferNotSupportedErr, 0,
                                         nullptr);
        return noErr;
    }

    if (!s->opened && !s->failed) {
        s->bitDepth = inputDepth;
        s->fullRange = isNv12Full;
        if (!s->fpsKnown && CMTIME_IS_NUMERIC(dur)) {
            const double sec = CMTimeGetSeconds(dur);
            if (sec > 0.0005 && sec < 1.5) {
                s->fps = static_cast<uint32_t>(1.0 / sec + 0.5);
                s->fpsKnown = true;
            }
        }
        // Inherit color attachments from the first input frame if not explicitly set.
        if (!s->colorPrimaries) {
            CFTypeRef a = CVBufferCopyAttachment(img, kCVImageBufferColorPrimariesKey, nullptr);
            s->colorPrimaries = colourCodeFromCF(0, a);
            if (a)
                CFRelease(a);
        }
        if (!s->transferChars) {
            CFTypeRef a = CVBufferCopyAttachment(img, kCVImageBufferTransferFunctionKey, nullptr);
            s->transferChars = colourCodeFromCF(1, a);
            if (a)
                CFRelease(a);
        }
        if (!s->matrixCoeffs) {
            CFTypeRef a = CVBufferCopyAttachment(img, kCVImageBufferYCbCrMatrixKey, nullptr);
            s->matrixCoeffs = colourCodeFromCF(2, a);
            if (a)
                CFRelease(a);
        }

        const OSStatus ost = openEncoderLocked(s);
        if (ost != noErr) {
            if (s->pending.active) emitCollectedFrameLocked(s);
            s->failed = true;
            VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, ost, 0, nullptr);
            return noErr;
        }
    }
    if (s->failed) {
        if (s->pending.active) emitCollectedFrameLocked(s);
        VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, kVTVideoEncoderMalfunctionErr, 0,
                                         nullptr);
        return noErr;
    }

    // Screen capture can pause between changes. Enforce elapsed time independently
    // of the frame cap and start a fresh prediction chain on a timeline reset.
    bool forceKey = false;
    if (s->maxKeySeconds > 0 && CMTIME_IS_NUMERIC(pts)) {
        forceKey = !CMTIME_IS_NUMERIC(s->lastIdrPts) || pts.epoch != s->lastIdrPts.epoch ||
                   CMTimeCompare(pts, s->lastIdrPts) < 0 ||
                   CMTimeGetSeconds(CMTimeSubtract(pts, s->lastIdrPts)) >= s->maxKeySeconds;
    }
    if (frameProps) {
        CFTypeRef fk = CFDictionaryGetValue(frameProps, kVTEncodeFrameOptionKey_ForceKeyFrame);
        forceKey = forceKey || cfBoolValue(fk, false);
    }

    const CVReturn lockRc = CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    if (lockRc != kCVReturnSuccess) {
        if (s->pending.active) emitCollectedFrameLocked(s);
        VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, kVTVideoEncoderMalfunctionErr, 0,
                                         nullptr);
        return noErr;
    }

    phx_vcn::EncodeFrameInput in{};
    in.forceKeyFrame = forceKey || s->needsRefresh;
    if (isBgra) {
        in.format = phx_vcn::EncodePixelFormat::Bgra32;
        in.plane0 = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(img));
        in.stride0 = static_cast<uint32_t>(CVPixelBufferGetBytesPerRow(img));
    } else if (isP010) {
        in.format = phx_vcn::EncodePixelFormat::P010;
        in.plane0 = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(img, 0));
        in.stride0 = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(img, 0));
        in.plane1 = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(img, 1));
        in.stride1 = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(img, 1));
        in.plane0Bytes = static_cast<uint64_t>(CVPixelBufferGetHeightOfPlane(img, 0)) * in.stride0;
        in.plane1Bytes = static_cast<uint64_t>(CVPixelBufferGetHeightOfPlane(img, 1)) * in.stride1;
    } else {
        in.format = phx_vcn::EncodePixelFormat::Nv12;
        in.plane0 = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(img, 0));
        in.stride0 = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(img, 0));
        in.plane1 = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(img, 1));
        in.stride1 = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(img, 1));
        in.plane0Bytes = static_cast<uint64_t>(CVPixelBufferGetHeightOfPlane(img, 0)) * in.stride0;
        in.plane1Bytes = static_cast<uint64_t>(CVPixelBufferGetHeightOfPlane(img, 1)) * in.stride1;
    }

    if (s->session.pipelineDepth() >= 2u) {
        const uint32_t framesBefore = s->session.framesEncoded();
        uint32_t newSlot = 0;
        const int subRc = s->session.submitFrame(in, newSlot);
        CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        if (s->pending.active)
            emitCollectedFrameLocked(s);
        if (subRc != 0) {
            s->needsRefresh = true;
            VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, kVTVideoEncoderMalfunctionErr, 0,
                                             nullptr);
            if (infoFlagsOut)
                *infoFlagsOut = 0;
            return noErr;
        }
        if (framesBefore == 0 || in.forceKeyFrame) {
            s->needsRefresh = false;
            if (CMTIME_IS_NUMERIC(pts))
                s->lastIdrPts = pts;
        }
        s->pending = {true, newSlot, frame, pts, dur};
        if (infoFlagsOut)
            *infoFlagsOut = kVTEncodeInfo_Asynchronous;
        return noErr;
    }

    phx_vcn::EncodeFrameOutput out{};
    const int encRc = s->session.encodeFrame(in, out);
    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    emitEncodedOutputLocked(s, frame, pts, dur, 0, encRc, out);
    if (infoFlagsOut)
        *infoFlagsOut = 0;
    return noErr;
}

OSStatus encCompleteFrames(VTVideoEncoderRef e, CMTime until) {
    EncoderState *s = stateOf(e);
    if (!s)
        return noErr;
    std::lock_guard<Mutex> guard(s->lock);
    if (s->pending.active &&
        (!CMTIME_IS_NUMERIC(until) || !CMTIME_IS_NUMERIC(s->pending.pts) ||
         CMTimeCompare(s->pending.pts, until) <= 0))
        emitCollectedFrameLocked(s);
    return noErr;
}

OSStatus encCopySupportedProps(VTVideoEncoderRef e, CFDictionaryRef *out) {
    (void)e;
    if (!out)
        return kVTParameterErr;
    *out = static_cast<CFDictionaryRef>(CFRetain(supportedPropertiesDict()));
    return noErr;
}

// 4-byte-packed CMBaseClass & VTVideoEncoderClass held 4 bytes into 8-byte-aligned wrappers so
// every function pointer sits on an 8-byte boundary for dyld chained fixups.
struct alignas(8) BaseClassWrapper {
    uint32_t pad;
    CMBaseClass cls;
};

struct alignas(8) EncoderClassWrapper {
    uint32_t pad;
    VTVideoEncoderClass cls;
};

static const BaseClassWrapper kBaseClassHeld = {
    0u,
    {
        1u,  // version
        sizeof(EncoderState *),
        nullptr,  // equal
        &encInvalidate,
        &encFinalize,
        &encCopyDebugDescription,
        &encCopyProperty,
        &encSetProperty,
        nullptr,  // notificationBarrier
        nullptr,  // protocolTable
    },
};

static const EncoderClassWrapper kEncoderClassHeld = {
    0u,
    {
        kVTVideoEncoder_ClassVersion_1,
        &encStartSession,
        &encEncodeFrame,
        &encCompleteFrames,
        &encCopySupportedProps,
        {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
    },
};

static const VTVideoEncoderVTable kEncoderVTable = {
    {nullptr, &kBaseClassHeld.cls},
    &kEncoderClassHeld.cls,
};

OSStatus createEncoderInstance(FourCharCode codec, CFAllocatorRef alloc, VTVideoEncoderRef *out) {
    if (codec == kCMVideoCodecType_H264)
        gEncFactoryCallsAvc.fetch_add(1u, std::memory_order_relaxed);
    else if (codec == kCMVideoCodecType_HEVC)
        gEncFactoryCallsHevc.fetch_add(1u, std::memory_order_relaxed);
    else
        gEncFactoryCallsOther.fetch_add(1u, std::memory_order_relaxed);

    if (!out)
        return kVTParameterErr;
    if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC)
        return kVTCouldNotFindVideoEncoderErr;
    if (!PhxVcnVtEncoderAbiAvailable())
        return kVTCouldNotFindVideoEncoderErr;

    CMBaseObjectRef obj = nullptr;
    const OSStatus st =
        CMDerivedObjectCreate(alloc, &kEncoderVTable.base, VTVideoEncoderGetClassID(), &obj);
    if (st != noErr)
        return st;

    auto *s = new (std::nothrow) EncoderState();
    if (!s) {
        CFRelease(obj);
        return kVTAllocationFailedErr;
    }
    s->codec = codec;
    s->isHevc = (codec == kCMVideoCodecType_HEVC);
    *static_cast<EncoderState **>(CMBaseObjectGetDerivedStorage(obj)) = s;
    gLiveEncoders.fetch_add(1, std::memory_order_acq_rel);
    *out = obj;
    return noErr;
}

bool insideCompressionSessionCreate() {
    void *bt[48];
    const int n = backtrace(bt, 48);
    for (int i = 0; i < n; ++i) {
        Dl_info di{};
        if (dladdr(bt[i], &di) && di.dli_sname &&
            strstr(di.dli_sname, "VTCompressionSessionCreate") != nullptr)
            return true;
    }
    return false;
}

// Exact bounded process name only; never match wildcards/"all"/"1". VTEncoderXPCService is
// shared by arbitrary clients, so its name alone cannot authorize this late exception.
bool late_encoder_registration_allowed(const char *proc) {
    return proc && strcmp(proc, "UURemoteServer") == 0;
}

typedef OSStatus (*RegisterEncFn)(FourCharCode, CFDictionaryRef, void *);

OSStatus registerOneEncoder(RegisterEncFn regFn, FourCharCode codec, CFStringRef implId,
                            CFStringRef implName, int rating) {
    CFNumberRef r = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &rating);
    const void *llVals[2] = {kCFBooleanTrue, kCFBooleanFalse};
    CFArrayRef llrc = CFArrayCreate(kCFAllocatorDefault, llVals, 2, &kCFTypeArrayCallBacks);

    const void *selKeys[2] = {
        kVTCompressionPropertyKey_ProfileLevel,
        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
    };
    const void *selVals[2] = {
        supportedProfiles(codec == kCMVideoCodecType_HEVC),
        llrc,
    };
    CFDictionaryRef sel = CFDictionaryCreate(kCFAllocatorDefault, selKeys, selVals, 2,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);

    const void *keys[7] = {
        CFSTR("CMClassImplementationID"),
        CFSTR("CMClassImplementationName"),
        CFSTR("VTRating"),
        CFSTR("VTIsHardwareAccelerated"),
        kVTVideoEncoderList_SupportedSelectionProperties,
        kVTVideoEncoderList_EncoderID,
        kVTVideoEncoderList_IsHardwareAccelerated,
    };
    const void *vals[7] = {implId, implName, r, kCFBooleanTrue, sel, implId, kCFBooleanTrue};
    CFDictionaryRef info = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 7,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);

    const OSStatus st = regFn(codec, info, reinterpret_cast<void *>(&createEncoderInstance));
    CFRelease(info);
    CFRelease(sel);
    CFRelease(llrc);
    CFRelease(r);
    return st;
}

}  // namespace

extern "C" {

int PhxVcnVtEncoderAbiAvailable(void) {
    if (gInjectedEncodeTransport.load(std::memory_order_acquire) != nullptr)
        return 1;
    return phx_vcn::probeUserClientAbi() ? 1 : 0;
}

OSStatus PhxVcnVtCreateEncoderInstance(FourCharCode codecType, CFAllocatorRef allocator,
                                       void **instanceOut) {
    if (!instanceOut)
        return kVTParameterErr;
    *instanceOut = nullptr;
    VTVideoEncoderRef obj = nullptr;
    const OSStatus st = createEncoderInstance(codecType, allocator, &obj);
    if (st == noErr && obj)
        *instanceOut = reinterpret_cast<void *>(obj);
    return st;
}

void PhxVcnVtSetTestEncodeTransport(void *transport) {
    gInjectedEncodeTransport.store(static_cast<phx_vcn::Transport *>(transport),
                                   std::memory_order_release);
}

uint32_t PhxVcnVtEncoderFactoryCalls(uint32_t codec) {
    if (codec == kCMVideoCodecType_H264)
        return gEncFactoryCallsAvc.load(std::memory_order_relaxed);
    if (codec == kCMVideoCodecType_HEVC)
        return gEncFactoryCallsHevc.load(std::memory_order_relaxed);
    if (codec == 0)
        return gEncFactoryCallsAvc.load(std::memory_order_relaxed) +
               gEncFactoryCallsHevc.load(std::memory_order_relaxed) +
               gEncFactoryCallsOther.load(std::memory_order_relaxed);
    return gEncFactoryCallsOther.load(std::memory_order_relaxed);
}

int PhxVcnVtIsEncoderRegistered(void) {
    return gEncRegistered.load(std::memory_order_acquire);
}

int PhxVcnVtLiveEncoderObjects(void) {
    return gLiveEncoders.load(std::memory_order_acquire);
}

void PhxVcnVtResetEncoderDiagnostics(void) {
    gEncFactoryCallsAvc.store(0u, std::memory_order_relaxed);
    gEncFactoryCallsHevc.store(0u, std::memory_order_relaxed);
    gEncFactoryCallsOther.store(0u, std::memory_order_relaxed);
}

int NVEncVT_Register(int rating) {
    const char *noEnc = getenv("PHXVCNVT_NO_ENCODER");
    if (noEnc && strcmp(noEnc, "1") == 0)
        return 0;

    // Never register encoders inside VTDecoderXPCService (decode-only XPC daemon).
    const char *proc = getprogname();
    if (proc && strcmp(proc, "VTDecoderXPCService") == 0)
        return 0;

    // Preserve upstream nvencvt.c's late-registration guard for generic processes: VideoToolbox
    // enumerates Metal while creating a session, which can load NVMTLDriver (and run its one-shot
    // NMXVT_Register) after the first session already selected Apple's encoder. Switching a later
    // session to our encoder then mixes Apple parameter sets with our slices (T7.06). The exact
    // UU host processes are the only late-registration exception, because they need the one-shot
    // registration for subsequent real sessions and expose no earlier injection point.
    if (insideCompressionSessionCreate() && !late_encoder_registration_allowed(proc))
        return kVTCouldNotFindVideoEncoderErr;

    auto regFn =
        reinterpret_cast<RegisterEncFn>(dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo"));
    if (!regFn)
        return -ENOSYS;

    const int effRating = rating > 0 ? rating : 1100;
    const OSStatus stAvc = registerOneEncoder(
        regFn, kCMVideoCodecType_H264, CFSTR("org.nullarc.phxvcnvt.encoder.avc"),
        CFSTR("PhxVCN 4.0.2 H.264 Hardware Encoder"), effRating);
    const OSStatus stHevc = registerOneEncoder(
        regFn, kCMVideoCodecType_HEVC, CFSTR("org.nullarc.phxvcnvt.encoder.hevc"),
        CFSTR("PhxVCN 4.0.2 HEVC Hardware Encoder"), effRating);

    const bool ok = (stAvc == noErr && stHevc == noErr);
    gEncRegistered.store(ok ? 1 : 0, std::memory_order_release);
    if (ok)
        return 0;
    return stAvc != noErr ? static_cast<int>(stAvc) : static_cast<int>(stHevc);
}

}  // extern "C"
