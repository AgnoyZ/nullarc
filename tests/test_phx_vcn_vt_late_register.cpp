// SPDX-License-Identifier: MIT
// Copyright (c) 2026 NullArc Contributors
//
// Regression for late encoder registration from inside VTCompressionSessionCreate.
//
// UURemoteServer loads NVMTLDriver through a first VideoToolbox call; its one-shot
// NMXVT_Register runs with VTCompressionSessionCreate on the stack. The former
// insideCompressionSessionCreate() guard returned -12908 without registering, so
// that process never gained the VCN encoders for later compression sessions.
//
// This test calls the public NVEncVT_Register entry from a synthetic frame whose
// symbol contains "VTCompressionSessionCreate" (tests/late_register_hook.cpp).
// It must return 0 and publish both encoder IDs to VideoToolbox without a forced
// direct factory call or mock transport. Before the fix this failed with -12908
// and PhxVcnVtIsEncoderRegistered() == 0.

#include <CoreFoundation/CoreFoundation.h>
#include <VideoToolbox/VideoToolbox.h>

#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    assert(argc >= 3);
    // Hermetic offline run: no live NVMTLDriver registration or ambient late opt-in.
    setenv("NVMTL_VCNVT", "0", 1);
    unsetenv("NVMTL_VCN_VT");
    unsetenv("NMXVT");
    unsetenv("PHXVCNVT_REAL");
    unsetenv("PHXVCNVT_LATE");

    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    assert(lib != nullptr);
    void *hook = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    assert(hook != nullptr);

    using RegFn = int (*)(int);
    using IntFn = int (*)(void);
    using CallsFn = uint32_t (*)(uint32_t);
    using HookFn = int (*)(RegFn);
    auto reg = reinterpret_cast<RegFn>(dlsym(lib, "NVEncVT_Register"));
    auto isRegistered = reinterpret_cast<IntFn>(dlsym(lib, "PhxVcnVtIsEncoderRegistered"));
    auto factoryCalls = reinterpret_cast<CallsFn>(dlsym(lib, "PhxVcnVtEncoderFactoryCalls"));
    auto liveObjects = reinterpret_cast<IntFn>(dlsym(lib, "PhxVcnVtLiveEncoderObjects"));
    auto lateHook =
        reinterpret_cast<HookFn>(dlsym(hook, "VTCompressionSessionCreate_SyntheticLateHook"));
    assert(reg && isRegistered && factoryCalls && liveObjects && lateHook);

    assert(isRegistered() == 0);
    const int rc = lateHook(reg);
    printf("late_register_rc=%d is_registered=%d\n", rc, isRegistered());
    assert(rc == 0);
    assert(isRegistered() == 1);

    // Verify VideoToolbox actually accepted both IDs, without invoking their factories.
    CFArrayRef list = nullptr;
    assert(VTCopyVideoEncoderList(nullptr, &list) == noErr && list != nullptr);
    bool sawAvc = false;
    bool sawHevc = false;
    for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
        CFDictionaryRef d = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, i));
        if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID())
            continue;
        CFStringRef eid =
            static_cast<CFStringRef>(CFDictionaryGetValue(d, kVTVideoEncoderList_EncoderID));
        if (!eid || CFGetTypeID(eid) != CFStringGetTypeID())
            continue;
        char id[256] = {0};
        if (!CFStringGetCString(eid, id, sizeof(id), kCFStringEncodingUTF8))
            continue;
        if (strcmp(id, "org.nullarc.phxvcnvt.encoder.avc") == 0)
            sawAvc = true;
        if (strcmp(id, "org.nullarc.phxvcnvt.encoder.hevc") == 0)
            sawHevc = true;
    }
    CFRelease(list);
    assert(sawAvc && sawHevc);

    // No compression session/factory/transport was created by registration.
    assert(factoryCalls(kCMVideoCodecType_H264) == 0);
    assert(factoryCalls(kCMVideoCodecType_HEVC) == 0);
    assert(liveObjects() == 0);
    printf("test_phx_vcn_vt_late_register: OK (in-create NVEncVT_Register rc=0, "
           "registered=1, avc+hevc listed, 0 factory/object calls)\n");
    return 0;
}
