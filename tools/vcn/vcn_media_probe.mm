//
//  vcn_media_probe.mm — Real Media / AVFoundation + VideoToolbox verification probe for VCN 4.0.2.
//
//  Modes:
//    --dry-run (default)  Pure CPU/offline self-test. Verifies deterministic synthetic bitstreams,
//                         CoreMedia format descriptions, and the coherent-arena 58/128 MiB budgets.
//                         Never creates a VideoToolbox session and never touches IOKit or a GPU.
//    --live               Stage 2 hardware run:
//                           * reads live debug.phx_vcn_* and PhxBringup IORegistry arena properties,
//                           * loads libphxvcnvt.dylib (unless --no-plugin) and registers its VT decoders
//                             and encoders with high rating,
//                           * synthesizes real H.264, HEVC 8-bit and HEVC Main10 clips through
//                             VTCompressionSession, muxes them into QuickTime .mov clips with
//                             AVAssetWriter, demuxes them with AVAssetReader and decodes them with
//                             VTDecompressionSession (plus a direct AVAssetReader decode pass),
//                           * validates 1080p VP9 8/10-bit and AV1 8/10-bit arena preflight (and
//                             optional synthetic decode with --synthetic-vp9av1) or decodes supplied
//                             MP4/MOV/IVF files via --input,
//                           * verifies UsingHardwareAcceleratedVideoDecoder/Encoder, plugin factory
//                             calls, debug.phx_vcn_decodes/encodes/errors deltas, and frame integrity.
//
//  No files are left behind unless --keep-clips <dir> or --emit-fixtures <dir> is requested.
//
#import <AVFoundation/AVFoundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_gpuvm_budget.h"
#include "../../tests/fixtures/av1/av1_keyframes_1080p.inc"
#include "../../tests/fixtures/av1/av1_keyframes_4k.inc"

namespace {

// ---------------------------------------------------------------------------------------------
// Common helpers
// ---------------------------------------------------------------------------------------------

int gFailures = 0;
bool gVerbose = false;

#define CHECK_TRUE(cond, ...)                                                        \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "[FAIL] " __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                                   \
            gFailures++;                                                             \
        } else {                                                                     \
            printf("[PASS] " __VA_ARGS__);                                           \
            printf("\n");                                                            \
        }                                                                            \
    } while (0)

struct Options {
    bool live = false;
    bool noPlugin = false;
    bool syntheticVp9Av1 = false;
    bool skipEncode = false;
    bool skipDecode = false;
    bool skipVp9Av1 = false;
    bool allowSoftware = false;
    bool keepClips = false;
    bool emitFixtures = false;
    int width = 1920;
    int height = 1080;
    int frames = 3;
    int expectPoolMiB = 0;
    std::string pluginPath = "/Library/GPUBundles/nvmtl/libphxvcnvt.dylib";
    std::string inputPath;
    std::string clipDir;
    std::string fixtureDir;
    int inputBitDepth = 8;
    int inputWidth = 0;
    int inputHeight = 0;
    int inputExpectFrames = 0;
    double inputExpectMean = -1.0;
    double inputExpectTolerance = 3.0;
    bool expectVp9BrokerBlock = false;
};

uint32_t fnv1a32(const uint8_t *data, size_t len, uint32_t seed = 2166136261u) {
    uint32_t hash = seed;
    for (size_t i = 0; i < len; i++) {
        hash ^= data[i];
        hash *= 16777619u;
    }
    return hash;
}

uint32_t fnv1a32(const std::vector<uint8_t> &bytes, uint32_t seed = 2166136261u) {
    return fnv1a32(bytes.data(), bytes.size(), seed);
}

// ---------------------------------------------------------------------------------------------
// Deterministic synthetic bitstream builders (mirrors the offline VT tests)
// ---------------------------------------------------------------------------------------------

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

std::vector<uint8_t> makeH264Nal(uint8_t refIdc, uint8_t type, const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> out;
    out.reserve(1 + payload.size());
    out.push_back(static_cast<uint8_t>(((refIdc & 3u) << 5) | (type & 0x1fu)));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> makeH264Sps(uint32_t widthMbs, uint32_t heightMbs) {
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
    w.ue(2);  // log2_max_frame_num_minus4
    w.ue(0);
    w.ue(4);  // log2_max_pic_order_cnt_lsb_minus4
    w.ue(2);  // max_num_ref_frames
    w.bit(0);
    w.ue(widthMbs - 1);
    w.ue(heightMbs - 1);
    w.bit(1);
    w.bit(1);
    w.bit(0);
    w.bit(0);
    w.trailingBits();
    return makeH264Nal(3, 7, w.ebsp());
}

std::vector<uint8_t> makeH264Pps() {
    BitWriter w;
    w.ue(0);
    w.ue(0);
    w.bit(1);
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
    return makeH264Nal(3, 8, w.ebsp());
}

std::vector<uint8_t> makeH264IdrSlice(uint8_t payloadTag) {
    BitWriter w;
    w.ue(0);
    w.ue(2);
    w.ue(0);
    w.u(0, 6);
    w.ue(0);
    w.u(0, 8);
    w.bit(0);
    w.bit(0);
    w.u(payloadTag, 8);
    w.trailingBits();
    return makeH264Nal(3, 5, w.ebsp());
}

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

std::vector<uint8_t> makeHevcVps(uint8_t profileIdc) {
    BitWriter w;
    w.u(0, 4);
    w.u(3, 2);
    w.u(0, 6);
    w.u(0, 3);
    w.bit(1);
    w.u(0xffffu, 16);
    writeHevcProfileTierLevel(w, profileIdc, 120);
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

std::vector<uint8_t> makeHevcSps(uint32_t width, uint32_t height, uint8_t profileIdc) {
    const bool tenBit = profileIdc == 2;
    BitWriter w;
    w.u(0, 4);
    w.u(0, 3);
    w.bit(1);
    writeHevcProfileTierLevel(w, profileIdc, 120);
    w.ue(0);
    w.ue(1);
    w.ue(width);
    w.ue(height);
    w.bit(0);
    w.ue(tenBit ? 2u : 0u);
    w.ue(tenBit ? 2u : 0u);
    w.ue(4);
    w.bit(0);
    w.ue(4);
    w.ue(2);
    w.ue(0);
    w.ue(0);
    w.ue(3);
    w.ue(0);
    w.ue(3);
    w.ue(2);
    w.ue(2);
    w.bit(1);
    w.bit(0);
    w.bit(1);
    w.bit(1);
    w.bit(0);
    w.ue(0);
    w.bit(0);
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
    w.bit(0);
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
    w.bit(1);
    w.bit(0);
    w.ue(0);
    w.ue(2);
    w.trailingBits();
    return makeHevcNal(19, w);
}

std::vector<uint8_t> makeVp9KeySample(uint8_t profile, uint8_t bitDepth, uint32_t width,
                                      uint32_t height) {
    BitWriter w;
    w.u(2, 2);
    w.bit(profile & 1u);
    w.bit((profile >> 1) & 1u);
    w.bit(0);
    w.bit(0);
    w.bit(1);
    w.bit(0);
    w.u(0x498342u, 24);
    if (profile >= 2)
        w.bit(bitDepth == 12 ? 1u : 0u);
    w.u(2, 3);
    w.bit(0);
    w.u(width - 1u, 16);
    w.u(height - 1u, 16);
    w.bit(0);
    w.bit(0);
    w.bit(0);
    w.u(0, 2);
    w.u(20, 6);
    w.u(0, 3);
    w.bit(0);
    w.u(100, 8);
    w.bit(0);
    w.bit(0);
    w.bit(0);
    w.bit(0);
    if (((width + 63u) / 64u) > 64u)
        return {};
    w.bit(0);
    w.u(0, 16);
    w.byteAlign();
    for (int i = 0; i < 16; i++)
        w.bytes.push_back(static_cast<uint8_t>(0xa0 + i));
    return w.bytes;
}

// Deterministic, spec-valid 1920x1080 AV1 Main 8/10-bit lossless key temporal units embedded
// from the libaom-encoded tests/fixtures/av1/av1_pattern_{8,10}_1080p.ivf frame 0. The previous
// hand-built sample omitted the mandatory sequence_header_obu() trailing_bits() and carried 16
// bytes of non-conformant tile entropy, which wedged VCN 4.0.2 10-bit P010 decode into a timeout
// (Item 195 Step 4f: phx-vcn-timeout-status=38, debug.phx_vcn_errors 0->2, gpuvm_bos 12->0).
std::vector<uint8_t> makeAv1KeySample(bool highBitdepth, uint32_t width, uint32_t height) {
    if (width == 1920u && height == 1080u) {
        const uint8_t *data = highBitdepth ? kAv1Keyframe1080p10 : kAv1Keyframe1080p8;
        const size_t size = highBitdepth ? kAv1Keyframe1080p10Size : kAv1Keyframe1080p8Size;
        return std::vector<uint8_t>(data, data + size);
    }
    if (width == 3840u && height == 2160u) {
        const uint8_t *data = highBitdepth ? kAv1Keyframe4k10 : kAv1Keyframe4k8;
        const size_t size = highBitdepth ? kAv1Keyframe4k10Size : kAv1Keyframe4k8Size;
        return std::vector<uint8_t>(data, data + size);
    }
    return {};
}

// ---------------------------------------------------------------------------------------------
// CoreMedia format descriptions from the synthetic bitstreams (CPU-only)
// ---------------------------------------------------------------------------------------------

CMFormatDescriptionRef makeH264Format(const std::vector<uint8_t> &sps,
                                      const std::vector<uint8_t> &pps) {
    const uint8_t *params[2] = {sps.data(), pps.data()};
    const size_t sizes[2] = {sps.size(), pps.size()};
    CMFormatDescriptionRef fmt = nullptr;
    const OSStatus rc = CMVideoFormatDescriptionCreateFromH264ParameterSets(
        kCFAllocatorDefault, 2, params, sizes, 4, &fmt);
    return rc == noErr ? fmt : nullptr;
}

CMFormatDescriptionRef makeHevcFormat(const std::vector<uint8_t> &vps,
                                      const std::vector<uint8_t> &sps,
                                      const std::vector<uint8_t> &pps) {
    const uint8_t *params[3] = {vps.data(), sps.data(), pps.data()};
    const size_t sizes[3] = {vps.size(), sps.size(), pps.size()};
    CMFormatDescriptionRef fmt = nullptr;
    const OSStatus rc = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        kCFAllocatorDefault, 3, params, sizes, 4, nullptr, &fmt);
    return rc == noErr ? fmt : nullptr;
}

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
    const OSStatus rc = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, codec, static_cast<int32_t>(width), static_cast<int32_t>(height),
        extensions, &fmt);
    CFRelease(extensions);
    CFRelease(atoms);
    CFRelease(atom);
    return rc == noErr ? fmt : nullptr;
}

