#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Exercise strict device queries through the CPU-only Item 327 ObjC harness."""

import pathlib
import tempfile

import test_item327_objc_integration as integration


HARNESS = r'''
#define main item327_main
#include "test_item327_objc_strict_render.m"
#undef main

static void check_private_capability(id device, const char *name)
{
    SEL selector = sel_registerName(name);
    CHECK([device respondsToSelector:selector]);
    if ([device respondsToSelector:selector])
        CHECK(!((BOOL (*)(id, SEL))objc_msgSend)(device, selector));
}

static void check_device_capabilities(id<MTLDevice> device)
{
    CHECK(device != nil);
    if (!device) return;
    const int loads = atomic_load(&g_dlopen_calls);

    CHECK(!device.supportsBCTextureCompression);
    CHECK(!device.supports32BitFloatFiltering);
    CHECK(!device.supports32BitMSAA);
    CHECK([device supportsVertexAmplificationCount:1]);
    const NSUInteger unsupportedViews[] = {0, 2, 3, NSUIntegerMax};
    for (size_t i = 0; i < sizeof(unsupportedViews) / sizeof(unsupportedViews[0]); ++i)
        CHECK(![device supportsVertexAmplificationCount:unsupportedViews[i]]);

    const MTLGPUFamily desktopFamilies[] = {
        MTLGPUFamilyMac1, MTLGPUFamilyMac2, MTLGPUFamilyCommon1,
        MTLGPUFamilyCommon2, MTLGPUFamilyCommon3, MTLGPUFamilyMetal3,
    };
    for (size_t i = 0; i < sizeof(desktopFamilies) / sizeof(desktopFamilies[0]); ++i)
        CHECK([device supportsFamily:desktopFamilies[i]]);
    CHECK(![device supportsFamily:MTLGPUFamilyApple5]);
    CHECK(![device supportsFamily:(MTLGPUFamily)5002]); // Metal 4
    CHECK(![device supportsFamily:(MTLGPUFamily)NSIntegerMax]);
    for (MTLFeatureSet feature = MTLFeatureSet_macOS_GPUFamily1_v1;
         feature <= MTLFeatureSet_macOS_GPUFamily2_v1; ++feature)
        CHECK_EQ([device supportsFeatureSet:feature], feature != MTLFeatureSet_macOS_ReadWriteTextureTier2);
    CHECK(![device supportsFeatureSet:(MTLFeatureSet)0]); // iOS GPU Family 1 v1
    CHECK(![device supportsFeatureSet:(MTLFeatureSet)10006]);

    CHECK_EQ(device.argumentBuffersSupport, MTLArgumentBuffersTier1);
    CHECK_EQ(device.readWriteTextureSupport, MTLReadWriteTextureTierNone);
    check_private_capability(device, "supports32bpcMSAATextures");
    check_private_capability(device, "supportsTexture2DMultisampleArray");
    check_private_capability(device, "supportsArgumentBuffersTier2");
    CHECK_EQ(device.counterSets.count, 0u);
    CHECK(![device supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary]);
    CHECK(![device supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary]);
    CHECK(![device supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary]);

    const NSUInteger sampleCounts[] = {0, 1, 2, 3, 4, 8, 16, UINT64_C(0x100000001), NSUIntegerMax};
    SEL privateSampleCount = sel_registerName("supportsSampleCount:");
    CHECK([device respondsToSelector:privateSampleCount]);
    for (size_t i = 0; i < sizeof(sampleCounts) / sizeof(sampleCounts[0]); ++i) {
        const NSUInteger count = sampleCounts[i];
        CHECK_EQ([device supportsTextureSampleCount:count], count == 1u);
        CHECK_EQ(((BOOL (*)(id, SEL, NSUInteger))objc_msgSend)(device, privateSampleCount, count), count == 1u);
    }
    CHECK(!device.areProgrammableSamplePositionsSupported);
    MTLSamplePosition positions[] = {{-1.0f, -1.0f}, {-2.0f, -2.0f}};
    [device getDefaultSamplePositions:positions count:2];
    CHECK(positions[0].x == -1.0f && positions[0].y == -1.0f);
    [device getDefaultSamplePositions:NULL count:1];
    [device getDefaultSamplePositions:positions count:1];
    CHECK(positions[0].x == 0.5f && positions[0].y == 0.5f);
    CHECK(positions[1].x == -2.0f && positions[1].y == -2.0f);

    MTLArchitecture *architecture = device.architecture;
    CHECK([architecture.name isEqualToString:@"gfx1103"]);
    CHECK(device.architecture == architecture);
    const NSUInteger layers = ((NSUInteger (*)(id, SEL))objc_msgSend)(device, sel_registerName("maxTextureLayers"));
    CHECK_EQ(layers, 2048u);
    MTLTextureDescriptor *texture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
        MTLPixelFormatR32Float width:1 height:1 mipmapped:NO];
    texture.textureType = MTLTextureType2DArray;
    texture.storageMode = MTLStorageModePrivate;
    texture.usage = MTLTextureUsageShaderRead;
    texture.arrayLength = layers;
    CHECK_EQ([device heapTextureSizeAndAlignWithDescriptor:texture].size, 2048u * 256u);
    texture.arrayLength++;
    CHECK_EQ([device heapTextureSizeAndAlignWithDescriptor:texture].size, 0u);

    const MTLSize threads = device.maxThreadsPerThreadgroup;
    CHECK(threads.width == 1024u && threads.height == 1024u && threads.depth == 1024u);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    CHECK(queue && queue.device == device);
    CHECK_EQ(atomic_load(&g_dlopen_calls), loads);
    check_no_forbidden_runtime("Track G9 strict device capabilities");

    const char *logPath = getenv("NVMTL_LOG_PATH");
    NSString *log = logPath ? [NSString stringWithContentsOfFile:@(logPath)
        encoding:NSUTF8StringEncoding error:NULL] : nil;
    CHECK(log != nil);
    CHECK(![log containsString:@"the RADV capability snapshot is unavailable"]);
    if (!g_failures)
        puts("EVIDENCE_OBJC_RENDER track_g9=PASS architecture=gfx1103 sample_counts=1 snapshot_warnings=0");
}

int main(int argc, char **argv)
{
    const int baseline = item327_main(argc, argv);
    if (baseline != 0) return baseline;
    @autoreleasepool {
        check_device_capabilities((id<MTLDevice>)gNVMTLMainDevice);
    }
    return g_failures ? 1 : 0;
}
'''


def main() -> int:
    if integration.vulkan_headers_dir() is None:
        integration.fail("Track G9 needs the Vulkan headers used to build the shared driver")
        return 1
    with tempfile.TemporaryDirectory(prefix="track-g9-") as directory:
        integration.TEST_M = pathlib.Path(directory) / "track_g9.m"
        integration.TEST_M.write_text(HARNESS, encoding="utf-8")
        return integration.main()


if __name__ == "__main__":
    raise SystemExit(main())
