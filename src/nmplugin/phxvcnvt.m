//
//  phxvcnvt.m — libphxvcnvt.dylib: the VideoToolbox decoder plug-in that routes H.264 and HEVC
//  to the VCN 4.0.2 stack.
//
//  Registration uses the private VTRegisterVideoDecoderWithInfo() (resolved with dlsym), the same
//  entry point VideoToolbox uses for plug-ins. The metadata says hardware-accelerated and rates
//  this decoder above the software decoders.
//
//  What is real here: codec/profile filtering from the bitstream parameter sets (H.264 Baseline /
//  Main / High 8-bit 4:2:0 for avc1/avc3 and HEVC Main / Main10 for hvc1/hev1, declining 4:2:2,
//  4:4:4, 12-bit and everything outside those codecs) and registration. The decoder object itself
//  is phxvcnvt_decoder.mm: a real CMBaseObject/VTVideoDecoder driven by the routing Session and a
//  VcnTransport.
//
//  Fail-closed: the create-instance function returns kVTCouldNotFindVideoDecoderErr when no
//  transport is available (production has none until the M2 user client), so VideoToolbox falls
//  back. PhxVcnVtDecoderAbiAvailable() reports the same condition.
//
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "phxvcnvt.h"

// -------------------------------------------------------------------------------------------------
// Diagnostics
// -------------------------------------------------------------------------------------------------

static _Atomic(uint32_t) gFactoryCallsAvc;
static _Atomic(uint32_t) gFactoryCallsHevc;
static _Atomic(uint32_t) gFactoryCallsVp9;
static _Atomic(uint32_t) gFactoryCallsAv1;
static _Atomic(uint32_t) gFactoryCallsOther;
static _Atomic(uint32_t) gSupportedCodecCalls;
static _Atomic(int) gLastDecline;
static _Atomic(int) gRegistered;

enum PhxVcnVtDecline {
    kDeclineNone = 0,
    kDeclineUnsupportedCodec = 1,
    kDeclineDecoderAbiUnavailable = 2,
};

uint32_t PhxVcnVtFactoryCalls(uint32_t codec) {
    if (codec == 0x61766331u || codec == 0x61766333u)  // 'avc1' / 'avc3'
        return atomic_load(&gFactoryCallsAvc);
    if (codec == 0x68766331u || codec == 0x68657631u)  // 'hvc1' / 'hev1'
        return atomic_load(&gFactoryCallsHevc);
    if (codec == 0x76703039u)  // 'vp09'
        return atomic_load(&gFactoryCallsVp9);
    if (codec == 0x61763031u)  // 'av01'
        return atomic_load(&gFactoryCallsAv1);
    if (codec == 0)
        return atomic_load(&gFactoryCallsAvc) + atomic_load(&gFactoryCallsHevc) +
               atomic_load(&gFactoryCallsVp9) + atomic_load(&gFactoryCallsAv1) +
               atomic_load(&gFactoryCallsOther);
    return atomic_load(&gFactoryCallsOther);
}

uint32_t PhxVcnVtSupportedCodecCalls(void) {
    return atomic_load(&gSupportedCodecCalls);
}

int PhxVcnVtIsRegistered(void) {
    return atomic_load(&gRegistered);
}

const char *PhxVcnVtLastDeclineReason(void) {
    switch (atomic_load(&gLastDecline)) {
    case kDeclineUnsupportedCodec:
        return "unsupported-codec";
    case kDeclineDecoderAbiUnavailable:
        return "decoder-abi-unavailable";
    default:
        return "none";
    }
}

void PhxVcnVtResetDiagnostics(void) {
    atomic_store(&gFactoryCallsAvc, 0u);
    atomic_store(&gFactoryCallsHevc, 0u);
    atomic_store(&gFactoryCallsVp9, 0u);
    atomic_store(&gFactoryCallsAv1, 0u);
    atomic_store(&gFactoryCallsOther, 0u);
    atomic_store(&gSupportedCodecCalls, 0u);
    atomic_store(&gLastDecline, kDeclineNone);
}

// -------------------------------------------------------------------------------------------------
// Parameter-set profile filtering
// -------------------------------------------------------------------------------------------------

typedef struct {
    const uint8_t *data;
    size_t bitSize;
    size_t bitPos;
    int failed;
} PhxBitReader;