CMFormatDescriptionRef makeVp9Format(uint8_t profile, uint8_t bitDepth, uint32_t width,
                                     uint32_t height) {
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
    // av1C: marker=1/version=1, seq_profile=0/seq_level_idx_0=8, flags: high_bitdepth when
    // 10-bit, monochrome=0, chroma_subsampling_x/y=1, chroma_sample_position=0; byte 3 reserved
    // bits 7..5 = 0, initial_presentation_delay_present = 0, reserved low nibble = 0 (0x00).
    const uint8_t flags = static_cast<uint8_t>((bitDepth == 10 ? 0x40u : 0u) | 0x0cu);
    const uint8_t av1C[4] = {0x81, 0x08, flags, 0x00};
    return makeAtomFormat(0x61763031u, width, height, CFSTR("av1C"), av1C, sizeof(av1C));
}

// ---------------------------------------------------------------------------------------------
// IVF fixture writer (synthetic VP9/AV1 containers for Stage 2 / external inspection)
// ---------------------------------------------------------------------------------------------

void putLe16(std::vector<uint8_t> &out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}
void putLe32(std::vector<uint8_t> &out, uint32_t v) {
    for (int i = 0; i < 4; i++)
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xffu));
}
void putLe64(std::vector<uint8_t> &out, uint64_t v) {
    for (int i = 0; i < 8; i++)
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xffu));
}

bool writeIvf(const std::string &path, FourCharCode fourcc, uint32_t width, uint32_t height,
              const std::vector<std::vector<uint8_t>> &frames) {
    std::vector<uint8_t> out;
    out.insert(out.end(), {'D', 'K', 'I', 'F'});
    putLe16(out, 0);
    putLe16(out, 32);
    out.push_back(static_cast<uint8_t>((fourcc >> 24) & 0xffu));
    out.push_back(static_cast<uint8_t>((fourcc >> 16) & 0xffu));
    out.push_back(static_cast<uint8_t>((fourcc >> 8) & 0xffu));
    out.push_back(static_cast<uint8_t>(fourcc & 0xffu));
    putLe16(out, static_cast<uint16_t>(width));
    putLe16(out, static_cast<uint16_t>(height));
    putLe32(out, 30);
    putLe32(out, 1);
    putLe32(out, static_cast<uint32_t>(frames.size()));
    putLe32(out, 0);
    for (size_t i = 0; i < frames.size(); i++) {
        putLe32(out, static_cast<uint32_t>(frames[i].size()));
        putLe64(out, static_cast<uint64_t>(i));
        out.insert(out.end(), frames[i].begin(), frames[i].end());
    }
    FILE *f = fopen(path.c_str(), "wb");
    if (!f)
        return false;
    const bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

void writeAnnexB(const std::string &path, const std::vector<std::vector<uint8_t>> &nals) {
    FILE *f = fopen(path.c_str(), "wb");
    if (!f)
        return;
    for (const auto &nal : nals) {
        const uint8_t sc[4] = {0, 0, 0, 1};
        fwrite(sc, 1, 4, f);
        fwrite(nal.data(), 1, nal.size(), f);
    }
    fclose(f);
}

// ---------------------------------------------------------------------------------------------
// Dry-run / offline self-test
// ---------------------------------------------------------------------------------------------

bool checkFormat(CMFormatDescriptionRef fmt, FourCharCode expectedSubtype, uint32_t expectedW,
                 uint32_t expectedH, const char *name) {
    if (!fmt) {
        CHECK_TRUE(false, "format %s: creation failed", name);
        return false;
    }
    const FourCharCode sub = CMFormatDescriptionGetMediaSubType(fmt);
    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt);
    const bool ok = sub == expectedSubtype &&
                    static_cast<uint32_t>(dims.width) == expectedW &&
                    static_cast<uint32_t>(dims.height) == expectedH;
    CHECK_TRUE(ok, "format %s: subtype=0x%08x dims=%dx%d expected=0x%08x %ux%u", name, sub,
               dims.width, dims.height, expectedSubtype, expectedW, expectedH);
    CFRelease(fmt);
    return ok;
}

void checkArenaBudget(const char *name, uint32_t codec, uint32_t bitDepth, uint32_t want58,
                      uint32_t want128) {
    const uint32_t s58 = phx_vcn::coherentDpbSlotsForStream(
        codec, 1920, 1080, bitDepth, 8, phx_vcn::kLegacyBar0CoherentPoolBytes);
    const uint32_t s128 = phx_vcn::coherentDpbSlotsForStream(
        codec, 1920, 1080, bitDepth, 8, phx_vcn::kMaxCoherentPoolBytes);
    CHECK_TRUE(s58 == want58 && s128 == want128,
               "arena %s 1080p refs=8: slots@58MiB=%u (want %u) slots@128MiB=%u (want %u)",
               name, s58, want58, s128, want128);
    if (s128) {
        const uint64_t need = phx_vcn::coherentClientArenaBytes(codec, 1920, 1080, bitDepth, 8);
        const uint64_t charge = phx_vcn::coherentKernelArenaBytes(1920, 1080, bitDepth, s128);
        CHECK_TRUE(need <= charge && charge <= phx_vcn::kMaxCoherentPoolBytes,
                   "arena %s 1080p: client=%llu charge=%llu <= 128MiB", name,
                   (unsigned long long)need, (unsigned long long)charge);
    }
}

int runDryRun(const Options &opts) {
    printf("vcn_media_probe: dry-run (offline CPU self-test; no VT session, no GPU/VCN, no IOKit)\n");

    CHECK_TRUE(phx_vcn::kLegacyBar0CoherentPoolBytes == 60817408ull, "arena legacy pool = 58 MiB");
    CHECK_TRUE(phx_vcn::kMaxCoherentPoolBytes == 134217728ull, "arena max pool = 128 MiB");
    checkArenaBudget("VP9 8-bit", PHXN_VCN_CODEC_VP9, 8, 14, 14);
    checkArenaBudget("VP9 10-bit", PHXN_VCN_CODEC_VP9, 10, 0, 11);
    checkArenaBudget("AV1 8-bit", PHXN_VCN_CODEC_AV1, 8, 0, 22);
    checkArenaBudget("AV1 10-bit", PHXN_VCN_CODEC_AV1, 10, 0, 15);

    const uint32_t w = static_cast<uint32_t>(opts.width > 0 ? opts.width : 1920);
    const uint32_t h = static_cast<uint32_t>(opts.height > 0 ? opts.height : 1080);

    // H.264 synthetic parameter sets + IDR.
    const std::vector<uint8_t> h264Sps = makeH264Sps(20, 15);  // 320x240
    const std::vector<uint8_t> h264Pps = makeH264Pps();
    const std::vector<uint8_t> h264Idr = makeH264IdrSlice(0x99);
    checkFormat(makeH264Format(h264Sps, h264Pps), 0x61766331u, 320, 240, "H.264 High 320x240");
    CHECK_TRUE(h264Idr.size() > 2 && (h264Idr[0] & 0x1fu) == 5u, "H.264 synthetic IDR NAL valid");

    // HEVC Main / Main10 synthetic parameter sets.
    const std::vector<uint8_t> hevcVps8 = makeHevcVps(1);
    const std::vector<uint8_t> hevcSps8 = makeHevcSps(w, h, 1);
    const std::vector<uint8_t> hevcPps = makeHevcPps();
    const std::vector<uint8_t> hevcIdr = makeHevcIdrSlice();
    checkFormat(makeHevcFormat(hevcVps8, hevcSps8, hevcPps), 0x68766331u, w, h,
                "HEVC Main 8-bit");
    const std::vector<uint8_t> hevcVps10 = makeHevcVps(2);
    const std::vector<uint8_t> hevcSps10 = makeHevcSps(w, h, 2);
    checkFormat(makeHevcFormat(hevcVps10, hevcSps10, hevcPps), 0x68766331u, w, h,
                "HEVC Main10 10-bit");
    CHECK_TRUE(hevcIdr.size() > 2 && ((hevcIdr[0] >> 1) & 0x3fu) == 19u,
               "HEVC synthetic IDR NAL valid");

    // VP9 and AV1 synthetic 1080p samples / format descriptions.
    const std::vector<uint8_t> vp9_8 = makeVp9KeySample(0, 8, w, h);
    const std::vector<uint8_t> vp9_10 = makeVp9KeySample(2, 10, w, h);
    CHECK_TRUE(!vp9_8.empty() && !vp9_10.empty(), "VP9 synthetic 1080p 8/10-bit samples generated");
    checkFormat(makeVp9Format(0, 8, w, h), 0x76703039u, w, h, "VP9 Profile 0 8-bit");
    checkFormat(makeVp9Format(2, 10, w, h), 0x76703039u, w, h, "VP9 Profile 2 10-bit");

    const uint32_t av1W = 1920u, av1H = 1080u;
    const std::vector<uint8_t> av1_8 = makeAv1KeySample(false, av1W, av1H);
    const std::vector<uint8_t> av1_10 = makeAv1KeySample(true, av1W, av1H);
    CHECK_TRUE(av1_8.size() == kAv1Keyframe1080p8Size &&
                   av1_10.size() == kAv1Keyframe1080p10Size &&
                   !av1_8.empty() && !av1_10.empty(),
               "AV1 synthetic 1080p 8/10-bit samples generated: 8-bit=%zu 10-bit=%zu",
               av1_8.size(), av1_10.size());
    checkFormat(makeAv1Format(8, av1W, av1H), 0x61763031u, av1W, av1H, "AV1 Main 8-bit");
    checkFormat(makeAv1Format(10, av1W, av1H), 0x61763031u, av1W, av1H, "AV1 Main 10-bit");

    // 4K (3840x2160) AV1 Main 8-bit & 10-bit fixtures + dynamic GPUVM budget check.
    const uint32_t av14kW = 3840u, av14kH = 2160u;
    const std::vector<uint8_t> av1_4k_8 = makeAv1KeySample(false, av14kW, av14kH);
    const std::vector<uint8_t> av1_4k_10 = makeAv1KeySample(true, av14kW, av14kH);
    CHECK_TRUE(av1_4k_8.size() == kAv1Keyframe4k8Size &&
                   av1_4k_10.size() == kAv1Keyframe4k10Size &&
                   !av1_4k_8.empty() && !av1_4k_10.empty(),
               "AV1 4K (3840x2160) 8/10-bit samples embedded: 8-bit=%zu 10-bit=%zu",
               av1_4k_8.size(), av1_4k_10.size());
    checkFormat(makeAv1Format(8, av14kW, av14kH), 0x61763031u, av14kW, av14kH,
                "AV1 Main 4K 8-bit");
    checkFormat(makeAv1Format(10, av14kW, av14kH), 0x61763031u, av14kW, av14kH,
                "AV1 Main 4K 10-bit");
    CHECK_TRUE(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, av14kW, av14kH, 8, 8) == 0 &&
                   phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, av14kW, av14kH, 10, 8) == 0,
               "AV1 4K refs=8 refused by 128 MiB coherent arena (requires debug.phx_vcn_gpuvm=1)");
    CHECK_TRUE(phx_vcn::gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, av14kW, av14kH, 8, 8) == 8 &&
                   phx_vcn::gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, av14kW, av14kH, 10, 8) == 8,
               "AV1 4K refs=8 fits dynamic GPUVM BO quotas (8-bit=%llu B, 10-bit=%llu B)",
               (unsigned long long)phx_vcn::gpuVmStreamBytes(PHXN_VCN_CODEC_AV1, av14kW, av14kH, 8, 8),
               (unsigned long long)phx_vcn::gpuVmStreamBytes(PHXN_VCN_CODEC_AV1, av14kW, av14kH, 10, 8));

    // Determinism: generating twice must produce identical bytes and hashes.
    const std::vector<uint8_t> h264Again = makeH264Sps(20, 15);
    const std::vector<uint8_t> h264PpsAgain = makeH264Pps();
    const std::vector<uint8_t> vp9Again = makeVp9KeySample(0, 8, w, h);
    const std::vector<uint8_t> av1Again = makeAv1KeySample(false, av1W, av1H);
    CHECK_TRUE(fnv1a32(h264Sps) == fnv1a32(h264Again) &&
                   fnv1a32(h264Pps) == fnv1a32(h264PpsAgain),
               "H.264 deterministic hash: sps=%08x pps=%08x", fnv1a32(h264Sps),
               fnv1a32(h264Pps));
    CHECK_TRUE(fnv1a32(vp9_8) == fnv1a32(vp9Again), "VP9 deterministic hash: %08x bytes=%zu",
               fnv1a32(vp9_8), vp9_8.size());
    CHECK_TRUE(fnv1a32(av1_8) == fnv1a32(av1Again), "AV1 deterministic hash: %08x bytes=%zu",
               fnv1a32(av1_8), av1_8.size());

    if (opts.emitFixtures) {
        const std::string dir = opts.fixtureDir.empty() ? opts.clipDir : opts.fixtureDir;
        if (!dir.empty()) {
            mkdir(dir.c_str(), 0755);
            writeAnnexB(dir + "/synthetic_h264_320x240.h264", {h264Sps, h264Pps, h264Idr});
            writeAnnexB(dir + "/synthetic_hevc_main_8.h265", {hevcVps8, hevcSps8, hevcPps, hevcIdr});
            writeAnnexB(dir + "/synthetic_hevc_main10_10.h265",
                        {hevcVps10, hevcSps10, hevcPps, hevcIdr});
            writeIvf(dir + "/synthetic_vp9_8_1080p.ivf", 0x56503930u, w, h, {vp9_8});
            writeIvf(dir + "/synthetic_vp9_10_1080p.ivf", 0x56503930u, w, h, {vp9_10});
            writeIvf(dir + "/synthetic_av1_8_1080p.ivf", 0x41563031u, av1W, av1H, {av1_8});
            writeIvf(dir + "/synthetic_av1_10_1080p.ivf", 0x41563031u, av1W, av1H, {av1_10});
            writeIvf(dir + "/synthetic_av1_8_4k.ivf", 0x41563031u, av14kW, av14kH, {av1_4k_8});
            writeIvf(dir + "/synthetic_av1_10_4k.ivf", 0x41563031u, av14kW, av14kH, {av1_4k_10});
            printf("[INFO] fixtures written to %s\n", dir.c_str());
        }
    }

    printf("vcn_media_probe: dry-run %s (%d failures)\n", gFailures ? "FAILED" : "OK", gFailures);
    return gFailures ? 1 : 0;
}

