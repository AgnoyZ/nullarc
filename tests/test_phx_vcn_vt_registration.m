//
//  test_phx_vcn_vt_registration.m — libphxvcnvt registration metadata, factories and profile
//  filtering, against a shim VTRegisterVideoDecoderWithInfo (no VideoToolbox session).
//
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nmplugin/nvmtl_video_decode_gate.h"
#include "nmplugin/phxvcnvt.h"

// The provider is compiled with -DPHXVCNVT_TEST_REGISTER, which turns its runtime dlsym into a
// direct reference to this symbol.
static int32_t gCallCount;
static uint32_t gCodecs[8];
static CFDictionaryRef gInfos[8];
static void *gFactories[8];
static uint32_t gFailCodec;
static int32_t gFailStatus = -1;

int32_t VTRegisterVideoDecoderWithInfo(uint32_t codec, CFDictionaryRef info, void *factory) {
    assert(gCallCount < 8);
    gCodecs[gCallCount] = codec;
    gInfos[gCallCount] = (CFDictionaryRef)CFRetain(info);
    gFactories[gCallCount] = factory;
    gCallCount++;
    if (codec == gFailCodec)
        return gFailStatus;
    return 0;
}

static void resetShim(void) {
    for (int i = 0; i < gCallCount; i++)
        CFRelease(gInfos[i]);
    gCallCount = 0;
    gFailCodec = 0;
    gFailStatus = -1;
    memset(gCodecs, 0, sizeof(gCodecs));
    memset(gInfos, 0, sizeof(gInfos));
    memset(gFactories, 0, sizeof(gFactories));
}

static int dictionaryInt(CFDictionaryRef dict, CFStringRef key) {
    CFNumberRef number = (CFNumberRef)CFDictionaryGetValue(dict, key);
    assert(number && CFGetTypeID(number) == CFNumberGetTypeID());
    int value = 0;
    assert(CFNumberGetValue(number, kCFNumberIntType, &value));
    return value;
}

static void expectRegisteredInfo(int index, uint32_t codec, const char *implementationId,
                                 int rating) {
    assert(gCodecs[index] == codec);
    CFDictionaryRef info = gInfos[index];
    assert(info && CFGetTypeID(info) == CFDictionaryGetTypeID());
    CFStringRef id = (CFStringRef)CFDictionaryGetValue(info, CFSTR("CMClassImplementationID"));
    assert(id && CFGetTypeID(id) == CFStringGetTypeID());
    char buffer[128] = {0};
    assert(CFStringGetCString(id, buffer, sizeof(buffer), kCFStringEncodingUTF8));
    assert(strcmp(buffer, implementationId) == 0);
    assert(dictionaryInt(info, CFSTR("VTRating")) == rating);
    CFBooleanRef accelerated = (CFBooleanRef)CFDictionaryGetValue(info, CFSTR("VTIsHardwareAccelerated"));
    assert(accelerated == kCFBooleanTrue);
    assert(gFactories[index] != NULL);
}

// ---- parameter-set builders ---------------------------------------------------------------

typedef struct {
    uint8_t bytes[256];
    size_t bitPos;
} BitWriter;

static void bwPut(BitWriter *w, uint32_t value, unsigned bits) {
    for (unsigned i = 0; i < bits; i++) {
        const unsigned bit = (value >> (bits - 1 - i)) & 1u;
        const size_t byte = w->bitPos >> 3;
        const unsigned shift = 7u - (unsigned)(w->bitPos & 7u);
        if (bit)
            w->bytes[byte] |= (uint8_t)(1u << shift);
        w->bitPos++;
    }
}

static void bwUe(BitWriter *w, uint32_t value) {
    const uint32_t codeNum = value + 1;
    unsigned bits = 0;
    while ((codeNum >> bits) > 1)
        bits++;
    bwPut(w, 0, bits);            // leading zeros
    bwPut(w, codeNum, bits + 1);  // 1 + suffix
}

static void bwSe(BitWriter *w, int32_t value) {
    const uint32_t mapped = value <= 0 ? (uint32_t)(-2 * value) : (uint32_t)(2 * value - 1);
    bwUe(w, mapped);
}

static size_t bwFinish(BitWriter *w) {
    bwPut(w, 1, 1);  // rbsp_stop_one_bit
    while ((w->bitPos & 7u) != 0)
        bwPut(w, 0, 1);
    return (w->bitPos + 7) / 8;
}