static uint32_t brU(PhxBitReader *br, unsigned count) {
    uint32_t value = 0;
    for (unsigned i = 0; i < count; i++) {
        if (br->bitPos >= br->bitSize) {
            br->failed = 1;
            return 0;
        }
        const size_t byte = br->bitPos >> 3;
        const unsigned shift = 7u - (unsigned)(br->bitPos & 7u);
        value = (value << 1) | ((br->data[byte] >> shift) & 1u);
        br->bitPos++;
    }
    return value;
}

static uint32_t brUe(PhxBitReader *br) {
    unsigned leadingZeros = 0;
    while (br->bitPos < br->bitSize) {
        const size_t byte = br->bitPos >> 3;
        const unsigned shift = 7u - (unsigned)(br->bitPos & 7u);
        if (((br->data[byte] >> shift) & 1u) != 0)
            break;
        leadingZeros++;
        br->bitPos++;
        if (leadingZeros > 31) {
            br->failed = 1;
            return 0;
        }
    }
    if (br->bitPos >= br->bitSize) {
        br->failed = 1;
        return 0;
    }
    br->bitPos++;  // the terminating 1 bit
    uint32_t value = 0;
    for (unsigned i = 0; i < leadingZeros; i++) {
        if (br->bitPos >= br->bitSize) {
            br->failed = 1;
            return 0;
        }
        const size_t byte = br->bitPos >> 3;
        const unsigned shift = 7u - (unsigned)(br->bitPos & 7u);
        value = (value << 1) | ((br->data[byte] >> shift) & 1u);
        br->bitPos++;
    }
    return (1u << leadingZeros) - 1u + value;
}

// Removes emulation-prevention bytes (00 00 03 -> 00 00) using ISO/IEC 14496-10 section 7.4.1.1's
// stateless 3-byte rule (matching phx_bitstream.h ebspToRbsp). Returns the RBSP length, or 0 if
// the input exceeds `capacity`.
static size_t rbspUnescape(const uint8_t *src, size_t size, uint8_t *dst, size_t capacity) {
    size_t out = 0;
    size_t i = 0;
    while (i < size) {
        if (i + 2 < size && src[i + 2] > 3) {
            if (out + 2 > capacity)
                return 0;
            dst[out++] = src[i];
            dst[out++] = src[i + 1];
            i += 2;
        } else if (i + 2 < size && src[i] == 0 && src[i + 1] == 0 && src[i + 2] != 0) {
            if (src[i + 2] == 3) {
                if (out + 2 > capacity)
                    return 0;
                dst[out++] = 0;
                dst[out++] = 0;
                i += 3;
            } else {
                break;  // start code: not part of this NAL
            }
        } else {
            if (out >= capacity)
                return 0;
            dst[out++] = src[i++];
        }
    }
    return out;
}

static int isH264HighProfileIdc(uint8_t profileIdc) {
    switch (profileIdc) {
    case 100:  // High
    case 110:  // High 10
    case 122:  // High 4:2:2
    case 244:  // High 4:4:4 Predictive
    case 44:   // CAVLC 4:4:4
    case 83:   // Scalable Baseline
    case 86:   // Scalable High
    case 118:  // Multiview High
    case 128:  // Stereo High
    case 138:  // Multiview Depth High
    case 139:
    case 134:
    case 135:
        return 1;
    default:
        return 0;
    }
}

// H.264: Baseline (66), Main (77), High (100) at 8-bit 4:2:0 only.
static int h264SpsSupported(const uint8_t *nal, size_t size) {
    if (!nal || size < 4 || (nal[0] & 0x1fu) != 7u)
        return 0;
    uint8_t raw[512];
    const size_t rbspSize = rbspUnescape(nal + 1, size - 1, raw, sizeof(raw));
    if (rbspSize < 3)
        return 0;

    PhxBitReader br = {raw, rbspSize * 8u, 0, 0};
    const uint8_t profileIdc = (uint8_t)brU(&br, 8);
    brU(&br, 8);  // constraint_set flags
    brU(&br, 8);  // level_idc
    (void)brUe(&br);  // seq_parameter_set_id
    if (profileIdc != 66 && profileIdc != 77 && profileIdc != 100)
        return 0;  // everything else is 10/12-bit or non-4:2:0
    if (!isH264HighProfileIdc(profileIdc))
        return 1;

    uint32_t chromaFormatIdc = brUe(&br);
    if (chromaFormatIdc == 3)
        (void)brU(&br, 1);  // separate_colour_plane_flag
    const uint32_t bitDepthLumaMinus8 = brUe(&br);
    const uint32_t bitDepthChromaMinus8 = brUe(&br);
    if (br.failed || chromaFormatIdc != 1 || bitDepthLumaMinus8 != 0 || bitDepthChromaMinus8 != 0)
        return 0;
    return 1;
}