// ---------------------------------------------------------------------------------------------
// Live helpers: sysctl, IORegistry, plugin diagnostics
// ---------------------------------------------------------------------------------------------

struct Counter {
    bool ok = false;
    int64_t value = 0;
};

Counter readCounter(const char *name) {
    uint8_t buf[16] = {};
    size_t len = sizeof(buf);
    if (sysctlbyname(name, buf, &len, nullptr, 0) != 0)
        return {};
    Counter c{};
    c.ok = true;
    if (len == 4) {
        int32_t v = 0;
        memcpy(&v, buf, sizeof(v));
        c.value = v;
    } else if (len == 8) {
        int64_t v = 0;
        memcpy(&v, buf, sizeof(v));
        c.value = v;
    } else {
        c.ok = false;
    }
    return c;
}

struct LiveCounters {
    Counter decodes;
    Counter encodes;
    Counter errors;
    Counter resets;
    Counter ctxActive;
    Counter arenaSource;
    Counter vcnVt;
    Counter umaVram;
};

LiveCounters readLiveCounters() {
    return LiveCounters{
        readCounter("debug.phx_vcn_decodes"),
        readCounter("debug.phx_vcn_encodes"),
        readCounter("debug.phx_vcn_errors"),
        readCounter("debug.phx_vcn_resets"),
        readCounter("debug.phx_vcn_ctx_active"),
        readCounter("debug.phx_vcn_arena_source"),
        readCounter("debug.phx_vcn_vt"),
        readCounter("debug.phx_uma_vram"),
    };
}

bool anyExplicitGateEnv() {
    const char *names[] = {"NVMTL_VCNVT", "NVMTL_VCN_VT", "NMXVT", "PHXVCNVT_REAL"};
    for (const char *name : names) {
        const char *v = getenv(name);
        if (v && *v)
            return true;
    }
    return false;
}

struct BringupProps {
    bool ok = false;
    uint64_t poolBytes = 0;
    std::string backing;
    uint64_t build = 0;
    uint64_t arenaState = 0;
    uint64_t arenaOff = 0;
};

CFTypeRef copyBringupProperty(io_registry_entry_t service, CFStringRef key) {
    return IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
}

uint64_t numberProperty(io_registry_entry_t service, CFStringRef key, bool *okOut = nullptr) {
    uint64_t value = 0;
    CFTypeRef ref = copyBringupProperty(service, key);
    bool ok = false;
    if (ref && CFGetTypeID(ref) == CFNumberGetTypeID()) {
        ok = CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberSInt64Type, &value);
    } else if (ref && CFGetTypeID(ref) == CFBooleanGetTypeID()) {
        value = CFBooleanGetValue(static_cast<CFBooleanRef>(ref)) ? 1u : 0u;
        ok = true;
    }
    if (ref)
        CFRelease(ref);
    if (okOut)
        *okOut = ok;
    return value;
}

std::string stringProperty(io_registry_entry_t service, CFStringRef key) {
    std::string out;
    CFTypeRef ref = copyBringupProperty(service, key);
    if (ref && CFGetTypeID(ref) == CFStringGetTypeID()) {
        char buf[256] = {};
        if (CFStringGetCString(static_cast<CFStringRef>(ref), buf, sizeof(buf), kCFStringEncodingUTF8))
            out = buf;
    }
    if (ref)
        CFRelease(ref);
    return out;
}

BringupProps readBringupProps() {
    BringupProps p{};
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!service)
        return p;
    p.ok = true;
    p.poolBytes = numberProperty(service, CFSTR("phx-vcn-arena-pool-bytes"));
    p.backing = stringProperty(service, CFSTR("phx-vcn-arena-backing"));
    p.build = numberProperty(service, CFSTR("phx-build"));
    p.arenaState = numberProperty(service, CFSTR("phx-vcn-arena-state"));
    p.arenaOff = numberProperty(service, CFSTR("phx-vcn-arena-off"));
    IOObjectRelease(service);
    return p;
}

bool waitForCounterAbove(const char *name, int64_t baseline, int timeoutMs) {
    const int stepMs = 100;
    for (int waited = 0; waited <= timeoutMs; waited += stepMs) {
        Counter c = readCounter(name);
        if (c.ok && c.value > baseline)
            return true;
        usleep(stepMs * 1000);
    }
    return false;
}

struct Plugin {
    void *handle = nullptr;
    int (*registerDecoder)(int) = nullptr;
    int (*registerEncoder)(int) = nullptr;
    uint32_t (*decoderFactoryCalls)(uint32_t) = nullptr;
    uint32_t (*encoderFactoryCalls)(uint32_t) = nullptr;
    int (*decoderAbiAvailable)(void) = nullptr;
    int (*encoderAbiAvailable)(void) = nullptr;
    int (*isDecoderRegistered)(void) = nullptr;
    int (*isEncoderRegistered)(void) = nullptr;
    const char *(*lastDeclineReason)(void) = nullptr;
    bool loaded = false;
    int decoderRegRc = -1;
    int encoderRegRc = -1;

    bool load(const std::string &path) {
        if (path.empty() || path == "none")
            return false;
        handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            fprintf(stderr, "[WARN] dlopen(%s) failed: %s\n", path.c_str(), dlerror());
            return false;
        }
        loaded = true;
        registerDecoder = reinterpret_cast<int (*)(int)>(dlsym(handle, "NMXVT_Register"));
        registerEncoder = reinterpret_cast<int (*)(int)>(dlsym(handle, "NVEncVT_Register"));
        decoderFactoryCalls =
            reinterpret_cast<uint32_t (*)(uint32_t)>(dlsym(handle, "PhxVcnVtFactoryCalls"));
        encoderFactoryCalls =
            reinterpret_cast<uint32_t (*)(uint32_t)>(dlsym(handle, "PhxVcnVtEncoderFactoryCalls"));
        decoderAbiAvailable =
            reinterpret_cast<int (*)(void)>(dlsym(handle, "PhxVcnVtDecoderAbiAvailable"));
        encoderAbiAvailable =
            reinterpret_cast<int (*)(void)>(dlsym(handle, "PhxVcnVtEncoderAbiAvailable"));
        isDecoderRegistered = reinterpret_cast<int (*)(void)>(dlsym(handle, "PhxVcnVtIsRegistered"));
        isEncoderRegistered =
            reinterpret_cast<int (*)(void)>(dlsym(handle, "PhxVcnVtIsEncoderRegistered"));
        lastDeclineReason =
            reinterpret_cast<const char *(*)(void)>(dlsym(handle, "PhxVcnVtLastDeclineReason"));
        if (registerDecoder)
            decoderRegRc = registerDecoder(1500);
        if (registerEncoder)
            encoderRegRc = registerEncoder(1500);
        return true;
    }

    uint32_t decCalls(uint32_t codec) const {
        return decoderFactoryCalls ? decoderFactoryCalls(codec) : 0u;
    }
    uint32_t encCalls(uint32_t codec) const {
        return encoderFactoryCalls ? encoderFactoryCalls(codec) : 0u;
    }
};