// Emulation-prevention escaping of the finished RBSP.
static size_t bwEbsp(const BitWriter *w, uint8_t *out, size_t capacity) {
    const size_t size = (w->bitPos + 7) / 8;
    size_t used = 0;
    unsigned zeros = 0;
    for (size_t i = 0; i < size; i++) {
        const uint8_t b = w->bytes[i];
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

// A fully valid 320x240 H.264 SPS NAL (0x67 + EBSP) for the requested profile.
static size_t makeH264Sps(uint8_t profileIdc, uint8_t chromaFormatIdc, uint8_t bitDepthLumaMinus8,
                          uint8_t bitDepthChromaMinus8, uint8_t out[32]) {
    BitWriter w = {{0}, 0};
    bwPut(&w, profileIdc, 8);
    bwPut(&w, 0, 8);  // constraint flags
    bwPut(&w, 41, 8); // level_idc
    bwUe(&w, 0);      // seq_parameter_set_id
    const int high = profileIdc == 100 || profileIdc == 110 || profileIdc == 122 ||
                     profileIdc == 244 || profileIdc == 44;
    if (high) {
        bwUe(&w, chromaFormatIdc);
        if (chromaFormatIdc == 3)
            bwPut(&w, 0, 1);  // separate_colour_plane_flag
        bwUe(&w, bitDepthLumaMinus8);
        bwUe(&w, bitDepthChromaMinus8);
        bwPut(&w, 0, 1);  // qpprime_y_zero_transform_bypass_flag
        bwPut(&w, 0, 1);  // seq_scaling_matrix_present_flag
    }
    bwUe(&w, 2);     // log2_max_frame_num_minus4
    bwUe(&w, 0);     // pic_order_cnt_type
    bwUe(&w, 4);     // log2_max_pic_order_cnt_lsb_minus4
    bwUe(&w, 3);     // max_num_ref_frames
    bwPut(&w, 0, 1); // gaps_in_frame_num_value_allowed_flag
    bwUe(&w, 19);    // pic_width_in_mbs_minus1  -> 320
    bwUe(&w, 14);    // pic_height_in_map_units_minus1 -> 240
    bwPut(&w, 1, 1); // frame_mbs_only_flag
    bwPut(&w, 1, 1); // direct_8x8_inference_flag
    bwPut(&w, 0, 1); // frame_cropping_flag
    bwPut(&w, 0, 1); // vui_parameters_present_flag
    (void)bwFinish(&w);
    out[0] = 0x67;
    return 1 + bwEbsp(&w, out + 1, 31);
}

static CMFormatDescriptionRef makeH264Format(uint8_t profileIdc, uint8_t chromaFormatIdc,
                                             uint8_t bitDepthLumaMinus8,
                                             uint8_t bitDepthChromaMinus8) {
    uint8_t sps[32];
    const size_t spsSize = makeH264Sps(profileIdc, chromaFormatIdc, bitDepthLumaMinus8,
                                       bitDepthChromaMinus8, sps);
    const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    const uint8_t *params[2] = {sps, pps};
    const size_t sizes[2] = {spsSize, sizeof(pps)};
    CMFormatDescriptionRef fmt = NULL;
    const OSStatus rc = CMVideoFormatDescriptionCreateFromH264ParameterSets(
        kCFAllocatorDefault, 2, params, sizes, 4, &fmt);
    assert(rc == noErr && fmt != NULL);
    return fmt;
}

static CMFormatDescriptionRef makeH264FormatWithCodec(FourCharCode codec, uint8_t profileIdc,
                                                      uint8_t chromaFormatIdc,
                                                      uint8_t bitDepthLumaMinus8,
                                                      uint8_t bitDepthChromaMinus8) {
    CMFormatDescriptionRef avc1 =
        makeH264Format(profileIdc, chromaFormatIdc, bitDepthLumaMinus8, bitDepthChromaMinus8);
    if (codec == 0x61766331u)
        return avc1;
    CFDictionaryRef extensions = CMFormatDescriptionGetExtensions(avc1);
    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(avc1);
    CMFormatDescriptionRef variant = NULL;
    const OSStatus rc = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, codec, dims.width, dims.height, extensions, &variant);
    CFRelease(avc1);
    assert(rc == noErr && variant != NULL);
    return variant;
}

typedef struct {
    uint8_t bytes[256];
    size_t size;
} Nal;

static Nal hevcNal(uint8_t nalType, const BitWriter *w) {
    Nal nal = {{0}, 0};
    nal.bytes[0] = (uint8_t)((nalType & 0x3fu) << 1);
    nal.bytes[1] = 0x01;  // temporal_id_plus1
    nal.size = 2;
    const size_t size = (w->bitPos + 7) / 8;
    unsigned zeros = 0;
    for (size_t i = 0; i < size; i++) {
        const uint8_t b = w->bytes[i];
        if (zeros == 2 && b <= 3) {
            nal.bytes[nal.size++] = 0x03;
            zeros = 0;
        }
        nal.bytes[nal.size++] = b;
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return nal;
}

static void writeHevcPtl(BitWriter *w, uint8_t profileIdc, uint8_t levelIdc) {
    bwPut(w, 0, 2);  // general_profile_space
    bwPut(w, 0, 1);  // general_tier_flag
    bwPut(w, profileIdc, 5);
    bwPut(w, 0x60000000u, 32);
    bwPut(w, 0, 32);
    bwPut(w, 0, 16);
    bwPut(w, levelIdc, 8);
}

static Nal makeHevcVps(bool tenBit) {
    BitWriter w = {{0}, 0};
    bwPut(&w, 0, 4);
    bwPut(&w, 3, 2);
    bwPut(&w, 0, 6);
    bwPut(&w, 0, 3);
    bwPut(&w, 1, 1);
    bwPut(&w, 0xffffu, 16);
    writeHevcPtl(&w, tenBit ? 2u : 1u, 120);
    bwPut(&w, 0, 1);
    bwUe(&w, 4);
    bwUe(&w, 2);
    bwUe(&w, 0);
    bwPut(&w, 0, 6);
    bwUe(&w, 0);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    (void)bwFinish(&w);
    return hevcNal(32, &w);
}

static Nal makeHevcSps(uint8_t profileIdc, bool tenBit) {
    BitWriter w = {{0}, 0};
    bwPut(&w, 0, 4);  // sps_video_parameter_set_id
    bwPut(&w, 0, 3);  // sps_max_sub_layers_minus1
    bwPut(&w, 1, 1);  // sps_temporal_id_nesting_flag
    writeHevcPtl(&w, profileIdc, 120);
    bwUe(&w, 0);      // sps_id
    bwUe(&w, 1);      // chroma_format_idc = 4:2:0
    bwUe(&w, 320);    // pic_width_in_luma_samples
    bwUe(&w, 240);    // pic_height_in_luma_samples
    bwPut(&w, 0, 1);  // conformance_window_flag
    bwUe(&w, tenBit ? 2u : 0u);
    bwUe(&w, tenBit ? 2u : 0u);
    bwUe(&w, 4);      // log2_max_pic_order_cnt_lsb_minus4
    bwPut(&w, 0, 1);  // sps_sub_layer_ordering_info_present_flag
    bwUe(&w, 4);
    bwUe(&w, 2);
    bwUe(&w, 0);
    bwUe(&w, 0);
    bwUe(&w, 3);
    bwUe(&w, 0);
    bwUe(&w, 3);
    bwUe(&w, 2);
    bwUe(&w, 2);
    bwPut(&w, 1, 1);  // scaling_list_enabled_flag
    bwPut(&w, 0, 1);  // sps_scaling_list_data_present_flag
    bwPut(&w, 1, 1);
    bwPut(&w, 1, 1);
    bwPut(&w, 0, 1);
    bwUe(&w, 2);  // num_short_term_ref_pic_sets
    bwUe(&w, 1);
    bwUe(&w, 0);
    bwUe(&w, 1);
    bwPut(&w, 1, 1);
    bwPut(&w, 0, 1);
    bwUe(&w, 1);
    bwUe(&w, 1);
    bwUe(&w, 0);
    bwPut(&w, 1, 1);
    bwUe(&w, 0);
    bwPut(&w, 1, 1);
    bwPut(&w, 0, 1);  // long_term_ref_pics_present_flag
    bwPut(&w, 1, 1);
    bwPut(&w, 1, 1);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    (void)bwFinish(&w);
    return hevcNal(33, &w);
}

static Nal makeHevcPps(void) {
    BitWriter w = {{0}, 0};
    bwUe(&w, 0);
    bwUe(&w, 0);
    bwPut(&w, 1, 1);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 3);
    bwPut(&w, 1, 1);
    bwPut(&w, 0, 1);
    bwUe(&w, 2);
    bwUe(&w, 1);
    bwSe(&w, -2);
    bwPut(&w, 0, 1);
    bwPut(&w, 1, 1);
    bwPut(&w, 1, 1);
    bwUe(&w, 1);
    bwSe(&w, -1);
    bwSe(&w, 1);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);  // tiles=0, wpp=0
    bwPut(&w, 1, 1);
    bwPut(&w, 1, 1);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    bwSe(&w, 0);
    bwSe(&w, 0);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    bwUe(&w, 0);
    bwPut(&w, 0, 1);
    bwPut(&w, 0, 1);
    (void)bwFinish(&w);
    return hevcNal(34, &w);
}