// HEVC: Main (profile_idc 1, 8-bit) and Main10 (profile_idc 2, 10-bit). 4:2:2, 4:4:4 and 12-bit
// are Range Extensions (profile_idc 4) or Still Picture (3), and are declined here.
static int hevcSpsSupported(const uint8_t *nal, size_t size) {
    if (!nal || size < 5 || ((nal[0] >> 1) & 0x3fu) != 33u)
        return 0;
    uint8_t raw[512];
    const size_t rbspSize = rbspUnescape(nal + 2, size - 2, raw, sizeof(raw));
    if (rbspSize < 2)
        return 0;
    PhxBitReader br = {raw, rbspSize * 8u, 0, 0};
    (void)brU(&br, 4);  // sps_video_parameter_set_id
    (void)brU(&br, 3);  // sps_max_sub_layers_minus1
    (void)brU(&br, 1);  // sps_temporal_id_nesting_flag
    (void)brU(&br, 2);  // general_profile_space
    (void)brU(&br, 1);  // general_tier_flag
    const uint32_t profileIdc = brU(&br, 5);
    if (br.failed)
        return 0;
    return profileIdc == 1 || profileIdc == 2;
}

static int h264FormatSupported(CMFormatDescriptionRef fmt) {
    size_t count = 0;
    const uint8_t *first = NULL;
    size_t firstSize = 0;
    int firstNalLength = 0;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, &first, &firstSize, &count,
                                                           &firstNalLength) != noErr ||
        count == 0)
        return 0;
    (void)first;
    (void)firstSize;
    (void)firstNalLength;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *ps = NULL;
        size_t psSize = 0;
        int nalLength = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ps, &psSize, NULL,
                                                               &nalLength) != noErr)
            continue;
        if (!ps || psSize == 0 || (ps[0] & 0x1fu) != 7u)
            continue;  // not an SPS
        return h264SpsSupported(ps, psSize);
    }
    return 0;
}

static int hevcFormatSupported(CMFormatDescriptionRef fmt) {
    size_t count = 0;
    const uint8_t *first = NULL;
    size_t firstSize = 0;
    int firstNalLength = 0;
    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, &first, &firstSize, &count,
                                                           &firstNalLength) != noErr ||
        count == 0)
        return 0;
    (void)first;
    (void)firstSize;
    (void)firstNalLength;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *ps = NULL;
        size_t psSize = 0;
        int nalLength = 0;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ps, &psSize, NULL,
                                                               &nalLength) != noErr)
            continue;
        if (!ps || psSize < 2 || ((ps[0] >> 1) & 0x3fu) != 33u)
            continue;  // not an SPS
        return hevcSpsSupported(ps, psSize);
    }
    return 0;
}

int PhxVcnVtProfileSupported(CMFormatDescriptionRef fmt) {
    if (!fmt || CFGetTypeID(fmt) != CMFormatDescriptionGetTypeID())
        return 0;
    const FourCharCode subType = CMFormatDescriptionGetMediaSubType(fmt);
    if (subType == 0x61766331u || subType == 0x61766333u)  // 'avc1' / 'avc3'
        return h264FormatSupported(fmt);
    if (subType == 0x68766331u || subType == 0x68657631u)  // 'hvc1' / 'hev1'
        return hevcFormatSupported(fmt);
    if (subType == 0x76703039u)  // 'vp09'
        return PhxVcnVtVp9Disabled() ? 0 : PhxVcnVtVp9Av1FormatSupported(fmt);
    if (subType == 0x61763031u)  // 'av01'
        return PhxVcnVtAv1Disabled() ? 0 : PhxVcnVtVp9Av1FormatSupported(fmt);
    return 0;
}