// ---------------------------------------------------------------------------------------------
// Live: frame creation, encode checks, decode checks
// ---------------------------------------------------------------------------------------------

CVPixelBufferRef makeTestPixelBuffer(uint32_t w, uint32_t h, bool tenBit, uint32_t frame) {
    const OSType pf = tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                             : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CVPixelBufferRef pb = nullptr;
    if (CVPixelBufferCreate(kCFAllocatorDefault, w, h, pf, nullptr, &pb) != kCVReturnSuccess || !pb)
        return nullptr;
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        return nullptr;
    }
    if (tenBit) {
        uint16_t *yBase = static_cast<uint16_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0) / 2u;
        for (uint32_t y = 0; y < h; y++) {
            uint16_t *row = yBase + static_cast<size_t>(y) * yStride;
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t v = 64u + ((x * 3u + y * 5u + frame * 17u) % 876u);
                row[x] = static_cast<uint16_t>(v << 6);
            }
        }
        uint16_t *uvBase = static_cast<uint16_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        const size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1) / 2u;
        for (uint32_t y = 0; y < h / 2u; y++) {
            uint16_t *row = uvBase + static_cast<size_t>(y) * uvStride;
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t v = 448u + ((x / 2u + y + frame * 3u) % 128u);
                row[x] = static_cast<uint16_t>(v << 6);
            }
        }
    } else {
        uint8_t *yBase = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        for (uint32_t y = 0; y < h; y++) {
            uint8_t *row = yBase + static_cast<size_t>(y) * yStride;
            for (uint32_t x = 0; x < w; x++)
                row[x] = static_cast<uint8_t>(16u + ((x * 3u + y * 5u + frame * 17u) % 220u));
        }
        uint8_t *uvBase = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        const size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (uint32_t y = 0; y < h / 2u; y++) {
            uint8_t *row = uvBase + static_cast<size_t>(y) * uvStride;
            for (uint32_t x = 0; x < w; x++)
                row[x] = static_cast<uint8_t>(96u + ((x / 2u + y + frame * 3u) % 64u));
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

struct EncodeCtx {
    std::mutex lock;
    std::vector<CMSampleBufferRef> samples;
    std::vector<OSStatus> statuses;
};

void encodeCallback(void *refcon, void *, OSStatus status, VTEncodeInfoFlags,
                    CMSampleBufferRef sampleBuffer) {
    auto *ctx = static_cast<EncodeCtx *>(refcon);
    std::lock_guard<std::mutex> guard(ctx->lock);
    ctx->statuses.push_back(status);
    if (sampleBuffer)
        ctx->samples.push_back(reinterpret_cast<CMSampleBufferRef>(
            const_cast<void *>(CFRetain(sampleBuffer))));
}

struct EncodeResult {
    bool ok = false;
    bool created = false;
    bool hardware = false;
    bool pluginSelected = false;
    uint32_t pluginCalls = 0;
    OSStatus createStatus = 0;
    size_t samples = 0;
    size_t callbackErrors = 0;
    std::string detail;
};

EncodeResult encodeClip(const char *name, FourCharCode codec, bool tenBit, const std::string &outPath,
                        const Options &opts, const Plugin &plugin) {
    EncodeResult res{};
    EncodeCtx ctx;
    const bool strict = plugin.loaded && !opts.allowSoftware;
    NSDictionary *spec = strict
        ? @{ (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder : @YES }
        : @{ (__bridge NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES };
    VTCompressionSessionRef session = nullptr;
    const uint32_t callsBefore = plugin.encCalls(codec);
    const OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, static_cast<int32_t>(opts.width), static_cast<int32_t>(opts.height),
        codec, (__bridge CFDictionaryRef)spec, nullptr, kCFAllocatorDefault, &encodeCallback, &ctx,
        &session);
    res.createStatus = st;
    if (st != noErr || !session) {
        res.detail = "VTCompressionSessionCreate failed";
        return res;
    }
    res.created = true;
    CFBooleanRef hw = nullptr;
    if (VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                              kCFAllocatorDefault, &hw) == noErr &&
        hw) {
        res.hardware = (hw == kCFBooleanTrue);
        CFRelease(hw);
    }

    if (tenBit) {
        const OSStatus ps = VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel,
                                                 kVTProfileLevel_HEVC_Main10_AutoLevel);
        if (ps != noErr)
            res.detail = "failed setting HEVC Main10 profile";
    }
    int32_t bitrate = (opts.width >= 1920) ? 12000000 : 4000000;
    CFNumberRef br = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bitrate);
    if (br) {
        (void)VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, br);
        CFRelease(br);
    }
    int32_t keyInt = 30;
    CFNumberRef ki = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &keyInt);
    if (ki) {
        (void)VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, ki);
        CFRelease(ki);
    }
    (void)VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    const OSStatus prep = VTCompressionSessionPrepareToEncodeFrames(session);
    if (prep != noErr) {
        res.detail = "VTCompressionSessionPrepareToEncodeFrames failed";
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
        return res;
    }

    for (int i = 0; i < opts.frames; i++) {
        CVPixelBufferRef pb = makeTestPixelBuffer(static_cast<uint32_t>(opts.width),
                                                  static_cast<uint32_t>(opts.height), tenBit,
                                                  static_cast<uint32_t>(i));
        if (!pb) {
            res.detail = "CVPixelBufferCreate failed";
            break;
        }
        const OSStatus enc = VTCompressionSessionEncodeFrame(
            session, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), nullptr, nullptr, nullptr);
        CVPixelBufferRelease(pb);
        if (enc != noErr) {
            res.detail = "VTCompressionSessionEncodeFrame failed at frame " + std::to_string(i);
            break;
        }
    }
    (void)VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
    VTCompressionSessionInvalidate(session);
    CFRelease(session);

    res.pluginCalls = plugin.encCalls(codec) - callsBefore;
    res.pluginSelected = res.pluginCalls > 0;
    {
        std::lock_guard<std::mutex> guard(ctx.lock);
        res.samples = ctx.samples.size();
        for (OSStatus s : ctx.statuses) {
            if (s != noErr)
                res.callbackErrors++;
        }
    }
    if (res.samples != static_cast<size_t>(opts.frames) || res.callbackErrors != 0 ||
        res.detail.empty() == false) {
        if (res.detail.empty())
            res.detail = "encode did not produce every frame cleanly";
        for (CMSampleBufferRef sb : ctx.samples)
            CFRelease(sb);
        return res;
    }

    // Mux the encoded samples into a QuickTime .mov with AVAssetWriter (passthrough input).
    CMFormatDescriptionRef fmt =
        CMSampleBufferGetFormatDescription(ctx.samples.front());
    if (!fmt) {
        res.detail = "encoded sample has no format description";
        for (CMSampleBufferRef sb : ctx.samples)
            CFRelease(sb);
        return res;
    }
    NSError *error = nil;
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:outPath.c_str()]];
    [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
    AVAssetWriter *writer = [[AVAssetWriter alloc] initWithURL:url
                                                      fileType:AVFileTypeQuickTimeMovie
                                                         error:&error];
    if (!writer) {
        res.detail = "AVAssetWriter init failed";
        for (CMSampleBufferRef sb : ctx.samples)
            CFRelease(sb);
        return res;
    }
    AVAssetWriterInput *input =
        [[AVAssetWriterInput alloc] initWithMediaType:AVMediaTypeVideo
                                       outputSettings:nil
                                    sourceFormatHint:fmt];
    input.expectsMediaDataInRealTime = NO;
    if (![writer canAddInput:input]) {
        res.detail = "AVAssetWriter cannot add video input";
        for (CMSampleBufferRef sb : ctx.samples)
            CFRelease(sb);
        return res;
    }
    [writer addInput:input];
    if (![writer startWriting]) {
        res.detail = "AVAssetWriter startWriting failed";
        for (CMSampleBufferRef sb : ctx.samples)
            CFRelease(sb);
        return res;
    }
    [writer startSessionAtSourceTime:kCMTimeZero];
    bool appendFailed = false;
    for (CMSampleBufferRef sb : ctx.samples) {
        int spins = 0;
        while (!input.readyForMoreMediaData && spins++ < 500)
            usleep(2000);
        if (![input appendSampleBuffer:sb]) {
            appendFailed = true;
            res.detail = std::string("AVAssetWriter append failed: ") +
                         ([[writer error] localizedDescription] ? [[[writer error] localizedDescription] UTF8String] : "unknown");
            break;
        }
    }
    [input markAsFinished];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{
        dispatch_semaphore_signal(sem);
    }];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_SEC));
    if (writer.status != AVAssetWriterStatusCompleted && !appendFailed) {
        res.detail = "AVAssetWriter finish status " + std::to_string(static_cast<int>(writer.status));
    }
    for (CMSampleBufferRef sb : ctx.samples)
        CFRelease(sb);
    (void)name;
    res.ok = res.detail.empty() && !appendFailed && writer.status == AVAssetWriterStatusCompleted;
    return res;
}

struct FrameStats {
    OSStatus status = 0;
    int64_t pts = 0;
    uint32_t pixFmt = 0;
    size_t width = 0;
    size_t height = 0;
    size_t lumaStride = 0;
    uint64_t lumaHash = 0;
    uint64_t lumaSamples = 0;
    double meanY = 0;
    int minY = 0;
    int maxY = 0;
    bool hasPlanes = false;
};

struct DecodeRecorder {
    std::mutex lock;
    std::vector<FrameStats> frames;
};