static CMFormatDescriptionRef makeHevcFormat(uint8_t profileIdc, bool tenBit) {
    const Nal vps = makeHevcVps(tenBit);
    const Nal sps = makeHevcSps(profileIdc, tenBit);
    const Nal pps = makeHevcPps();
    const uint8_t *params[3] = {vps.bytes, sps.bytes, pps.bytes};
    const size_t sizes[3] = {vps.size, sps.size, pps.size};
    CMFormatDescriptionRef fmt = NULL;
    const OSStatus rc = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        kCFAllocatorDefault, 3, params, sizes, 4, NULL, &fmt);
    assert(rc == noErr && fmt != NULL);
    return fmt;
}

static CMFormatDescriptionRef makeHevcFormatWithCodec(FourCharCode codec, uint8_t profileIdc,
                                                      bool tenBit) {
    CMFormatDescriptionRef hvc1 = makeHevcFormat(profileIdc, tenBit);
    if (codec == 0x68766331u)
        return hvc1;
    CFDictionaryRef extensions = CMFormatDescriptionGetExtensions(hvc1);
    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(hvc1);
    CMFormatDescriptionRef variant = NULL;
    const OSStatus rc = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, codec, dims.width, dims.height, extensions, &variant);
    CFRelease(hvc1);
    assert(rc == noErr && variant != NULL);
    return variant;
}