// -------------------------------------------------------------------------------------------------
// Factories and registration
// -------------------------------------------------------------------------------------------------

// VTRegisterVideoDecoderWithInfo takes the VTVideoDecoder create-instance function as its third
// argument and calls it as (codec, allocator, instanceOut). These trampolines only count and
// classify; phxvcnvt_decoder.mm creates the object.
static int phxvcnvtIsSupportedCodec(uint32_t codec) {
    if (codec == 0x61766331u ||  // 'avc1'
        codec == 0x61766333u ||  // 'avc3'
        codec == 0x68766331u ||  // 'hvc1'
        codec == 0x68657631u)    // 'hev1'
        return 1;
    if (codec == 0x76703039u)  // 'vp09'
        return !PhxVcnVtVp9Disabled();
    if (codec == 0x61763031u)  // 'av01'
        return !PhxVcnVtAv1Disabled();
    return 0;
}

static void phxvcnvtNoteResult(uint32_t codec, int32_t status) {
    if (status == 0)
        atomic_store(&gLastDecline, kDeclineNone);
    else if (!phxvcnvtIsSupportedCodec(codec))
        atomic_store(&gLastDecline, kDeclineUnsupportedCodec);
    else if (status == kVTCouldNotFindVideoDecoderErr && !PhxVcnVtDecoderAbiAvailable())
        atomic_store(&gLastDecline, kDeclineDecoderAbiUnavailable);
    else
        atomic_store(&gLastDecline, kDeclineUnsupportedCodec);
}

static int32_t phxvcnvtCreateAvc(FourCharCode codec, CFAllocatorRef allocator, void **out) {
    atomic_fetch_add(&gFactoryCallsAvc, 1u);
    atomic_fetch_add(&gSupportedCodecCalls, 1u);
    const int32_t status = PhxVcnVtCreateInstance((uint32_t)codec, allocator, out);
    phxvcnvtNoteResult((uint32_t)codec, status);
    return status;
}

static int32_t phxvcnvtCreateHevc(FourCharCode codec, CFAllocatorRef allocator, void **out) {
    atomic_fetch_add(&gFactoryCallsHevc, 1u);
    atomic_fetch_add(&gSupportedCodecCalls, 1u);
    const int32_t status = PhxVcnVtCreateInstance((uint32_t)codec, allocator, out);
    phxvcnvtNoteResult((uint32_t)codec, status);
    return status;
}

static int32_t phxvcnvtCreateVp9(FourCharCode codec, CFAllocatorRef allocator, void **out) {
    atomic_fetch_add(&gFactoryCallsVp9, 1u);
    atomic_fetch_add(&gSupportedCodecCalls, 1u);
    const int32_t status = PhxVcnVtCreateInstance((uint32_t)codec, allocator, out);
    phxvcnvtNoteResult((uint32_t)codec, status);
    return status;
}

static int32_t phxvcnvtCreateAv1(FourCharCode codec, CFAllocatorRef allocator, void **out) {
    atomic_fetch_add(&gFactoryCallsAv1, 1u);
    atomic_fetch_add(&gSupportedCodecCalls, 1u);
    const int32_t status = PhxVcnVtCreateInstance((uint32_t)codec, allocator, out);
    phxvcnvtNoteResult((uint32_t)codec, status);
    return status;
}

typedef int32_t (*PhxVtRegisterFn)(uint32_t, CFDictionaryRef, void *);

#if defined(PHXVCNVT_TEST_REGISTER)
// Unit tests link a shim registration function and compile this translation unit with
// -DPHXVCNVT_TEST_REGISTER; the production dylib resolves the private symbol at run time.
extern int32_t VTRegisterVideoDecoderWithInfo(uint32_t codecType, CFDictionaryRef info,
                                              void *factory);
