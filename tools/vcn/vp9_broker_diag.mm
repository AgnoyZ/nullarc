// SPDX-License-Identifier: MIT
//
// vp9_broker_diag — isolated VideoToolbox VP9 (-12906) broker diagnostic.
//
// Reproduces Item #79 Part B without modifying any system file.  It:
//   1. resolves the private VideoToolbox entry points with dlsym,
//   2. loads the live libphxvcnvt.dylib read-only and registers its decoders,
//   3. dumps the vp09 / av01 entries VTCopyVideoDecoderList reports,
//   4. creates VTDecompressionSession objects for synthetic vp09 and av01 format
//      descriptions under nil / EnableHW / RequireHW specifications and records
//      the OSStatus plus the plugin factory-call delta,
//   5. optionally repeats the test with a real file's CMFormatDescription
//      (AVFoundation/AVAssetReader-owned, e.g. a vp09 .mp4),
//   6. registers throwing stub factories for vp09 and av01 as a positive control:
//      av01 invokes the stub, vp09 never does.
//
// Expected result on macOS x86_64 (Tahoe 26.x):
//   vp09 is registered and listed, yet VTDecompressionSessionCreate returns
//   kVTCouldNotFindVideoDecoderErr (-12906) and calls no factory, while av01
//   reaches its factory.  VideoToolbox's decoder selection only consults
//   dynamically registered factories for codec types in the platform codec set;
//   vp09 is absent from that set on Intel.
//
// Build/run: tools/vcn/vp9_broker_diag.sh [--input /path/to/vp09.mp4]
//
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include <vector>