// ---- VP9 / AV1 format-description builders ------------------------------------------------

static CMFormatDescriptionRef makeAtomFormat(FourCharCode codec, uint32_t width, uint32_t height,
                                             CFStringRef atomKey, const uint8_t *atomBytes,
                                             size_t atomSize) {
    CMFormatDescriptionRef fmt = NULL;
    CFDataRef atom = NULL;
    CFDictionaryRef atoms = NULL;
    CFDictionaryRef extensions = NULL;
    if (atomBytes) {
        atom = CFDataCreate(kCFAllocatorDefault, atomBytes, (CFIndex)atomSize);
        const void *atomKeys[] = {atomKey};
        const void *atomValues[] = {atom};
        atoms = CFDictionaryCreate(kCFAllocatorDefault, atomKeys, atomValues, 1,
                                   &kCFTypeDictionaryKeyCallBacks,
                                   &kCFTypeDictionaryValueCallBacks);
        const void *extKeys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
        const void *extValues[] = {atoms};
        extensions = CFDictionaryCreate(kCFAllocatorDefault, extKeys, extValues, 1,
                                        &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
    }
    const OSStatus rc = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, (int32_t)width,
                                                       (int32_t)height, extensions, &fmt);
    assert(rc == noErr && fmt != NULL);
    if (extensions)
        CFRelease(extensions);
    if (atoms)
        CFRelease(atoms);
    if (atom)
        CFRelease(atom);
    return fmt;
}

static CMFormatDescriptionRef makeVp9Format(uint8_t profile, uint8_t bitDepth, uint8_t chroma,
                                            uint32_t width, uint32_t height) {
    // vpcC v1 FullBox: version/flags, profile, level, packed depth/chroma/range, colour, init size.
    const uint8_t vpcC[12] = {
        1, 0, 0, 0,
        profile, 41,
        (uint8_t)((bitDepth << 4) | ((chroma & 0x7u) << 1)),
        1, 1, 1,
        0, 0,
    };
    return makeAtomFormat(0x76703039u, width, height, CFSTR("vpcC"), vpcC, sizeof(vpcC));
}

static CMFormatDescriptionRef makeAv1Format(uint8_t seqProfile, uint8_t flags,
                                            uint32_t width, uint32_t height) {
    // av1C: marker=1/version=1, seq_profile/seq_level_idx_0, packed feature flags, reserved byte
    // 3 = 0 (reserved bits 7..5 = 0, initial_presentation_delay_present = 0, reserved low nibble 0).
    const uint8_t av1C[4] = {
        0x81,
        (uint8_t)((seqProfile << 5) | 8),
        flags,
        0x00,
    };
    return makeAtomFormat(0x61763031u, width, height, CFSTR("av1C"), av1C, sizeof(av1C));
}

// ---- tests ---------------------------------------------------------------------------------

static void testRegistrationMetadata(void) {
    resetShim();
    PhxVcnVtResetDiagnostics();
    assert(NMXVT_Register(0) == 0);
    assert(gCallCount == 6);
    expectRegisteredInfo(0, 0x61766331u, "org.nullarc.phxvcnvt.avc", 1000);
    expectRegisteredInfo(1, 0x61766333u, "org.nullarc.phxvcnvt.avc3", 1000);
    expectRegisteredInfo(2, 0x68766331u, "org.nullarc.phxvcnvt.hevc", 1000);
    expectRegisteredInfo(3, 0x68657631u, "org.nullarc.phxvcnvt.hev1", 1000);
    expectRegisteredInfo(4, 0x76703039u, "org.nullarc.phxvcnvt.vp9", 1000);
    expectRegisteredInfo(5, 0x61763031u, "org.nullarc.phxvcnvt.av1", 1000);
    assert(gFactories[0] == gFactories[1]);  // avc3 reuses phxvcnvtCreateAvc
    assert(gFactories[2] == gFactories[3]);  // hev1 reuses phxvcnvtCreateHevc
    assert(PhxVcnVtIsRegistered() == 1);

    resetShim();
    assert(NMXVT_Register(1500) == 0);
    assert(gCallCount == 6);
    for (int i = 0; i < 6; i++)
        assert(dictionaryInt(gInfos[i], CFSTR("VTRating")) == 1500);
}

