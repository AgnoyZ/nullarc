/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

static id fixtureDevice;

static IOSurfaceRef make_surface(size_t width, size_t height, size_t bpp,
                                 uint32_t pixelFormat)
{
    NSDictionary *properties = @{
        (id)kIOSurfaceWidth: @(width),
        (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfaceBytesPerElement: @(bpp),
        (id)kIOSurfaceBytesPerRow: @(width * bpp),
        (id)kIOSurfaceAllocSize: @(width * height * bpp),
        (id)kIOSurfacePixelFormat: @(pixelFormat),
        (id)kIOSurfaceCacheMode: @0
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)properties);
}

static MTLTextureDescriptor *descriptor(size_t width, size_t height,
                                        MTLPixelFormat format,
                                        MTLStorageMode storage)
{
    MTLTextureDescriptor *result = [MTLTextureDescriptor new];
    result.textureType = MTLTextureType2D;
    result.pixelFormat = format;
    result.width = width;
    result.height = height;
    result.depth = 1;
    result.mipmapLevelCount = 1;
    result.sampleCount = 1;
    result.arrayLength = 1;
    result.storageMode = storage;
    result.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    return result;
}

static void check_texture(id<MTLDevice> device, IOSurfaceRef surface,
                          MTLTextureDescriptor *desc, NSUInteger plane)
{
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc
                                                   iosurface:surface
                                                       plane:plane];
    assert(texture);
    assert(texture.width == desc.width && texture.height == desc.height);
    assert(texture.pixelFormat == desc.pixelFormat);
    assert(texture.textureType == MTLTextureType2D);
    assert(texture.storageMode == desc.storageMode);
    assert(texture.usage == desc.usage);
    assert(texture.iosurface == surface && texture.iosurfacePlane == plane);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        assert(argc == 2);
        void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        assert(bundle);
        Class deviceClass = NSClassFromString(@"NVMTLDevice");
        assert(deviceClass);
        fixtureDevice = [deviceClass alloc];
        id<MTLDevice> device = fixtureDevice;
        Ivar context = class_getInstanceVariable(deviceClass, "_strictNativeCtx");
        assert(context);
        *(void **)((char *)(__bridge void *)device + ivar_getOffset(context)) = NULL;

        IOSurfaceRef coreDisplay = make_surface(2560u, 1600u, 4u, 'BGRA');
        assert(coreDisplay);
        assert(IOSurfaceGetAllocSize(coreDisplay) == 16384000u);
        assert(IOSurfaceGetBytesPerRow(coreDisplay) == 10240u);
        MTLTextureDescriptor *displayDesc = descriptor(2560u, 1600u,
            MTLPixelFormatBGRA8Unorm, MTLStorageModeManaged);
        check_texture(device, coreDisplay, displayDesc, 0u);
        assert([device newTextureWithDescriptor:nil iosurface:coreDisplay plane:0u] == nil);
        assert([device newTextureWithDescriptor:displayDesc iosurface:NULL plane:0u] == nil);
        assert([device newTextureWithDescriptor:displayDesc iosurface:coreDisplay plane:99u] == nil);
        MTLTextureDescriptor *bad = descriptor(0u, 64u, MTLPixelFormatBGRA8Unorm,
                                               MTLStorageModeManaged);
        assert([device newTextureWithDescriptor:bad iosurface:coreDisplay plane:0u] == nil);
        bad = descriptor(2561u, 1600u, MTLPixelFormatBGRA8Unorm, MTLStorageModeManaged);
        assert([device newTextureWithDescriptor:bad iosurface:coreDisplay plane:0u] == nil);
        CFRelease(coreDisplay);

        IOSurfaceRef rgba8 = make_surface(64u, 64u, 4u, 'RGBA');
        IOSurfaceRef rgba16 = make_surface(64u, 64u, 8u, 'RGhA');
        assert(rgba8 && rgba16);
        check_texture(device, rgba8, descriptor(64u, 64u, MTLPixelFormatRGBA8Unorm,
                                                MTLStorageModeShared), 0u);
        check_texture(device, rgba16, descriptor(64u, 64u, MTLPixelFormatRGBA16Float,
                                                 MTLStorageModeManaged), 0u);
        CFRelease(rgba8);
        CFRelease(rgba16);
        puts("test_p4_2_strict_iosurface_texture: PASS");
    }
    return 0;
}