void decodeCallback(void *refcon, void *, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image,
                    CMTime pts, CMTime) {
    auto *rec = static_cast<DecodeRecorder *>(refcon);
    FrameStats fs;
    fs.status = status;
    if (CMTIME_IS_VALID(pts) && pts.timescale > 0)
        fs.pts = static_cast<int64_t>((static_cast<long double>(pts.value) * 1000.0L) /
                                      static_cast<long double>(pts.timescale));
    if (image) {
        CVPixelBufferRef pb = (CVPixelBufferRef)image;
        fs.pixFmt = CVPixelBufferGetPixelFormatType(pb);
        fs.width = CVPixelBufferGetWidth(pb);
        fs.height = CVPixelBufferGetHeight(pb);
        if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
            if (CVPixelBufferGetPlaneCount(pb) >= 1) {
                const uint8_t *base =
                    static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                const size_t rows = CVPixelBufferGetHeightOfPlane(pb, 0);
                fs.lumaStride = stride;
                if (base && stride && rows) {
                    fs.hasPlanes = true;
                    const bool tenBit =
                        fs.pixFmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
                    uint64_t sum = 0;
                    uint64_t count = 0;
                    uint32_t hash = 2166136261u;
                    int minV = 4096, maxV = -1;
                    for (size_t y = 0; y < rows; y++) {
                        if (!tenBit) {
                            const uint8_t *row = base + y * stride;
                            const size_t n = std::min<size_t>(fs.width, stride);
                            for (size_t x = 0; x < n; x++) {
                                const int v = row[x];
                                sum += static_cast<uint64_t>(v);
                                count++;
                                if (v < minV) minV = v;
                                if (v > maxV) maxV = v;
                                hash ^= row[x];
                                hash *= 16777619u;
                            }
                        } else {
                            const uint16_t *row =
                                reinterpret_cast<const uint16_t *>(base + y * stride);
                            const size_t n = std::min<size_t>(fs.width, stride / 2u);
                            for (size_t x = 0; x < n; x++) {
                                const int v = static_cast<int>(row[x] >> 6);
                                sum += static_cast<uint64_t>(v);
                                count++;
                                if (v < minV) minV = v;
                                if (v > maxV) maxV = v;
                                hash ^= static_cast<uint8_t>(v & 0xffu);
                                hash *= 16777619u;
                            }
                        }
                    }
                    fs.lumaSamples = count;
                    fs.meanY = count ? static_cast<double>(sum) / static_cast<double>(count) : 0.0;
                    fs.minY = minV;
                    fs.maxY = maxV;
                    fs.lumaHash = hash;
                }
            }
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
    }
    std::lock_guard<std::mutex> guard(rec->lock);
    rec->frames.push_back(fs);
}

struct DecodeSessionResult {
    bool created = false;
    OSStatus createStatus = 0;
    bool hardware = false;
    bool pluginSelected = false;
    uint32_t pluginCalls = 0;
    uint32_t frames = 0;
    uint32_t errorFrames = 0;
    int64_t firstPts = -1;
    int64_t lastPts = -1;
    uint64_t firstHash = 0;
    bool contentOk = false;
    double meanY = 0;
    int minY = 0;
    int maxY = 0;
    uint32_t pixFmt = 0;
    size_t width = 0;
    size_t height = 0;
    std::string detail;
};

bool queryHardwareDecode(VTDecompressionSessionRef session) {
    CFBooleanRef hw = nullptr;
    bool result = false;
    if (VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                              kCFAllocatorDefault, &hw) == noErr &&
        hw) {
        result = (hw == kCFBooleanTrue);
        CFRelease(hw);
    }
    return result;
}

DecodeSessionResult createAndDecodeFrames(CMFormatDescriptionRef fmt, FourCharCode codec,
                                          const std::vector<CMSampleBufferRef> &samples,
                                          uint32_t outCvFormat, bool requireHardware,
                                          bool expectContent, int bitDepth, bool strictPlugin,
                                          const Plugin &plugin) {
    DecodeSessionResult res{};
    DecodeRecorder rec;
    NSDictionary *spec = nil;
    if (requireHardware) {
        spec = @{
            (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES,
        };
    } else {
        spec = @{
            (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
        };
    }
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(outCvFormat),
    };
    VTDecompressionOutputCallbackRecord cb = {decodeCallback, &rec};
    VTDecompressionSessionRef session = nullptr;
    const uint32_t callsBefore = plugin.decCalls(codec);
    res.createStatus = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                                    (__bridge CFDictionaryRef)spec,
                                                    (__bridge CFDictionaryRef)attrs, &cb,
                                                    &session);
    res.created = (res.createStatus == noErr && session != nullptr);
    if (!res.created) {
        res.pluginCalls = plugin.decCalls(codec) - callsBefore;
        res.pluginSelected = res.pluginCalls > 0;
        res.detail = "VTDecompressionSessionCreate failed";
        return res;
    }
    res.hardware = queryHardwareDecode(session);
    for (CMSampleBufferRef sb : samples) {
        VTDecodeInfoFlags flags = 0;
        const OSStatus rc = VTDecompressionSessionDecodeFrame(session, sb, 0, nullptr, &flags);
        if (rc != noErr) {
            res.detail = "VTDecompressionSessionDecodeFrame failed";
            break;
        }
    }
    (void)VTDecompressionSessionWaitForAsynchronousFrames(session);
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    res.pluginCalls = plugin.decCalls(codec) - callsBefore;
    res.pluginSelected = res.pluginCalls > 0;

    {
        std::lock_guard<std::mutex> guard(rec.lock);
        res.frames = static_cast<uint32_t>(rec.frames.size());
        for (const FrameStats &fs : rec.frames) {
            if (fs.status != noErr)
                res.errorFrames++;
            if (res.frames && fs.pts >= 0) {
                if (res.firstPts < 0) {
                    res.firstPts = fs.pts;
                    res.firstHash = fs.lumaHash;
                    res.meanY = fs.meanY;
                    res.minY = fs.minY;
                    res.maxY = fs.maxY;
                    res.pixFmt = fs.pixFmt;
                    res.width = fs.width;
                    res.height = fs.height;
                }
                res.lastPts = fs.pts;
            }
        }
        if (expectContent && !rec.frames.empty()) {
            const FrameStats &fs = rec.frames.front();
            const double expectedMean = (bitDepth == 10) ? 501.5 : 125.5;
            const double tolerance = (bitDepth == 10) ? 120.0 : 45.0;
            res.contentOk = fs.hasPlanes && fs.width > 0 && fs.height > 0 && fs.maxY > fs.minY &&
                            fabs(fs.meanY - expectedMean) <= tolerance;
        } else {
            res.contentOk = !rec.frames.empty() && rec.frames.front().hasPlanes;
        }
    }
    if (strictPlugin && plugin.loaded && !res.pluginSelected && res.detail.empty())
        res.detail = "libphxvcnvt decoder factory was not selected";
    return res;
}

std::vector<CMSampleBufferRef> makeRawSamples(CMFormatDescriptionRef fmt,
                                              const std::vector<std::vector<uint8_t>> &payloads) {
    std::vector<CMSampleBufferRef> out;
    for (size_t i = 0; i < payloads.size(); i++) {
        const auto &payload = payloads[i];
        CMBlockBufferRef block = nullptr;
        if (CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, payload.size(),
                                               kCFAllocatorDefault, nullptr, 0, payload.size(), 0,
                                               &block) != noErr ||
            !block) {
            break;
        }
        if (CMBlockBufferReplaceDataBytes(payload.data(), block, 0, payload.size()) != noErr) {
            CFRelease(block);
            break;
        }
        CMSampleTimingInfo timing = {CMTimeMake(1, 1000), CMTimeMake(static_cast<int64_t>(1000 + i), 1000),
                                     kCMTimeInvalid};
        CMSampleBufferRef sb = nullptr;
        const size_t payloadSize = payload.size();
        if (CMSampleBufferCreateReady(kCFAllocatorDefault, block, fmt, 1, 1, &timing, 1,
                                      &payloadSize, &sb) != noErr ||
            !sb) {
            CFRelease(block);
            break;
        }
        CFRelease(block);
        out.push_back(sb);
    }
    return out;
}

struct MovieDecodeResult {
    bool ok = false;
    DecodeSessionResult vt;
    uint32_t readerFrames = 0;
    uint32_t readerErrors = 0;
    uint32_t readerPixFmt = 0;
    size_t readerWidth = 0;
    size_t readerHeight = 0;
    std::string detail;
};

MovieDecodeResult decodeMovie(const std::string &path, bool requireHardware, bool strictPlugin,
                              int expectedDepth, bool expectContent, const Plugin &plugin) {
    MovieDecodeResult out{};
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    NSArray<AVAssetTrack *> *tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
    AVAssetTrack *track = tracks.firstObject;
    if (!track) {
        out.detail = "movie has no video track";
        return out;
    }
    NSError *error = nil;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    if (!reader) {
        out.detail = "AVAssetReader init failed";
        return out;
    }
    AVAssetReaderTrackOutput *output =
        [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
    output.alwaysCopiesSampleData = NO;
    if (![reader canAddOutput:output]) {
        out.detail = "AVAssetReader cannot add track output";
        return out;
    }
    [reader addOutput:output];
    if (![reader startReading]) {
        out.detail = "AVAssetReader startReading failed";
        return out;
    }
    std::vector<CMSampleBufferRef> samples;
    CMFormatDescriptionRef fmt = nullptr;
    FourCharCode codec = 0;
    while (true) {
        CMSampleBufferRef sb = [output copyNextSampleBuffer];
        if (!sb)
            break;
        // CoreMedia's file-backed AVAssetReader may surface zero-sample marker buffers around
        // real track samples (empty edit/padding markers with no format description or data
        // buffer); skip those rather than treating the first marker as the whole track.
        CMFormatDescriptionRef sampleFmt = CMSampleBufferGetFormatDescription(sb);
        CMBlockBufferRef sampleData = CMSampleBufferGetDataBuffer(sb);
        if (!sampleFmt || CMSampleBufferGetNumSamples(sb) == 0 || !sampleData) {
            CFRelease(sb);
            continue;
        }
        if (!fmt)
            fmt = sampleFmt;
        codec = CMFormatDescriptionGetMediaSubType(sampleFmt);
        samples.push_back(sb);
    }
    if (samples.empty()) {
        out.detail = "AVAssetReader produced no compressed samples";
        if (reader.status != AVAssetReaderStatusCompleted)
            out.detail += " (status " + std::to_string(static_cast<int>(reader.status)) + ")";
        if (reader.error) {
            const char *desc = [[reader.error localizedDescription] UTF8String];
            out.detail += std::string(": ") + (desc ? desc : "unknown");
        }
        return out;
    }
    const uint32_t cvFormat = expectedDepth == 10
                                  ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                  : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    out.vt = createAndDecodeFrames(fmt, codec, samples, cvFormat, requireHardware, expectContent,
                                   expectedDepth, strictPlugin, plugin);
    for (CMSampleBufferRef sb : samples)
        CFRelease(sb);

    // Second pass: let AVAssetReader itself decode to CVPixelBuffers.
    AVAssetReader *reader2 = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    if (reader2) {
        NSDictionary *settings = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(cvFormat),
        };
        AVAssetReaderTrackOutput *decoded =
            [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:settings];
        if ([reader2 canAddOutput:decoded]) {
            [reader2 addOutput:decoded];
            if ([reader2 startReading]) {
                while (true) {
                    CMSampleBufferRef sb = [decoded copyNextSampleBuffer];
                    if (!sb)
                        break;
                    CVImageBufferRef image = CMSampleBufferGetImageBuffer(sb);
                    if (image) {
                        CVPixelBufferRef pb = (CVPixelBufferRef)image;
                        out.readerFrames++;
                        out.readerPixFmt = CVPixelBufferGetPixelFormatType(pb);
                        out.readerWidth = CVPixelBufferGetWidth(pb);
                        out.readerHeight = CVPixelBufferGetHeight(pb);
                    } else if (CMSampleBufferGetNumSamples(sb) > 0 ||
                               CMSampleBufferGetFormatDescription(sb) != nullptr) {
                        // Zero-sample marker buffers (no format, no data) are emitted by
                        // AVAssetReader around real samples; ignore only those.
                        out.readerErrors++;
                    }
                    CFRelease(sb);
                }
            }
            if (reader2.status == AVAssetReaderStatusFailed && out.readerErrors == 0) {
                out.readerErrors++;
                out.detail += "AVAssetReader decoded pass failed";
                if (reader2.error) {
                    const char *desc = [[reader2.error localizedDescription] UTF8String];
                    out.detail += std::string(": ") + (desc ? desc : "unknown");
                }
            }
        } else {
            out.detail += "AVAssetReader cannot add decoded output";
        }
    } else {
        out.detail += "AVAssetReader decoded-pass init failed";
    }
    out.ok = out.vt.created && out.vt.errorFrames == 0 && out.vt.frames > 0 &&
             out.vt.contentOk && out.readerFrames == out.vt.frames && out.readerErrors == 0 &&
             out.vt.detail.empty();
    return out;
}