static void testRegistrationFailure(void) {
    resetShim();
    gFailCodec = 0x61766333u;  // 'avc3'
    gFailStatus = -11111;
    assert(NMXVT_Register(1000) == -11111);
    assert(gCallCount == 6);
    assert(PhxVcnVtIsRegistered() == 0);

    resetShim();
    gFailCodec = 0x68766331u;
    gFailStatus = -12345;
    assert(NMXVT_Register(1000) == -12345);
    assert(gCallCount == 6);
    assert(PhxVcnVtIsRegistered() == 0);

    resetShim();
    gFailCodec = 0x68657631u;  // 'hev1'
    gFailStatus = -13579;
    assert(NMXVT_Register(1000) == -13579);
    assert(gCallCount == 6);
    assert(PhxVcnVtIsRegistered() == 0);

    resetShim();
    gFailCodec = 0x61763031u;
    gFailStatus = -23456;
    assert(NMXVT_Register(1000) == -23456);
    assert(gCallCount == 6);
    assert(PhxVcnVtIsRegistered() == 0);

    resetShim();
    assert(NMXVT_Register(1000) == 0);
    assert(PhxVcnVtIsRegistered() == 1);
}

static void testEnvDisableSwitches(void) {
    unsetenv("PHXVCNVT_NO_VP9");
    unsetenv("PHXVCNVT_NO_AV1");

    setenv("PHXVCNVT_NO_VP9", "1", 1);
    resetShim();
    assert(NMXVT_Register(1000) == 0);
    assert(gCallCount == 5);
    assert(gCodecs[0] == 0x61766331u && gCodecs[1] == 0x61766333u &&
           gCodecs[2] == 0x68766331u && gCodecs[3] == 0x68657631u &&
           gCodecs[4] == 0x61763031u);
    unsetenv("PHXVCNVT_NO_VP9");

    setenv("PHXVCNVT_NO_AV1", "1", 1);
    resetShim();
    assert(NMXVT_Register(1000) == 0);
    assert(gCallCount == 5);
    assert(gCodecs[0] == 0x61766331u && gCodecs[1] == 0x61766333u &&
           gCodecs[2] == 0x68766331u && gCodecs[3] == 0x68657631u &&
           gCodecs[4] == 0x76703039u);
    unsetenv("PHXVCNVT_NO_AV1");
}

static void testFactoriesDecline(void) {
    resetShim();
    assert(NMXVT_Register(1000) == 0);
    void *avcFactory = gFactories[0];
    void *avc3Factory = gFactories[1];
    void *hevcFactory = gFactories[2];
    void *hev1Factory = gFactories[3];
    void *vp9Factory = gFactories[4];
    void *av1Factory = gFactories[5];
    assert(avcFactory && avc3Factory && hevcFactory && hev1Factory && vp9Factory && av1Factory);
    assert(avcFactory == avc3Factory);
    assert(hevcFactory == hev1Factory);

    typedef int32_t (*CreateInstanceFn)(uint32_t, CFAllocatorRef, void **);
    PhxVcnVtResetDiagnostics();
    assert(PhxVcnVtDecoderAbiAvailable() == 0);

    void *instance = (void *)0x1;
    int32_t rc = ((CreateInstanceFn)avcFactory)(0x61766331u, kCFAllocatorDefault, &instance);
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(PhxVcnVtFactoryCalls(0x61766331u) == 1);
    assert(PhxVcnVtFactoryCalls(0x68766331u) == 0);
    assert(PhxVcnVtSupportedCodecCalls() == 1);
    assert(strcmp(PhxVcnVtLastDeclineReason(), "decoder-abi-unavailable") == 0);

    instance = (void *)0x1;
    rc = ((CreateInstanceFn)avc3Factory)(0x61766333u, kCFAllocatorDefault, &instance);
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(PhxVcnVtFactoryCalls(0x61766333u) == 2);
    assert(PhxVcnVtSupportedCodecCalls() == 2);
    assert(strcmp(PhxVcnVtLastDeclineReason(), "decoder-abi-unavailable") == 0);

    instance = (void *)0x1;
    rc = ((CreateInstanceFn)hevcFactory)(0x68766331u, kCFAllocatorDefault, &instance);
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(PhxVcnVtFactoryCalls(0x68766331u) == 1);
    assert(PhxVcnVtSupportedCodecCalls() == 3);

    instance = (void *)0x1;
    rc = ((CreateInstanceFn)hev1Factory)(0x68657631u, kCFAllocatorDefault, &instance);
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(PhxVcnVtFactoryCalls(0x68657631u) == 2);
    assert(PhxVcnVtSupportedCodecCalls() == 4);
    assert(strcmp(PhxVcnVtLastDeclineReason(), "decoder-abi-unavailable") == 0);

    instance = (void *)0x1;
    rc = ((CreateInstanceFn)vp9Factory)(0x76703039u, kCFAllocatorDefault, &instance);
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(PhxVcnVtFactoryCalls(0x76703039u) == 1);
    assert(PhxVcnVtSupportedCodecCalls() == 5);

    instance = (void *)0x1;
    rc = ((CreateInstanceFn)av1Factory)(0x61763031u, kCFAllocatorDefault, &instance);
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(PhxVcnVtFactoryCalls(0x61763031u) == 1);
    assert(PhxVcnVtSupportedCodecCalls() == 6);

    // A codec this plug-in does not implement is refused by the decoder object itself.
    instance = (void *)0x1;
    rc = ((CreateInstanceFn)avcFactory)(0x76703038u, kCFAllocatorDefault, &instance);  // 'vp08'
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(strcmp(PhxVcnVtLastDeclineReason(), "unsupported-codec") == 0);
    assert(PhxVcnVtFactoryCalls(0) == 7);
    assert(PhxVcnVtSupportedCodecCalls() == 7);
}