static PhxVtRegisterFn phxvcnvtLookupRegister(void) {
    return &VTRegisterVideoDecoderWithInfo;
}
#else
static PhxVtRegisterFn phxvcnvtLookupRegister(void) {
    return (PhxVtRegisterFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
}
#endif

int NMXVT_Register(int rating) {
    PhxVtRegisterFn reg = phxvcnvtLookupRegister();
    if (!reg)
        return -ENOSYS;
    const int effectiveRating = rating > 0 ? rating : 1000;

    NSDictionary *avcInfo = @{
        @"CMClassImplementationID" : @"org.nullarc.phxvcnvt.avc",
        @"VTRating" : @(effectiveRating),
        @"VTIsHardwareAccelerated" : @YES,
    };
    NSDictionary *avc3Info = @{
        @"CMClassImplementationID" : @"org.nullarc.phxvcnvt.avc3",
        @"VTRating" : @(effectiveRating),
        @"VTIsHardwareAccelerated" : @YES,
    };
    NSDictionary *hevcInfo = @{
        @"CMClassImplementationID" : @"org.nullarc.phxvcnvt.hevc",
        @"VTRating" : @(effectiveRating),
        @"VTIsHardwareAccelerated" : @YES,
    };
    NSDictionary *hev1Info = @{
        @"CMClassImplementationID" : @"org.nullarc.phxvcnvt.hev1",
        @"VTRating" : @(effectiveRating),
        @"VTIsHardwareAccelerated" : @YES,
    };
    NSDictionary *vp9Info = @{
        @"CMClassImplementationID" : @"org.nullarc.phxvcnvt.vp9",
        @"VTRating" : @(effectiveRating),
        @"VTIsHardwareAccelerated" : @YES,
    };
    NSDictionary *av1Info = @{
        @"CMClassImplementationID" : @"org.nullarc.phxvcnvt.av1",
        @"VTRating" : @(effectiveRating),
        @"VTIsHardwareAccelerated" : @YES,
    };

    const int32_t avcRc =
        reg(0x61766331u, (__bridge CFDictionaryRef)avcInfo, (void *)&phxvcnvtCreateAvc);
    const int32_t avc3Rc =
        reg(0x61766333u, (__bridge CFDictionaryRef)avc3Info, (void *)&phxvcnvtCreateAvc);
    const int32_t hevcRc =
        reg(0x68766331u, (__bridge CFDictionaryRef)hevcInfo, (void *)&phxvcnvtCreateHevc);
    const int32_t hev1Rc =
        reg(0x68657631u, (__bridge CFDictionaryRef)hev1Info, (void *)&phxvcnvtCreateHevc);
    int32_t vp9Rc = 0;
    if (!PhxVcnVtVp9Disabled())
        vp9Rc = reg(0x76703039u, (__bridge CFDictionaryRef)vp9Info, (void *)&phxvcnvtCreateVp9);
    int32_t av1Rc = 0;
    if (!PhxVcnVtAv1Disabled())
        av1Rc = reg(0x61763031u, (__bridge CFDictionaryRef)av1Info, (void *)&phxvcnvtCreateAv1);
    const int ok =
        avcRc == 0 && avc3Rc == 0 && hevcRc == 0 && hev1Rc == 0 && vp9Rc == 0 && av1Rc == 0;
    atomic_store(&gRegistered, ok ? 1 : 0);
#if !defined(PHXVCNVT_TEST_REGISTER)
    if (ok) {
        // Also register VCN 4.0.2 hardware encoders in non-XPC processes (NVEncVT_Register skips
        // VTDecoderXPCService and mid-VTCompressionSessionCreate loads automatically).
        (void)NVEncVT_Register(effectiveRating);
    }
#endif
    if (ok)
        return 0;
    if (avcRc != 0)
        return avcRc;
    if (avc3Rc != 0)
        return avc3Rc;
    if (hevcRc != 0)
        return hevcRc;
    if (hev1Rc != 0)
        return hev1Rc;
    if (vp9Rc != 0)
        return vp9Rc;
    return av1Rc;
}

// -------------------------------------------------------------------------------------------------
// Load-time registration for VTDecoderXPCService
// -------------------------------------------------------------------------------------------------

// When the dylib is injected into VTDecoderXPCService, register before the first session is
// created. The plug-in path (NVMTL) does the same through its own constructor.
__attribute__((constructor)) static void phxvcnvtLoadTimeRegister(void) {
    const char *process = getprogname();
    if (!process || (strcmp(process, "VTDecoderXPCService") != 0 &&
                     strcmp(process, "VTDecoderXPCServiceZonto") != 0))
        return;
    (void)NMXVT_Register(1000);
}