// ---------------------------------------------------------------------------------------------
// Live entry
// ---------------------------------------------------------------------------------------------

int runLive(const Options &opts) {
    printf("vcn_media_probe: live (Stage 2 hardware run; pool-expected=%d MiB)\n", opts.expectPoolMiB);
    if (!anyExplicitGateEnv()) {
        // Preserve explicit opt-outs (e.g. NVMTL_VCNVT=0) but default the canonical gate on so a
        // standalone root/desktop CLI reaches the VCN transport like nvrm610.conf does for GUI apps.
        setenv("NVMTL_VCNVT", "1", 1);
        setenv("NVMTL_VCN_VT", "1", 1);
    }

    const LiveCounters before = readLiveCounters();
    const BringupProps propsBefore = readBringupProps();
    printf("[INFO] live: vcn_vt=%lld arena_source=%lld decodes=%lld encodes=%lld errors=%lld resets=%lld\n",
           (long long)before.vcnVt.value, (long long)before.arenaSource.value,
           (long long)before.decodes.value, (long long)before.encodes.value,
           (long long)before.errors.value, (long long)before.resets.value);
    printf("[INFO] live: phx-build=%llu backing=%s pool=%llu bytes arena-off=0x%llx state=%llu\n",
           (unsigned long long)propsBefore.build,
           propsBefore.backing.empty() ? "(unknown)" : propsBefore.backing.c_str(),
           (unsigned long long)propsBefore.poolBytes, (unsigned long long)propsBefore.arenaOff,
           (unsigned long long)propsBefore.arenaState);
    CHECK_TRUE(before.vcnVt.ok && before.vcnVt.value != 0,
               "live debug.phx_vcn_vt=%lld (must be 1 for VCN user client)",
               (long long)before.vcnVt.value);
    if (opts.expectPoolMiB > 0) {
        const uint64_t want = static_cast<uint64_t>(opts.expectPoolMiB) << 20;
        CHECK_TRUE(propsBefore.poolBytes == want,
                   "live arena pool=%llu bytes matches expected %d MiB (%llu)",
                   (unsigned long long)propsBefore.poolBytes, opts.expectPoolMiB,
                   (unsigned long long)want);
        CHECK_TRUE(propsBefore.backing.rfind("uma-", 0) == 0,
                   "live arena backing=%s is high-UMA", propsBefore.backing.c_str());
    } else if (propsBefore.poolBytes < phx_vcn::kMaxCoherentPoolBytes) {
        printf("[INFO] live: arena pool=%llu (%llu MiB), legacy fallback; pass --expect-pool-mib 128 to enforce 128 MiB\n",
               (unsigned long long)propsBefore.poolBytes,
               (unsigned long long)(propsBefore.poolBytes >> 20));
    }

    Plugin plugin;
    if (!opts.noPlugin) {
        if (!plugin.load(opts.pluginPath)) {
            if (!opts.allowSoftware) {
                CHECK_TRUE(false, "libphxvcnvt plugin could not be loaded (%s)", opts.pluginPath.c_str());
                return 1;
            }
            printf("[WARN] live: plugin unavailable; continuing in --allow-software fallback mode\n");
        } else {
            printf("[INFO] live: plugin loaded decoder_reg=%d encoder_reg=%d dec_abi=%d enc_abi=%d\n",
                   plugin.decoderRegRc, plugin.encoderRegRc, plugin.decoderAbiAvailable ? plugin.decoderAbiAvailable() : -1,
                   plugin.encoderAbiAvailable ? plugin.encoderAbiAvailable() : -1);
            if (!opts.allowSoftware) {
                CHECK_TRUE(plugin.decoderRegRc == 0 && plugin.encoderRegRc == 0,
                           "libphxvcnvt registered VT decoder+encoder (rc=%d/%d)", plugin.decoderRegRc,
                           plugin.encoderRegRc);
                CHECK_TRUE(!plugin.decoderAbiAvailable || plugin.decoderAbiAvailable() == 1,
                           "VCN decoder ABI available (real gate + kernel VCN advertised)");
                CHECK_TRUE(!plugin.encoderAbiAvailable || plugin.encoderAbiAvailable() == 1,
                           "VCN encoder ABI available (kernel VCN advertised)");
            }
        }
    } else {
        printf("[INFO] live: --no-plugin (software fallback verification only)\n");
    }

    // Create a scratch directory for generated clips unless the caller keeps them.
    std::string clipDir;
    bool ownClipDir = false;
    if (opts.keepClips && !opts.clipDir.empty()) {
        clipDir = opts.clipDir;
        mkdir(clipDir.c_str(), 0755);
    } else {
        @autoreleasepool {
            NSString *tmp = [NSTemporaryDirectory()
                stringByAppendingPathComponent:[NSString stringWithFormat:@"vcn_media_probe_%d",
                                                                          static_cast<int>(getpid())]];
            [[NSFileManager defaultManager] createDirectoryAtPath:tmp
                                      withIntermediateDirectories:YES
                                                       attributes:nil
                                                            error:nil];
            clipDir = [tmp UTF8String];
            ownClipDir = true;
        }
    }

    bool encodedAny = false;
    bool hardwareDecodeSeen = false;
    bool hardwareEncodeSeen = false;

    if (!opts.skipEncode) {
        struct ClipCase {
            const char *name;
            FourCharCode codec;
            bool tenBit;
            const char *ext;
        };
        const ClipCase clips[] = {
            {"h264_8bit", kCMVideoCodecType_H264, false, "h264_8.mov"},
            {"hevc_8bit", kCMVideoCodecType_HEVC, false, "hevc_8.mov"},
            {"hevc_main10", kCMVideoCodecType_HEVC, true, "hevc_main10.mov"},
        };
        for (const ClipCase &c : clips) {
            const std::string outPath = clipDir + "/" + c.ext;
            EncodeResult enc = encodeClip(c.name, c.codec, c.tenBit, outPath, opts, plugin);
            const bool strict = plugin.loaded && !opts.allowSoftware;
            CHECK_TRUE(enc.ok, "encode %s: VTCompressionSession -> AVAssetWriter clip (%zu frames)",
                       c.name, enc.samples);
            if (strict) {
                CHECK_TRUE(enc.hardware, "encode %s: UsingHardwareAcceleratedVideoEncoder=true",
                           c.name);
                CHECK_TRUE(enc.pluginSelected, "encode %s: libphxvcnvt encoder factory selected (%u calls)",
                           c.name, enc.pluginCalls);
            }
            hardwareEncodeSeen = hardwareEncodeSeen || enc.hardware;
            encodedAny = encodedAny || enc.ok;
            if (!enc.ok || !enc.detail.empty())
                printf("[INFO] encode %s: %s\n", c.name, enc.detail.c_str());

            if (!enc.ok || opts.skipDecode || !encodedAny)
                continue;
            const uint32_t decBefore = plugin.decCalls(c.codec);
            const bool expectContent = true;
            MovieDecodeResult dec = decodeMovie(outPath, strict, strict, c.tenBit ? 10 : 8,
                                                expectContent, plugin);
            CHECK_TRUE(dec.vt.created && dec.vt.errorFrames == 0 && dec.vt.frames > 0,
                       "decode %s: VTDecompressionSession delivered %u frames, errors=%u",
                       c.name, dec.vt.frames, dec.vt.errorFrames);
            CHECK_TRUE(dec.vt.hardware, "decode %s: UsingHardwareAcceleratedVideoDecoder=true",
                       c.name);
            CHECK_TRUE(dec.vt.pluginSelected && plugin.decCalls(c.codec) > decBefore,
                       "decode %s: libphxvcnvt decoder factory selected", c.name);
            CHECK_TRUE(dec.vt.contentOk,
                       "decode %s: frame integrity dims=%zux%zu pixfmt=0x%08x meanY=%.1f min=%d max=%d hash=%016llx",
                       c.name, dec.vt.width, dec.vt.height, dec.vt.pixFmt, dec.vt.meanY,
                       dec.vt.minY, dec.vt.maxY, (unsigned long long)dec.vt.firstHash);
            CHECK_TRUE(dec.ok, "decode %s: AVAssetReader decoded pass %u frames, errors=%u, pixfmt=0x%08x %zux%zu",
                       c.name, dec.readerFrames, dec.readerErrors, dec.readerPixFmt, dec.readerWidth,
                       dec.readerHeight);
            if (!dec.vt.detail.empty())
                printf("[INFO] decode %s: %s\n", c.name, dec.vt.detail.c_str());
            if (!dec.detail.empty())
                printf("[INFO] decode %s: %s\n", c.name, dec.detail.c_str());
            hardwareDecodeSeen = hardwareDecodeSeen || dec.vt.hardware;
        }
        if (ownClipDir && !opts.keepClips)
            [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:clipDir.c_str()]
                                                      error:nil];
    }

    // 1080p VP9/AV1 synthetic preflight (and optional decode) plus any supplied real input.
    if (!opts.skipVp9Av1) {
        struct SyntheticCase {
            const char *name;
            FourCharCode codec;
            uint8_t bitDepth;
            uint32_t cvFormat;
            bool av1;
        };
        const SyntheticCase synth[] = {
            {"vp9_8bit_1080p", 0x76703039u, 8, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, false},
            {"vp9_10bit_1080p", 0x76703039u, 10, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, false},
            {"av1_8bit_1080p", 0x61763031u, 8, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, true},
            {"av1_10bit_1080p", 0x61763031u, 10, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, true},
        };
        const uint32_t w = 1920, h = 1080;
        for (const SyntheticCase &c : synth) {
            CMFormatDescriptionRef fmt =
                c.av1 ? makeAv1Format(c.bitDepth, w, h)
                      : makeVp9Format(c.bitDepth == 10 ? 2 : 0, c.bitDepth, w, h);
            if (!fmt) {
                CHECK_TRUE(false, "synthetic %s format description failed", c.name);
                continue;
            }
            const uint32_t callsBefore = plugin.decCalls(c.codec);
            DecodeSessionResult pre{};
            DecodeRecorder rec;
            const bool strict = plugin.loaded && !opts.allowSoftware;
            NSDictionary *spec = strict
                ? @{ (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES }
                : @{ (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES };
            NSDictionary *attrs = @{
                (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(c.cvFormat),
            };
            VTDecompressionOutputCallbackRecord cb = {decodeCallback, &rec};
            VTDecompressionSessionRef session = nullptr;
            pre.createStatus = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                                            (__bridge CFDictionaryRef)spec,
                                                            (__bridge CFDictionaryRef)attrs, &cb,
                                                            &session);
            pre.created = (pre.createStatus == noErr && session != nullptr);
            if (pre.created) {
                pre.hardware = queryHardwareDecode(session);
                if (pre.hardware && opts.syntheticVp9Av1) {
                    const auto payload = c.av1 ? makeAv1KeySample(c.bitDepth == 10, w, h)
                                               : makeVp9KeySample(c.bitDepth == 10 ? 2 : 0,
                                                                  c.bitDepth, w, h);
                    const auto samples = makeRawSamples(fmt, {payload});
                    for (CMSampleBufferRef sb : samples) {
                        VTDecodeInfoFlags flags = 0;
                        (void)VTDecompressionSessionDecodeFrame(session, sb, 0, nullptr, &flags);
                    }
                    (void)VTDecompressionSessionWaitForAsynchronousFrames(session);
                    for (CMSampleBufferRef sb : samples)
                        CFRelease(sb);
                    {
                        std::lock_guard<std::mutex> guard(rec.lock);
                        pre.frames = static_cast<uint32_t>(rec.frames.size());
                        for (const FrameStats &fs : rec.frames) {
                            if (fs.status != noErr)
                                pre.errorFrames++;
                            pre.pixFmt = fs.pixFmt;
                            pre.width = fs.width;
                            pre.height = fs.height;
                            pre.firstHash = fs.lumaHash;
                        }
                    }
                }
                VTDecompressionSessionInvalidate(session);
                CFRelease(session);
            }
            pre.pluginCalls = plugin.decCalls(c.codec) - callsBefore;
            pre.pluginSelected = pre.pluginCalls > 0;
            // VTIsHardwareDecodeSupported is not the differentiator (it is also 0 for AV1), but
            // keeping it scopes the quirk to platforms where VT reports no VP9 decoder at all.
            const bool vp9BrokerQuirk =
                !c.av1 && !VTIsHardwareDecodeSupported(c.codec) &&
                pre.createStatus == kVTCouldNotFindVideoDecoderErr;
            if (vp9BrokerQuirk) {
                // macOS x86_64: VideoToolbox's decoder selection only consults dynamically
                // registered factories for codec types in the platform codec set.  vp09 has no
                // Apple decoder on Intel, so create returns -12906 before the registered
                // libphxvcnvt vp09 factory is called (Item #79 root cause).  Keep this visible
                // as INFO; AV1 remains a strict assertion because AV1 is in the platform set
                // and still reaches the plugin.
                printf("[INFO] %s %s: macOS x86_64 VT codec-set restriction "
                       "(create status=%d kVTCouldNotFindVideoDecoderErr, plugin factory calls=%u); "
                       "not asserting hardware preflight\n",
                       opts.syntheticVp9Av1 ? "synthetic decode" : "preflight", c.name,
                       static_cast<int>(pre.createStatus), pre.pluginCalls);
            } else if (!opts.syntheticVp9Av1) {
                // Preflight only: the create path runs decoderStartSession and the coherent arena
                // planner/context-create for the 1080p stream without submitting synthetic corrupt
                // payload bytes to VCN firmware.
                CHECK_TRUE(pre.created && pre.hardware, "preflight %s: VT session created hardware=%d",
                           c.name, pre.hardware ? 1 : 0);
                if (strict)
                    CHECK_TRUE(pre.pluginSelected, "preflight %s: libphxvcnvt decoder selected (%u calls)",
                               c.name, pre.pluginCalls);
            } else {
                CHECK_TRUE(pre.created && pre.hardware && pre.frames == 1 && pre.errorFrames == 0,
                           "synthetic decode %s: created=%d hw=%d frames=%u errors=%u pixfmt=0x%08x %zux%zu",
                           c.name, pre.created ? 1 : 0, pre.hardware ? 1 : 0, pre.frames,
                           pre.errorFrames, pre.pixFmt, pre.width, pre.height);
                if (strict)
                    CHECK_TRUE(pre.pluginSelected, "synthetic decode %s: libphxvcnvt decoder selected (%u calls)",
                               c.name, pre.pluginCalls);
            }
            hardwareDecodeSeen = hardwareDecodeSeen || (opts.syntheticVp9Av1 && pre.hardware);
            CFRelease(fmt);
        }
        printf("[INFO] live: synthetic VP9/AV1 preflight complete (add --synthetic-vp9av1 to submit synthetic sample bytes)\n");
    }

    // Optional real input file(s): MP4/MOV via AVAssetReader, IVF via synthetic format description.
    if (!opts.inputPath.empty()) {
        const bool isIvf = opts.inputPath.size() >= 4 &&
                           opts.inputPath.substr(opts.inputPath.size() - 4) == ".ivf";
        if (!isIvf) {
            const bool strict = plugin.loaded && !opts.allowSoftware;
            MovieDecodeResult dec = decodeMovie(opts.inputPath, strict, strict,
                                                opts.inputBitDepth, false, plugin);
            CHECK_TRUE(dec.ok, "input %s: VT decode %u frames errors=%u hw=%d reader=%u",
                       opts.inputPath.c_str(), dec.vt.frames, dec.vt.errorFrames,
                       dec.vt.hardware ? 1 : 0, dec.readerFrames);
        } else {
            FILE *f = fopen(opts.inputPath.c_str(), "rb");
            uint8_t hdr[32] = {};
            bool ok = f && fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && memcmp(hdr, "DKIF", 4) == 0;
            FourCharCode fourcc = ok ? ((static_cast<uint32_t>(hdr[8]) << 24) |
                                        (static_cast<uint32_t>(hdr[9]) << 16) |
                                        (static_cast<uint32_t>(hdr[10]) << 8) | hdr[11])
                                     : 0;
            uint32_t width = ok ? (hdr[12] | (hdr[13] << 8)) : 0;
            uint32_t height = ok ? (hdr[14] | (hdr[15] << 8)) : 0;
            if (opts.inputWidth > 0) width = static_cast<uint32_t>(opts.inputWidth);
            if (opts.inputHeight > 0) height = static_cast<uint32_t>(opts.inputHeight);
            std::vector<std::vector<uint8_t>> frames;
            while (ok) {
                uint8_t fh[12];
                if (fread(fh, 1, sizeof(fh), f) != sizeof(fh))
                    break;
                const uint32_t size = static_cast<uint32_t>(fh[0]) | (static_cast<uint32_t>(fh[1]) << 8) |
                                      (static_cast<uint32_t>(fh[2]) << 16) |
                                      (static_cast<uint32_t>(fh[3]) << 24);
                std::vector<uint8_t> payload(size);
                if (size == 0 || fread(payload.data(), 1, size, f) != size) {
                    ok = false;
                    break;
                }
                frames.push_back(std::move(payload));
            }
            if (f)
                fclose(f);
            CMFormatDescriptionRef fmt = nullptr;
            if (fourcc == 0x56503930u || fourcc == 0x56503039u)
                fmt = makeVp9Format(opts.inputBitDepth == 10 ? 2 : 0, opts.inputBitDepth, width, height);
            else if (fourcc == 0x41563031u)
                fmt = makeAv1Format(opts.inputBitDepth, width, height);
            if (!ok || !fmt || frames.empty()) {
                CHECK_TRUE(false, "input IVF %s: unsupported or malformed (fourcc=0x%08x %ux%u frames=%zu)",
                           opts.inputPath.c_str(), fourcc, width, height, frames.size());
            } else {
                const auto samples = makeRawSamples(fmt, frames);
                const uint32_t cvFormat = opts.inputBitDepth == 10
                                              ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                              : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
                const bool strict = plugin.loaded && !opts.allowSoftware;
                DecodeSessionResult dec = createAndDecodeFrames(
                    fmt, fourcc == 0x41563031u ? 0x61763031u : 0x76703039u, samples, cvFormat, strict,
                    opts.inputExpectMean >= 0.0, opts.inputBitDepth, strict, plugin);
                if (opts.expectVp9BrokerBlock) {
                    CHECK_TRUE(!dec.created &&
                                   dec.createStatus == kVTCouldNotFindVideoDecoderErr &&
                                   dec.pluginCalls == 0,
                               "input IVF %s: macOS x86_64 VT codec-set block reproduced "
                               "(status=%d kVTCouldNotFindVideoDecoderErr, plugin factory calls=%u, "
                               "vp09 decoder is registered but never selected)",
                               opts.inputPath.c_str(), static_cast<int>(dec.createStatus),
                               dec.pluginCalls);
                } else {
                    CHECK_TRUE(dec.created && dec.errorFrames == 0 && dec.frames > 0 && dec.hardware,
                               "input IVF %s: created=%d hw=%d frames=%u errors=%u detail=%s",
                               opts.inputPath.c_str(), dec.created ? 1 : 0, dec.hardware ? 1 : 0,
                               dec.frames, dec.errorFrames, dec.detail.c_str());
                }
                if (!opts.expectVp9BrokerBlock) {
                    printf("[INFO] input IVF %s: pixfmt=0x%08x %zux%zu luma mean=%.3f min=%d max=%d "
                           "hash=0x%016llx plugin_calls=%u\n",
                           opts.inputPath.c_str(), dec.pixFmt, dec.width, dec.height, dec.meanY,
                           dec.minY, dec.maxY, (unsigned long long)dec.firstHash, dec.pluginCalls);
                    if (opts.inputExpectFrames > 0) {
                        CHECK_TRUE(dec.frames == static_cast<uint32_t>(opts.inputExpectFrames),
                                   "input IVF %s: decoded %u frames (want %d)", opts.inputPath.c_str(),
                                   dec.frames, opts.inputExpectFrames);
                    }
                    if (opts.inputExpectMean >= 0.0) {
                        const double delta = fabs(dec.meanY - opts.inputExpectMean);
                        CHECK_TRUE(dec.minY >= 0 && dec.maxY > dec.minY &&
                                       delta <= opts.inputExpectTolerance,
                                   "input IVF %s: luma content matches expected pattern "
                                   "(mean=%.3f want %.3f +/-%.3f, min=%d max=%d)",
                                   opts.inputPath.c_str(), dec.meanY, opts.inputExpectMean,
                                   opts.inputExpectTolerance, dec.minY, dec.maxY);
                    }
                }
                for (CMSampleBufferRef sb : samples)
                    CFRelease(sb);
                CFRelease(fmt);
                hardwareDecodeSeen = hardwareDecodeSeen || dec.hardware;
            }
        }
    }

    // Fallback behavior: an HEVC Range-Extension (profile_idc 4) format is outside the VCN plug-in's
    // Main/Main10 profile set; VideoToolbox must be able to decline it cleanly with no VCN context.
    if (plugin.loaded && !opts.allowSoftware && !opts.skipVp9Av1) {
        const std::vector<uint8_t> vps = makeHevcVps(4);
        const std::vector<uint8_t> sps = makeHevcSps(1920, 1080, 4);
        const std::vector<uint8_t> pps = makeHevcPps();
        CMFormatDescriptionRef fmt = makeHevcFormat(vps, sps, pps);
        const uint32_t decBefore = plugin.decCalls(kCMVideoCodecType_HEVC);
        bool fallbackClean = false;
        if (fmt) {
            DecodeRecorder rec;
            NSDictionary *spec = @{
                (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
            };
            VTDecompressionOutputCallbackRecord cb = {decodeCallback, &rec};
            VTDecompressionSessionRef session = nullptr;
            const OSStatus st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt,
                                                             (__bridge CFDictionaryRef)spec,
                                                             nullptr, &cb, &session);
            fallbackClean = true;
            const bool hadSession = (session != nullptr);
            if (session) {
                VTDecompressionSessionInvalidate(session);
                CFRelease(session);
            }
            const char *why = plugin.lastDeclineReason ? plugin.lastDeclineReason() : nullptr;
            printf("[INFO] fallback probe: HEVC profile_idc 4 create status=%d session=%s plugin_calls=%u decline=%s\n",
                   static_cast<int>(st), hadSession ? "present(software)" : "none",
                   plugin.decCalls(kCMVideoCodecType_HEVC) - decBefore,
                   why ? why : "(none)");
            CFRelease(fmt);
        }
        Counter errAfter = readCounter("debug.phx_vcn_errors");
        CHECK_TRUE(fallbackClean && errAfter.ok && errAfter.value == before.errors.value,
                   "fallback: unsupported HEVC RE profile declined cleanly, VCN errors unchanged");
    }

    // Counter verification. Decodes/encodes update on the PM tick; poll briefly.
    if (!opts.skipEncode && encodedAny && plugin.loaded && !opts.allowSoftware) {
        (void)waitForCounterAbove("debug.phx_vcn_encodes", before.encodes.value, 4000);
    }
    if (hardwareDecodeSeen && plugin.loaded && !opts.allowSoftware) {
        (void)waitForCounterAbove("debug.phx_vcn_decodes", before.decodes.value, 4000);
    }
    const LiveCounters after = readLiveCounters();
    printf("[INFO] live counters: decodes %lld->%lld encodes %lld->%lld errors %lld->%lld resets %lld->%lld\n",
           (long long)before.decodes.value, (long long)after.decodes.value,
           (long long)before.encodes.value, (long long)after.encodes.value,
           (long long)before.errors.value, (long long)after.errors.value,
           (long long)before.resets.value, (long long)after.resets.value);
    if (plugin.loaded && !opts.allowSoftware) {
        if (!opts.skipEncode && encodedAny) {
            CHECK_TRUE(after.encodes.ok && after.encodes.value > before.encodes.value,
                       "debug.phx_vcn_encodes increased (%lld -> %lld)",
                       (long long)before.encodes.value, (long long)after.encodes.value);
        }
        if (hardwareDecodeSeen) {
            CHECK_TRUE(after.decodes.ok && after.decodes.value > before.decodes.value,
                       "debug.phx_vcn_decodes increased (%lld -> %lld)",
                       (long long)before.decodes.value, (long long)after.decodes.value);
        }
        CHECK_TRUE(after.errors.ok && after.errors.value == before.errors.value,
                   "debug.phx_vcn_errors unchanged (%lld -> %lld)",
                   (long long)before.errors.value, (long long)after.errors.value);
        CHECK_TRUE(after.resets.ok && after.resets.value == before.resets.value,
                   "debug.phx_vcn_resets unchanged (%lld -> %lld)",
                   (long long)before.resets.value, (long long)after.resets.value);
    }
    (void)hardwareEncodeSeen;

    printf("vcn_media_probe: live %s (%d failures)\n", gFailures ? "FAILED" : "OK", gFailures);
    return gFailures ? 1 : 0;
}

void printUsage(const char *argv0) {
    printf(
        "Usage: %s [--dry-run] [--live] [options]\n"
        "  --dry-run                 Offline CPU self-test (default; no VT session / GPU / IOKit)\n"
        "  --live                    Real hardware run (encodes/decodes clips through VideoToolbox)\n"
        "  --plugin <path|none>      libphxvcnvt.dylib path (default %s)\n"
        "  --no-plugin               Do not load the VCN VT plug-in (software fallback check)\n"
        "  --allow-software          Do not fail when hardware/plugin is not selected\n"
        "  --expect-pool-mib <n>     Require live arena pool == n MiB high-UMA\n"
        "  --synthetic-vp9av1        Submit synthetic VP9/AV1 samples too (default: preflight only)\n"
        "  --skip-encode / --skip-decode / --skip-vp9-av1\n"
        "  --width <w> --height <h> --frames <n>   Generated clip geometry (default 1920x1080, 3)\n"
        "  --input <file>            Decode supplied .mp4/.mov/.ivf instead of generated clips\n"
        "  --input-bit-depth <8|10>  Bit depth for .ivf input (default 8)\n"
        "  --input-expect-frames <n> Require this decoded frame count for .ivf input\n"
        "  --input-expect-mean <y>   Require decoded luma mean within tolerance of y\n"
        "  --input-expect-tolerance <t>  Luma-mean tolerance (default 3.0)\n"
        "  --expect-vp9-broker-block  For a vp09 .ivf input, require the documented macOS x86_64\n"
        "                             VT codec-set block (-12906, zero plugin factory calls)\n"
        "  --keep-clips <dir>        Keep generated .mov clips in dir\n"
        "  --emit-fixtures <dir>     Dry-run: write deterministic synthetic bitstreams/IVFs\n",
        argv0, "/Library/GPUBundles/nvmtl/libphxvcnvt.dylib");
}

}  // namespace