static void testH264Profiles(void) {
    const FourCharCode codecs[2] = {0x61766331u, 0x61766333u};  // 'avc1', 'avc3'
    for (int i = 0; i < 2; i++) {
        CMFormatDescriptionRef baseline = makeH264FormatWithCodec(codecs[i], 66, 1, 0, 0);
        CMFormatDescriptionRef main = makeH264FormatWithCodec(codecs[i], 77, 1, 0, 0);
        CMFormatDescriptionRef high = makeH264FormatWithCodec(codecs[i], 100, 1, 0, 0);
        CMFormatDescriptionRef high10 = makeH264FormatWithCodec(codecs[i], 110, 1, 2, 2);
        CMFormatDescriptionRef high422 = makeH264FormatWithCodec(codecs[i], 122, 2, 0, 0);
        CMFormatDescriptionRef high444 = makeH264FormatWithCodec(codecs[i], 244, 3, 0, 0);
        assert(PhxVcnVtProfileSupported(baseline) == 1);
        assert(PhxVcnVtProfileSupported(main) == 1);
        assert(PhxVcnVtProfileSupported(high) == 1);
        assert(PhxVcnVtProfileSupported(high10) == 0);
        assert(PhxVcnVtProfileSupported(high422) == 0);
        assert(PhxVcnVtProfileSupported(high444) == 0);
        CFRelease(baseline);
        CFRelease(main);
        CFRelease(high);
        CFRelease(high10);
        CFRelease(high422);
        CFRelease(high444);
    }
}

static void testHevcProfiles(void) {
    const FourCharCode codecs[2] = {0x68766331u, 0x68657631u};  // 'hvc1', 'hev1'
    for (int i = 0; i < 2; i++) {
        CMFormatDescriptionRef main = makeHevcFormatWithCodec(codecs[i], 1, false);
        CMFormatDescriptionRef main10 = makeHevcFormatWithCodec(codecs[i], 2, true);
        CMFormatDescriptionRef still = makeHevcFormatWithCodec(codecs[i], 3, false);
        CMFormatDescriptionRef rext = makeHevcFormatWithCodec(codecs[i], 4, false);
        assert(PhxVcnVtProfileSupported(main) == 1);
        assert(PhxVcnVtProfileSupported(main10) == 1);
        assert(PhxVcnVtProfileSupported(still) == 0);
        assert(PhxVcnVtProfileSupported(rext) == 0);
        CFRelease(main);
        CFRelease(main10);
        CFRelease(still);
        CFRelease(rext);
    }
}