namespace {

constexpr uint32_t kCodecVp9 = 0x76703039u;  // 'vp09'
constexpr uint32_t kCodecAv1 = 0x61763031u;  // 'av01'
constexpr int32_t kCouldNotFindDecoder = -12906;  // kVTCouldNotFindVideoDecoderErr

typedef int32_t (*RegisterFn)(uint32_t, CFDictionaryRef, void *);
typedef OSStatus (*DecoderListFn)(CFAllocatorRef, CFArrayRef *);
typedef int32_t (*PluginRegisterFn)(int);

int gStubCallsVp9 = 0;
int gStubCallsAv1 = 0;

int32_t stubFactory(uint32_t codec, CFAllocatorRef allocator, void **out) {
    (void)allocator;
    (void)out;
    if (codec == kCodecVp9)
        gStubCallsVp9++;
    else if (codec == kCodecAv1)
        gStubCallsAv1++;
    fprintf(stderr, "  [stub factory] %.4s vp09_calls=%d av01_calls=%d\n", (const char *)&codec,
            gStubCallsVp9, gStubCallsAv1);
    return kCouldNotFindDecoder;
}

const char *specName(int i) {
    static const char *names[] = {"nil", "EnableHW", "RequireHW"};
    return i >= 0 && i < 3 ? names[i] : "?";
}

NSDictionary *specFor(int i) {
    NSString *enable =
        (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder;
    NSString *require =
        (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder;
    if (i == 1) return @{enable : @YES};
    if (i == 2) return @{require : @YES};
    return nil;
}

struct CreateResult {
    int status = 0;
    bool session = false;
    int hardware = -1;
    uint32_t factoryDelta = 0;
};

CreateResult tryCreate(CMFormatDescriptionRef fmt, int specIndex, uint32_t codec,
                       uint32_t (*pluginCalls)(uint32_t)) {
    CreateResult r{};
    const uint32_t before = pluginCalls ? pluginCalls(codec) : 0;
    VTDecompressionSessionRef session = nullptr;
    VTDecompressionOutputCallbackRecord cb = {nullptr, nullptr};
    // Ask for a concrete NV12 destination, like a real client.  Without destination
    // attributes VideoToolbox can prefer its own software decoder for av01 and never call
    // a registered factory, which would hide the call-count evidence.
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey :
            @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    };
    r.status = static_cast<int>(VTDecompressionSessionCreate(
        kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)specFor(specIndex),
        (__bridge CFDictionaryRef)attrs, &cb, &session));
    r.session = session != nullptr;
    if (session) {
        CFBooleanRef hw = nullptr;
        if (VTSessionCopyProperty(session,
                                  kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                  kCFAllocatorDefault, &hw) == noErr &&
            hw) {
            r.hardware = CFBooleanGetValue(hw) ? 1 : 0;
            CFRelease(hw);
        }
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    if (pluginCalls) r.factoryDelta = pluginCalls(codec) - before;
    return r;
}

void printCreate(const char *tag, int spec, const CreateResult &r) {
    const char *statusName = r.status == 0
                                 ? "ok"
                                 : (r.status == kCouldNotFindDecoder ? "kVTCouldNotFindVideoDecoderErr"
                                                                     : "other");
    printf("  %-23s spec=%-9s status=%d (%s) session=%d hw=%d plugin_calls=%u\n", tag,
           specName(spec), r.status, statusName, r.session ? 1 : 0, r.hardware, r.factoryDelta);
}

CMFormatDescriptionRef makeSyntheticFormat(uint32_t codec) {
    // AV1CodecConfigurationRecord: marker/version 0x81, Main profile, 8-bit 4:2:0, reserved byte 3 = 0.
    const std::vector<uint8_t> av1C = {0x81, 0x08, 0x0c, 0x00};
    // vpcC VPCodecConfigurationBox: FullBox header, profile 0, level 40, 8-bit 4:2:0,
    // BT.709 colour, no initialization data.
    const std::vector<uint8_t> vpcC = {1, 0, 0, 0, 0, 40, 0x82, 1, 1, 1, 0, 0};
    const std::vector<uint8_t> &atom = codec == kCodecAv1 ? av1C : vpcC;
    CFStringRef key = codec == kCodecAv1 ? CFSTR("av1C") : CFSTR("vpcC");
    CFDataRef data = CFDataCreate(nullptr, atom.data(), (CFIndex)atom.size());
    CFMutableDictionaryRef atoms = CFDictionaryCreateMutable(
        nullptr, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(atoms, key, data);
    CFMutableDictionaryRef ext = CFDictionaryCreateMutable(
        nullptr, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
    CMVideoFormatDescriptionRef fmt = nullptr;
    const OSStatus st =
        CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, 1920, 1080, ext, &fmt);
    CFRelease(ext);
    CFRelease(atoms);
    CFRelease(data);
    if (st != noErr) return nullptr;
    return fmt;
}

int countListCodec(DecoderListFn listFn, uint32_t codec) {
    if (!listFn) return -1;
    CFArrayRef list = nullptr;
    if (listFn(kCFAllocatorDefault, &list) != noErr || !list) return -1;
    int count = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(list); i++) {
        CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
        if (!entry || CFGetTypeID(entry) != CFDictionaryGetTypeID()) continue;
        CFTypeRef value = CFDictionaryGetValue(entry, CFSTR("CodecType"));
        int entryCodec = 0;
        if (value && CFGetTypeID(value) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &entryCodec);
        if (static_cast<uint32_t>(entryCodec) == codec) count++;
    }
    CFRelease(list);
    return count;
}

void dumpListEntry(DecoderListFn listFn, uint32_t codec) {
    if (!listFn) return;
    CFArrayRef list = nullptr;
    if (listFn(kCFAllocatorDefault, &list) != noErr || !list) return;
    for (CFIndex i = 0; i < CFArrayGetCount(list); i++) {
        CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
        if (!entry || CFGetTypeID(entry) != CFDictionaryGetTypeID()) continue;
        CFTypeRef value = CFDictionaryGetValue(entry, CFSTR("CodecType"));
        int entryCodec = 0;
        if (value && CFGetTypeID(value) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &entryCodec);
        if (static_cast<uint32_t>(entryCodec) != codec) continue;
        CFTypeRef id = CFDictionaryGetValue(entry, CFSTR("DecoderID"));
        CFTypeRef hw = CFDictionaryGetValue(entry, CFSTR("IsHardwareAccelerated"));
        char idBuffer[256] = {0};
        if (id && CFGetTypeID(id) == CFStringGetTypeID())
            CFStringGetCString((CFStringRef)id, idBuffer, sizeof idBuffer, kCFStringEncodingUTF8);
        printf("  listed %.4s id=%s hw=%d\n", (const char *)&codec, idBuffer[0] ? idBuffer : "?",
               hw == kCFBooleanTrue ? 1 : 0);
    }
    CFRelease(list);
}

} // namespace

int main(int argc, char **argv) {
    const char *inputPath = nullptr;
    bool listOnly = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            inputPath = argv[++i];
        } else if (strcmp(argv[i], "--list-only") == 0) {
            listOnly = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("usage: vp9_broker_diag [--input /path/to/clip.mp4] [--list-only]\n");
            return 0;
        } else {
            fprintf(stderr, "vp9_broker_diag: unknown argument %s\n", argv[i]);
            return 2;
        }
    }

    printf("vp9_broker_diag: macOS x86_64 VideoToolbox VP9 selection diagnostic\n");
    RegisterFn reg = (RegisterFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
    DecoderListFn listFn = (DecoderListFn)dlsym(RTLD_DEFAULT, "VTCopyVideoDecoderList");
    typedef int (*IsHardwareFn)(uint32_t);
    IsHardwareFn isHardware = (IsHardwareFn)dlsym(RTLD_DEFAULT, "VTIsHardwareDecodeSupported");
    printf("spi: register=%s decoder_list=%s is_hardware=%s\n", reg ? "yes" : "no",
           listFn ? "yes" : "no", isHardware ? "yes" : "no");
    if (isHardware)
        printf("VTIsHardwareDecodeSupported: vp09=%d av01=%d\n", isHardware(kCodecVp9),
               isHardware(kCodecAv1));
    // Important: VTCopyVideoDecoderList is only sampled in --list-only before the probe's
    // session-creation tests.  Calling it before VTDecompressionSessionCreate in the same
    // process makes VT reuse a cached selection that skips the plugin factory, which would
    // hide the very call-count evidence the probe measures.
    const int beforeVp9 = listOnly ? countListCodec(listFn, kCodecVp9) : -1;
    const int beforeAv1 = listOnly ? countListCodec(listFn, kCodecAv1) : -1;

    void *plugin = dlopen("/Library/GPUBundles/nvmtl/libphxvcnvt.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!plugin) {
        fprintf(stderr, "vp9_broker_diag: plugin dlopen failed: %s\n", dlerror());
        return 2;
    }
    int (*isRegistered)(void) = (int (*)(void))dlsym(plugin, "PhxVcnVtIsRegistered");
    uint32_t (*factoryCalls)(uint32_t) =
        (uint32_t(*)(uint32_t))dlsym(plugin, "PhxVcnVtFactoryCalls");
    PluginRegisterFn pluginRegister = (PluginRegisterFn)dlsym(plugin, "NMXVT_Register");
    if (!pluginRegister || !factoryCalls) {
        fprintf(stderr, "vp9_broker_diag: plugin registration symbols missing\n");
        return 2;
    }
    const int wasRegistered = isRegistered ? isRegistered() : 0;
    const int registerRc = wasRegistered ? 0 : pluginRegister(1500);
    int (*encoderRegister)(int) = (int (*)(int))dlsym(plugin, "NVEncVT_Register");
    const int encoderRc = encoderRegister ? encoderRegister(1500) : -1;
    printf("plugin: registered_before=%d register_rc=%d registered_now=%d encoder_rc=%d\n",
           wasRegistered, registerRc, isRegistered ? isRegistered() : -1, encoderRc);

    if (listOnly) {
        const int afterVp9 = countListCodec(listFn, kCodecVp9);
        const int afterAv1 = countListCodec(listFn, kCodecAv1);
        printf("decoder list: before vp09=%d av01=%d, after registration vp09=%d av01=%d\n",
               beforeVp9, beforeAv1, afterVp9, afterAv1);
        dumpListEntry(listFn, kCodecVp9);
        dumpListEntry(listFn, kCodecAv1);
        printf("{\"diag\":\"vp9_broker_list\",\"vp09_before\":%d,\"av01_before\":%d,"
               "\"vp09_after\":%d,\"av01_after\":%d}\n",
               beforeVp9, beforeAv1, afterVp9, afterAv1);
        return (afterVp9 > 0 && afterAv1 > 0) ? 0 : 1;
    }

    int vp9Listed = 0;
    int av1Listed = 0;

    CMFormatDescriptionRef vp9 = makeSyntheticFormat(kCodecVp9);
    CMFormatDescriptionRef av1 = makeSyntheticFormat(kCodecAv1);
    if (!vp9 || !av1) {
        fprintf(stderr, "vp9_broker_diag: synthetic format description creation failed\n");
        return 2;
    }

    printf("\n[synthetic format descriptions]\n");
    CreateResult vp9Results[3], av1Results[3];
    // Hardware-required first: that is the path the plugin advertises.  Later creates may reuse
    // VideoToolbox's cached selection, so each result stays in its specification slot.
    const int order[3] = {2, 1, 0};
    for (int n = 0; n < 3; n++) {
        const int i = order[n];
        vp9Results[i] = tryCreate(vp9, i, kCodecVp9, factoryCalls);
        printCreate("vp09 synthetic", i, vp9Results[i]);
    }
    for (int n = 0; n < 3; n++) {
        const int i = order[n];
        av1Results[i] = tryCreate(av1, i, kCodecAv1, factoryCalls);
        printCreate("av01 synthetic", i, av1Results[i]);
    }
    CFRelease(vp9);
    CFRelease(av1);

    int realVp9Status = 0;
    if (inputPath) {
        printf("\n[real file format description: %s]\n", inputPath);
        AVURLAsset *asset = [AVURLAsset
            URLAssetWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:inputPath]]
                      options:nil];
        AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
        NSArray *descriptions = track.formatDescriptions;
        if (descriptions.count == 0) {
            fprintf(stderr, "vp9_broker_diag: no video format description in %s\n", inputPath);
        } else {
            CMFormatDescriptionRef real = (__bridge CMFormatDescriptionRef)descriptions.firstObject;
            FourCharCode codec = CMFormatDescriptionGetMediaSubType(real);
            printf("  real subtype=%.4s (0x%08x)\n", (const char *)&codec, codec);
            CreateResult r = tryCreate(real, 1, codec, factoryCalls);
            printCreate("real file", 1, r);
            if (codec == kCodecVp9) realVp9Status = r.status;
        }
    }

    // Positive control: two identical throwing stubs.  av01 is in the platform codec set and is
    // invoked; vp09 is not and is never invoked.
    printf("\n[stub factory control]\n");
    if (reg) {
        NSDictionary *info = @{
            @"CMClassImplementationID" : @"org.nullarc.item79.stub",
            @"VTRating" : @2000,
            @"VTIsHardwareAccelerated" : @YES,
        };
        const int32_t rcVp9 = reg(kCodecVp9, (__bridge CFDictionaryRef)info, (void *)&stubFactory);
        const int32_t rcAv1 = reg(kCodecAv1, (__bridge CFDictionaryRef)info, (void *)&stubFactory);
        printf("  stub register: vp09_rc=%d av01_rc=%d\n", rcVp9, rcAv1);
        CMFormatDescriptionRef vp9b = makeSyntheticFormat(kCodecVp9);
        CMFormatDescriptionRef av1b = makeSyntheticFormat(kCodecAv1);
        CreateResult vp9Stub = vp9b ? tryCreate(vp9b, 0, kCodecVp9, factoryCalls)
                                    : CreateResult{kCouldNotFindDecoder, false, -1, 0};
        CreateResult av1Stub = av1b ? tryCreate(av1b, 0, kCodecAv1, factoryCalls)
                                    : CreateResult{kCouldNotFindDecoder, false, -1, 0};
        printCreate("vp09 with stub", 0, vp9Stub);
        printCreate("av01 with stub", 0, av1Stub);
        if (vp9b) CFRelease(vp9b);
        if (av1b) CFRelease(av1b);
    }

    vp9Listed = countListCodec(listFn, kCodecVp9);
    av1Listed = countListCodec(listFn, kCodecAv1);
    printf("\n[decoder list after probing]\n");
    printf("decoder list: entries vp09=%d av01=%d\n", vp9Listed, av1Listed);
    dumpListEntry(listFn, kCodecVp9);
    dumpListEntry(listFn, kCodecAv1);

    const int blockReproduced = vp9Listed > 0 && vp9Results[0].status == kCouldNotFindDecoder &&
                                vp9Results[0].factoryDelta == 0 && gStubCallsVp9 == 0 &&
                                gStubCallsAv1 > 0 && (inputPath == nullptr || realVp9Status == kCouldNotFindDecoder);
    printf("\n{\"diag\":\"vp9_broker\",\"vp09_listed\":%d,\"av01_listed\":%d,"
           "\"vp09_create_status\":%d,\"vp09_plugin_factory_calls\":%u,"
           "\"av01_plugin_factory_calls\":%u,"
           "\"vp09_stub_factory_calls\":%d,\"av01_stub_factory_calls\":%d,"
           "\"real_vp09_create_status\":%d,\"block_reproduced\":%s}\n",
           vp9Listed, av1Listed, vp9Results[0].status, vp9Results[0].factoryDelta,
           av1Results[2].factoryDelta, gStubCallsVp9, gStubCallsAv1, realVp9Status,
           blockReproduced ? "true" : "false");
    printf("RESULT: %s\n", blockReproduced ? "BLOCK REPRODUCED" : "UNEXPECTED");
    return blockReproduced ? 0 : 1;
}