int main(int argc, char **argv) {
    Options opts;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        auto nextValue = [&](const char *name) -> const char * {
            if (i + 1 >= argc) {
                fprintf(stderr, "%s requires a value\n", name);
                exit(2);
            }
            return argv[++i];
        };
        if (strcmp(arg, "--dry-run") == 0) {
            opts.live = false;
        } else if (strcmp(arg, "--live") == 0) {
            opts.live = true;
        } else if (strcmp(arg, "--no-plugin") == 0) {
            opts.noPlugin = true;
        } else if (strcmp(arg, "--allow-software") == 0) {
            opts.allowSoftware = true;
        } else if (strcmp(arg, "--synthetic-vp9av1") == 0) {
            opts.syntheticVp9Av1 = true;
        } else if (strcmp(arg, "--skip-encode") == 0) {
            opts.skipEncode = true;
        } else if (strcmp(arg, "--skip-decode") == 0) {
            opts.skipDecode = true;
        } else if (strcmp(arg, "--skip-vp9-av1") == 0) {
            opts.skipVp9Av1 = true;
        } else if (strcmp(arg, "--plugin") == 0) {
            opts.pluginPath = nextValue(arg);
        } else if (strcmp(arg, "--expect-pool-mib") == 0) {
            opts.expectPoolMiB = atoi(nextValue(arg));
        } else if (strcmp(arg, "--width") == 0) {
            opts.width = atoi(nextValue(arg));
        } else if (strcmp(arg, "--height") == 0) {
            opts.height = atoi(nextValue(arg));
        } else if (strcmp(arg, "--frames") == 0) {
            opts.frames = atoi(nextValue(arg));
        } else if (strcmp(arg, "--input") == 0) {
            opts.inputPath = nextValue(arg);
        } else if (strcmp(arg, "--input-bit-depth") == 0) {
            opts.inputBitDepth = atoi(nextValue(arg));
        } else if (strcmp(arg, "--input-width") == 0) {
            opts.inputWidth = atoi(nextValue(arg));
        } else if (strcmp(arg, "--input-height") == 0) {
            opts.inputHeight = atoi(nextValue(arg));
        } else if (strcmp(arg, "--input-expect-frames") == 0) {
            opts.inputExpectFrames = atoi(nextValue(arg));
        } else if (strcmp(arg, "--input-expect-mean") == 0) {
            opts.inputExpectMean = atof(nextValue(arg));
        } else if (strcmp(arg, "--input-expect-tolerance") == 0) {
            opts.inputExpectTolerance = atof(nextValue(arg));
        } else if (strcmp(arg, "--expect-vp9-broker-block") == 0) {
            opts.expectVp9BrokerBlock = true;
        } else if (strcmp(arg, "--keep-clips") == 0) {
            opts.keepClips = true;
            opts.clipDir = nextValue(arg);
        } else if (strcmp(arg, "--emit-fixtures") == 0) {
            opts.emitFixtures = true;
            opts.fixtureDir = nextValue(arg);
        } else if (strcmp(arg, "--verbose") == 0) {
            gVerbose = true;
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            printUsage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument: %s\n", arg);
            printUsage(argv[0]);
            return 2;
        }
    }
    if (opts.frames <= 0 || opts.width <= 0 || opts.height <= 0) {
        fprintf(stderr, "invalid geometry/frames\n");
        return 2;
    }
    if (!opts.live)
        return runDryRun(opts);
    @autoreleasepool {
        return runLive(opts);
    }
}