static void testVp9Profiles(void) {
    CMFormatDescriptionRef profile0 = makeVp9Format(0, 8, 1, 1920, 1080);
    CMFormatDescriptionRef profile2 = makeVp9Format(2, 10, 1, 1920, 1080);
    CMFormatDescriptionRef badDepth0 = makeVp9Format(0, 10, 1, 1920, 1080);
    CMFormatDescriptionRef badDepth2 = makeVp9Format(2, 8, 1, 1920, 1080);
    CMFormatDescriptionRef profile1 = makeVp9Format(1, 8, 1, 1920, 1080);
    CMFormatDescriptionRef profile3 = makeVp9Format(3, 10, 3, 1920, 1080);
    CMFormatDescriptionRef badChroma = makeVp9Format(0, 8, 2, 1920, 1080);
    CMFormatDescriptionRef oddDims = makeVp9Format(0, 8, 1, 1919, 1080);
    assert(PhxVcnVtProfileSupported(profile0) == 1);
    assert(PhxVcnVtProfileSupported(profile2) == 1);
    assert(PhxVcnVtProfileSupported(badDepth0) == 0);
    assert(PhxVcnVtProfileSupported(badDepth2) == 0);
    assert(PhxVcnVtProfileSupported(profile1) == 0);
    assert(PhxVcnVtProfileSupported(profile3) == 0);
    assert(PhxVcnVtProfileSupported(badChroma) == 0);
    assert(PhxVcnVtProfileSupported(oddDims) == 0);

    // A vpcC with a codec initialization size past the end of the atom is rejected.
    const uint8_t badInit[12] = {1, 0, 0, 0, 0, 41, 0x81, 1, 1, 1, 0x10, 0x00};
    CMFormatDescriptionRef badInitFmt =
        makeAtomFormat(0x76703039u, 1920, 1080, CFSTR("vpcC"), badInit, sizeof(badInit));
    assert(PhxVcnVtProfileSupported(badInitFmt) == 0);

    setenv("PHXVCNVT_NO_VP9", "1", 1);
    assert(PhxVcnVtProfileSupported(profile0) == 0);
    unsetenv("PHXVCNVT_NO_VP9");

    CFRelease(profile0);
    CFRelease(profile2);
    CFRelease(badDepth0);
    CFRelease(badDepth2);
    CFRelease(profile1);
    CFRelease(profile3);
    CFRelease(badChroma);
    CFRelease(oddDims);
    CFRelease(badInitFmt);
}

static void testAv1Profiles(void) {
    CMFormatDescriptionRef main8 = makeAv1Format(0, 0x0c, 1920, 1080);
    CMFormatDescriptionRef main10 = makeAv1Format(0, 0x4c, 1920, 1080);
    CMFormatDescriptionRef profile1 = makeAv1Format(1, 0x0c, 1920, 1080);
    CMFormatDescriptionRef profile2 = makeAv1Format(2, 0x0c, 1920, 1080);
    CMFormatDescriptionRef twelveBit = makeAv1Format(0, 0x6c, 1920, 1080);
    CMFormatDescriptionRef monochrome = makeAv1Format(0, 0x1c, 1920, 1080);
    CMFormatDescriptionRef subsampled422 = makeAv1Format(0, 0x08, 1920, 1080);
    CMFormatDescriptionRef badPosition = makeAv1Format(0, 0x0f, 1920, 1080);
    assert(PhxVcnVtProfileSupported(main8) == 1);
    assert(PhxVcnVtProfileSupported(main10) == 1);
    assert(PhxVcnVtProfileSupported(profile1) == 0);
    assert(PhxVcnVtProfileSupported(profile2) == 0);
    assert(PhxVcnVtProfileSupported(twelveBit) == 0);
    assert(PhxVcnVtProfileSupported(monochrome) == 0);
    assert(PhxVcnVtProfileSupported(subsampled422) == 0);
    assert(PhxVcnVtProfileSupported(badPosition) == 0);

    // Bad marker/version byte, truncated av1C, and nonzero reserved av1C byte 3 bits are rejected.
    const uint8_t badMarker[4] = {0x80, 0x08, 0x0c, 0x00};
    CMFormatDescriptionRef badMarkerFmt =
        makeAtomFormat(0x61763031u, 1920, 1080, CFSTR("av1C"), badMarker, sizeof(badMarker));
    assert(PhxVcnVtProfileSupported(badMarkerFmt) == 0);
    const uint8_t truncated[3] = {0x81, 0x08, 0x0c};
    CMFormatDescriptionRef truncatedFmt =
        makeAtomFormat(0x61763031u, 1920, 1080, CFSTR("av1C"), truncated, sizeof(truncated));
    assert(PhxVcnVtProfileSupported(truncatedFmt) == 0);
    const uint8_t badReservedLow[4] = {0x81, 0x08, 0x0c, 0x0f};
    CMFormatDescriptionRef badReservedLowFmt =
        makeAtomFormat(0x61763031u, 1920, 1080, CFSTR("av1C"), badReservedLow, sizeof(badReservedLow));
    assert(PhxVcnVtProfileSupported(badReservedLowFmt) == 0);
    const uint8_t badReservedHigh[4] = {0x81, 0x08, 0x0c, 0x80};
    CMFormatDescriptionRef badReservedHighFmt =
        makeAtomFormat(0x61763031u, 1920, 1080, CFSTR("av1C"), badReservedHigh, sizeof(badReservedHigh));
    assert(PhxVcnVtProfileSupported(badReservedHighFmt) == 0);
    const uint8_t delayPresent[4] = {0x81, 0x08, 0x0c, 0x13};
    CMFormatDescriptionRef delayPresentFmt =
        makeAtomFormat(0x61763031u, 1920, 1080, CFSTR("av1C"), delayPresent, sizeof(delayPresent));
    assert(PhxVcnVtProfileSupported(delayPresentFmt) == 1);

    setenv("PHXVCNVT_NO_AV1", "1", 1);
    assert(PhxVcnVtProfileSupported(main8) == 0);
    unsetenv("PHXVCNVT_NO_AV1");

    CFRelease(main8);
    CFRelease(main10);
    CFRelease(profile1);
    CFRelease(profile2);
    CFRelease(twelveBit);
    CFRelease(monochrome);
    CFRelease(subsampled422);
    CFRelease(badPosition);
    CFRelease(badMarkerFmt);
    CFRelease(truncatedFmt);
    CFRelease(badReservedLowFmt);
    CFRelease(badReservedHighFmt);
    CFRelease(delayPresentFmt);
}

