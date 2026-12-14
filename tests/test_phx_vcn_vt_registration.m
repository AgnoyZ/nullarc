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

// ---- tests ---------------------------------------------------------------------------------

static void testRegistrationMetadata(void) {
    resetShim();
    PhxVcnVtResetDiagnostics();
    assert(NMXVT_Register(0) == 0);
    assert(gCallCount == 2);
    expectRegisteredInfo(0, 0x61766331u, "org.nullarc.phxvcnvt.avc", 1000);
    expectRegisteredInfo(1, 0x68766331u, "org.nullarc.phxvcnvt.hevc", 1000);
    assert(PhxVcnVtIsRegistered() == 1);

    resetShim();
    assert(NMXVT_Register(1500) == 0);
    assert(gCallCount == 2);
    assert(dictionaryInt(gInfos[0], CFSTR("VTRating")) == 1500);
    assert(dictionaryInt(gInfos[1], CFSTR("VTRating")) == 1500);
}

static void testRegistrationFailure(void) {
    resetShim();
    gFailCodec = 0x68766331u;
    gFailStatus = -12345;
    assert(NMXVT_Register(1000) == -12345);
    assert(gCallCount == 2);
    assert(PhxVcnVtIsRegistered() == 0);

    resetShim();
    assert(NMXVT_Register(1000) == 0);
    assert(PhxVcnVtIsRegistered() == 1);
}

static void testFactoriesDecline(void) {
    resetShim();
    assert(NMXVT_Register(1000) == 0);
    void *avcFactory = gFactories[0];
    void *hevcFactory = gFactories[1];
    assert(avcFactory && hevcFactory);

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
    rc = ((CreateInstanceFn)hevcFactory)(0x68766331u, kCFAllocatorDefault, &instance);
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(PhxVcnVtFactoryCalls(0x68766331u) == 1);
    assert(PhxVcnVtSupportedCodecCalls() == 2);

    // A codec this plug-in does not implement is refused by the decoder object itself.
    instance = (void *)0x1;
    rc = ((CreateInstanceFn)avcFactory)(0x61763031u, kCFAllocatorDefault, &instance);  // 'av01'
    assert(rc == kVTCouldNotFindVideoDecoderErr);
    assert(instance == NULL);
    assert(strcmp(PhxVcnVtLastDeclineReason(), "unsupported-codec") == 0);
    assert(PhxVcnVtFactoryCalls(0) == 3);
    assert(PhxVcnVtSupportedCodecCalls() == 3);
}

static void testH264Profiles(void) {
    CMFormatDescriptionRef baseline = makeH264Format(66, 1, 0, 0);
    CMFormatDescriptionRef main = makeH264Format(77, 1, 0, 0);
    CMFormatDescriptionRef high = makeH264Format(100, 1, 0, 0);
    CMFormatDescriptionRef high10 = makeH264Format(110, 1, 2, 2);
    CMFormatDescriptionRef high422 = makeH264Format(122, 2, 0, 0);
    CMFormatDescriptionRef high444 = makeH264Format(244, 3, 0, 0);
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

static void testHevcProfiles(void) {
    CMFormatDescriptionRef main = makeHevcFormat(1, false);
    CMFormatDescriptionRef main10 = makeHevcFormat(2, true);
    CMFormatDescriptionRef still = makeHevcFormat(3, false);
    CMFormatDescriptionRef rext = makeHevcFormat(4, false);
    assert(PhxVcnVtProfileSupported(main) == 1);
    assert(PhxVcnVtProfileSupported(main10) == 1);
    assert(PhxVcnVtProfileSupported(still) == 0);
    assert(PhxVcnVtProfileSupported(rext) == 0);
    CFRelease(main);
    CFRelease(main10);
    CFRelease(still);
    CFRelease(rext);
}

static void testUnsupportedFormats(void) {
    assert(PhxVcnVtProfileSupported(NULL) == 0);

    CMFormatDescriptionRef genericAvc = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x61766331u, 640, 480, NULL,
                                          &genericAvc) == noErr);
    assert(PhxVcnVtProfileSupported(genericAvc) == 0);  // no parameter sets to inspect
    CFRelease(genericAvc);

    CMFormatDescriptionRef genericHevc = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x68766331u, 640, 480, NULL,
                                          &genericHevc) == noErr);
    assert(PhxVcnVtProfileSupported(genericHevc) == 0);
    CFRelease(genericHevc);

    CMFormatDescriptionRef av1 = NULL;
    assert(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 0x61763031u, 640, 480, NULL,
                                          &av1) == noErr);
    assert(PhxVcnVtProfileSupported(av1) == 0);
    CFRelease(av1);
}

int main(void) {
    testRegistrationMetadata();
    testRegistrationFailure();
    testFactoriesDecline();
    testH264Profiles();
    testHevcProfiles();
    testUnsupportedFormats();
    fprintf(stderr, "test_phx_vcn_vt_registration: all checks passed\n");
    return 0;
}