static void testUnsupportedFormats(void) {
    assert(PhxVcnVtProfileSupported(NULL) == 0);

    CMFormatDescriptionRef genericAvc = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x61766331u, 640, 480, NULL,
                                          &genericAvc) == noErr);
    assert(PhxVcnVtProfileSupported(genericAvc) == 0);  // no parameter sets to inspect
    CFRelease(genericAvc);

    CMFormatDescriptionRef genericAvc3 = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x61766333u, 640, 480, NULL,
                                          &genericAvc3) == noErr);
    assert(PhxVcnVtProfileSupported(genericAvc3) == 0);
    CFRelease(genericAvc3);

    CMFormatDescriptionRef genericHevc = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x68766331u, 640, 480, NULL,
                                          &genericHevc) == noErr);
    assert(PhxVcnVtProfileSupported(genericHevc) == 0);
    CFRelease(genericHevc);

    CMFormatDescriptionRef genericHev1 = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x68657631u, 640, 480, NULL,
                                          &genericHev1) == noErr);
    assert(PhxVcnVtProfileSupported(genericHev1) == 0);
    CFRelease(genericHev1);

    CMFormatDescriptionRef av1 = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x61763031u, 640, 480, NULL,
                                          &av1) == noErr);
    assert(PhxVcnVtProfileSupported(av1) == 0);
    CFRelease(av1);

    CMFormatDescriptionRef vp9 = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x76703039u, 640, 480, NULL,
                                          &vp9) == noErr);
    assert(PhxVcnVtProfileSupported(vp9) == 0);
    CFRelease(vp9);
}

static void testConstructorRegistrationGuard(void) {
    // Mirrors the exact guard enforced by NVMTLDevice.m::nvmtl_nmxvt_register_at_load():
    //   1. WindowServer is strictly excluded even when NVMTL_VCNVT=1.
    //   2. NVMTL_VCNVT=0 kill switch overrides all legacy spellings.
    //   3. VTDecoderXPCService, VTDecoderXPCServiceZonto, and GUI/browser processes are permitted
    //      only for AMD (0x1002) when the canonical/legacy gate resolves to "1".
    const char *on = nvmtl_vcnvt_enabled("1", NULL, NULL, NULL);
    const char *killed = nvmtl_vcnvt_enabled("0", "1", "1", "1");
    const char *unset = nvmtl_vcnvt_enabled(NULL, NULL, NULL, NULL);
    assert(on != NULL);
    assert(killed == NULL);
    assert(unset == NULL);

    assert(nvmtl_nmxvt_registration_allowed(0x1002, "VTDecoderXPCService", on) == 1);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, "VTDecoderXPCServiceZonto", on) == 1);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, "Google Chrome Helper (GPU)", on) == 1);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, "com.apple.WebKit.GPU", on) == 1);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, "IINA", on) == 1);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, "QuickTime Player", on) == 1);

    assert(nvmtl_nmxvt_registration_allowed(0x1002, "WindowServer", on) == 0);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, "VTDecoderXPCService", killed) == 0);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, "Google Chrome Helper (GPU)", killed) == 0);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, "VTDecoderXPCService", unset) == 0);
    assert(nvmtl_nmxvt_registration_allowed(0x10de, "VTDecoderXPCService", on) == 0);
    assert(nvmtl_nmxvt_registration_allowed(0x8086, "VTDecoderXPCService", on) == 0);
    assert(nvmtl_nmxvt_registration_allowed(0x1002, NULL, on) == 0);
}

int main(void) {
    unsetenv("NVMTL_VCNVT");
    unsetenv("NVMTL_VCN_VT");
    unsetenv("NMXVT");
    unsetenv("PHXVCNVT_REAL");
    unsetenv("PHXVCNVT_NO_VP9");
    unsetenv("PHXVCNVT_NO_AV1");
    testRegistrationMetadata();
    testRegistrationFailure();
    testEnvDisableSwitches();
    testFactoriesDecline();
    testH264Profiles();
    testHevcProfiles();
    testVp9Profiles();
    testAv1Profiles();
    testUnsupportedFormats();
    testConstructorRegistrationGuard();
    fprintf(stderr, "test_phx_vcn_vt_registration: all checks passed\n");
    return 0;
}
