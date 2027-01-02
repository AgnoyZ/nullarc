#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise strict WindowServer runtime paths with hand-authored AIR and a mock GPU."""

import argparse
import os
from pathlib import Path
import tempfile

import test_item327_objc_integration as integration


HARNESS = r'''
#define main item327_main
#include "test_item327_objc_strict_render.m"
#undef main
#include "nvmtl_native_render_g2.h"

@interface G20Drawable : NSObject <MTLDrawable>
@property(nonatomic, strong) id<MTLTexture> texture;
@property(nonatomic) NSUInteger callback;
@property(nonatomic) CFTimeInterval argument;
@end

@implementation G20Drawable
- (void)present { self.callback = 1u; }
- (void)presentAtTime:(CFTimeInterval)t { self.callback = 2u; self.argument = t; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)d { self.callback = 3u; self.argument = d; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)handler { (void)handler; }
- (CFTimeInterval)presentedTime { return 0; }
- (NSUInteger)drawableID { return 1u; }
@end

static nvmtl_native_device *native_device;
static uint64_t present_handle;
static unsigned present_submits, observed_presents, observed_renders;
static uint32_t expected_blend_control, expected_blend_opt, expected_mask;
static const float blend_color[4] = {0.125f, 0.5f, 0.75f, 1.0f};
static const float zero_color[4];

static void check_draws(const uint32_t *pm4, size_t words, int has_clear, const float *color)
{
    uint32_t mask = UINT32_MAX, control = UINT32_MAX, opt = UINT32_MAX, rgba[4] = {0};
    unsigned seen = 0u;
    for (size_t i = 0; i < words;) {
        const uint32_t hdr = pm4[i];
        const uint32_t op = (hdr >> 8u) & 0xffu;
        const size_t count = (hdr >> 16u) & 0x3fffu;
        const size_t packet = op == NVMTL_GFX11_PKT3_NOP && count == 0x3fffu ? 1u : count + 2u;
        if ((hdr >> 30u) != 3u || packet > words - i) {
            CHECK(0 && "invalid PM4 packet");
            return;
        }
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && packet >= 3u) {
            const uint32_t reg = NVMTL_GFX11_CONTEXT_REG_BASE + ((pm4[i + 1u] & 0xffffu) << 2u);
            if (reg == NVMTL_R_028238_CB_TARGET_MASK) mask = pm4[i + 2u];
            if (reg == NVMTL_R_028780_CB_BLEND0_CONTROL) control = pm4[i + 2u];
            if (reg == NVMTL_R_028760_SX_MRT0_BLEND_OPT) opt = pm4[i + 2u];
            if (reg == NVMTL_G1_R_028414_CB_BLEND_RED && packet == 6u)
                memcpy(rgba, pm4 + i + 2u, sizeof rgba);
        }
        if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
            if (seen++ == 0u && has_clear) {
                CHECK_EQ(mask, 0xfu);
                CHECK_EQ(control, 0u);
            } else {
                CHECK_EQ(mask, expected_mask);
                CHECK_EQ(control, expected_blend_control);
                CHECK_EQ(opt, expected_blend_opt);
                CHECK(memcmp(rgba, color, sizeof rgba) == 0);
            }
        }
        i += packet;
    }
    CHECK_EQ(seen, has_clear ? 2u : 1u);
}

static int observe_submit(void *ctx, nvmtl_native_queue_kind kind, uint64_t va,
                          uint32_t words, uint64_t fence, uint64_t seq, uint64_t *out)
{
    nvmtl_native_mock_transport *mock = ctx;
    if (present_handle) {
        if (present_submits++ == 0u) {
            nvmtl_native_bo_info info = {0};
            CHECK_EQ(nvmtl_native_device_bo_get(native_device, present_handle, &info), 0);
            CHECK(info.pin_count > 0u);
            if (info.pin_count) observed_presents++;
        }
    } else {
        for (unsigned i = 0u; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
            const nvmtl_native_mock_bo *bo = &mock->bos[i];
            if (!bo->live || !bo->cpu_ptr || va < bo->gpu_va) continue;
            const uint64_t offset = va - bo->gpu_va;
            if (offset >= bo->size || words > (bo->size - offset) / sizeof(uint32_t)) continue;
            const int first = observed_renders % 2u == 0u;
            check_draws((const uint32_t *)((const uint8_t *)bo->cpu_ptr + offset), words,
                        first, first ? zero_color : blend_color);
            observed_renders++;
            break;
        }
    }
    return nvmtl_native_mock_ops(mock).submit_ib(ctx, kind, va, words, fence, seq, out);
}

static void test_no_copy(id<MTLDevice> dev)
{
    const MTLResourceOptions valid[] = { MTLResourceStorageModeShared, MTLResourceStorageModeManaged };
    for (unsigned i = 0u; i < 2u; i++) {
        __block unsigned calls = 0u;
        uint8_t *host = malloc(64u);
        CHECK(host);
        if (!host) return;
        @autoreleasepool {
            id<MTLBuffer> buffer = [dev newBufferWithBytesNoCopy:host length:64u options:valid[i]
                deallocator:^(void *bytes, NSUInteger length) {
                    CHECK(bytes == host && length == 64u);
                    CHECK_EQ(host[1], 0x5au);
                    calls++;
                    free(bytes);
                }];
            CHECK(buffer && buffer.contents == host && buffer.length == 64u);
            CHECK_EQ(buffer.storageMode, valid[i] >> MTLResourceStorageModeShift);
            if (!buffer) { free(host); return; }
            host[0] = 0xa5u;
            CHECK_EQ(((uint8_t *)buffer.contents)[0], 0xa5u);
            ((uint8_t *)buffer.contents)[1] = 0x5au;
            [buffer didModifyRange:NSMakeRange(1u, 1u)];
            CHECK_EQ(host[1], 0x5au);
            CHECK_EQ(calls, 0u);
        }
        CHECK_EQ(calls, 1u);
    }
    uint8_t byte = 1u;
    @autoreleasepool {
        id<MTLBuffer> buffer = [dev newBufferWithBytesNoCopy:&byte length:1u options:0u deallocator:nil];
        CHECK(buffer && buffer.contents == &byte);
    }
    CHECK_EQ(byte, 1u);
    __block unsigned unexpected = 0u;
    void (^deallocator)(void *, NSUInteger) = ^(void *p, NSUInteger n) { (void)p; (void)n; unexpected++; };
    CHECK(![dev newBufferWithBytesNoCopy:NULL length:1u options:0u deallocator:deallocator]);
    CHECK(![dev newBufferWithBytesNoCopy:&byte length:0u options:0u deallocator:deallocator]);
    CHECK(![dev newBufferWithBytesNoCopy:&byte length:NSUIntegerMax options:0u deallocator:deallocator]);
    const MTLResourceOptions invalid[] = { MTLResourceStorageModePrivate, MTLResourceStorageModeMemoryless,
                                          0xfu << MTLResourceStorageModeShift };
    for (unsigned i = 0u; i < sizeof invalid / sizeof invalid[0]; i++)
        CHECK(![dev newBufferWithBytesNoCopy:&byte length:1u options:invalid[i] deallocator:deallocator]);
    CHECK_EQ(unexpected, 0u);
}

static id<MTLTexture> test_surfaces(id<MTLDevice> dev)
{
    const uint32_t formats[] = { 'BGRA', 'RGBA' };
    const MTLPixelFormat srgb[] = { MTLPixelFormatBGRA8Unorm_sRGB, MTLPixelFormatRGBA8Unorm_sRGB };
    id<MTLTexture> bgra = nil;
    for (unsigned i = 0u; i < 2u; i++) {
        NSDictionary *properties = @{
            (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @32,
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256,
            (id)kIOSurfaceAllocSize: @8192, (id)kIOSurfacePixelFormat: @(formats[i]),
        };
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        CHECK(surface != NULL);
        if (!surface) return nil;
        MTLTextureDescriptor *desc = make_tex_desc(64u, 32u, srgb[i]);
        id<MTLTexture> texture = [dev newTextureWithDescriptor:desc iosurface:surface plane:0u];
        CHECK(texture && texture.pixelFormat == srgb[i] && texture.iosurface == surface);
        CHECK(![dev newTextureWithDescriptor:desc iosurface:surface plane:1u]);
        desc.pixelFormat = srgb[1u - i];
        CHECK(![dev newTextureWithDescriptor:desc iosurface:surface plane:0u]);
        CFRelease(surface);
        if (i == 0u) bgra = texture;
    }
    return bgra;
}

static void test_presents(id<MTLCommandQueue> queue, id<MTLTexture> texture)
{
    present_handle = texture_backing(texture).handle;
    CHECK(present_handle);
    const CFTimeInterval values[] = { 0.0, 42.25, 0.125 };
    for (unsigned i = 0u; i < 3u; i++) @autoreleasepool {
        present_submits = 0u;
        G20Drawable *drawable = [G20Drawable new];
        drawable.texture = texture;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (i == 0u) [cb presentDrawable:drawable];
        if (i == 1u) [cb presentDrawable:drawable atTime:values[i]];
        if (i == 2u) [cb presentDrawable:drawable afterMinimumDuration:values[i]];
        CHECK_EQ(drawable.callback, 0u);
        table_commit(cb, MTLCommandBufferStatusCompleted);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        CHECK_EQ(present_submits, 2u);
        CHECK_EQ(drawable.callback, i + 1u);
        CHECK(drawable.argument == values[i]);
        [cb presentDrawable:drawable atTime:5.0];
        CHECK_EQ(((NVMTLCommandBuffer *)cb)->_nPresent, 1u);
    }
    CHECK_EQ(observed_presents, 3u);
    present_handle = 0u;
}

static void test_blends(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                        id<MTLTexture> texture, id<MTLFunction> vs, id<MTLFunction> fs)
{
    NSError *error = nil;
    MTLRenderPipelineDescriptor *desc = make_pipe_desc(vs, fs);
    MTLRenderPipelineColorAttachmentDescriptor *color = desc.colorAttachments[0];
    color.pixelFormat = texture.pixelFormat;
    color.blendingEnabled = YES;
    color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    color.sourceAlphaBlendFactor = MTLBlendFactorOne;
    color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    const MTLColorWriteMask partial = MTLColorWriteMaskRed | MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
    color.writeMask = partial;
    for (NSUInteger op = MTLBlendOperationAdd; op <= MTLBlendOperationMax; op++) {
        color.rgbBlendOperation = op;
        color.alphaBlendOperation = op;
        CHECK([dev newRenderPipelineStateWithDescriptor:desc error:&error] && !error);
    }
    color.rgbBlendOperation = (MTLBlendOperation)UINT32_MAX;
    CHECK(![dev newRenderPipelineStateWithDescriptor:desc error:&error] && error);
    color.rgbBlendOperation = color.alphaBlendOperation = MTLBlendOperationAdd;
    color.sourceRGBBlendFactor = (MTLBlendFactor)UINT32_MAX;
    CHECK(![dev newRenderPipelineStateWithDescriptor:desc error:&error] && error);
    color.sourceRGBBlendFactor = MTLBlendFactorBlendColor;
    color.writeMask = (MTLColorWriteMask)0x10u;
    CHECK(![dev newRenderPipelineStateWithDescriptor:desc error:&error] && error);
    color.writeMask = partial;
    desc.colorAttachments[1].pixelFormat = MTLPixelFormatBGRA8Unorm;
    CHECK(![dev newRenderPipelineStateWithDescriptor:desc error:&error] && error);
    desc.colorAttachments[1].pixelFormat = MTLPixelFormatInvalid;

    for (unsigned constant = 0u; constant <= 1u; constant++) @autoreleasepool {
        color.sourceRGBBlendFactor = constant ? MTLBlendFactorBlendColor : MTLBlendFactorSourceAlpha;
        color.writeMask = constant ? MTLColorWriteMaskNone : partial;
        id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
        CHECK(pipeline && !error);
        if (!pipeline) return;
        const nvmtl_g2_blend_state_t blend = {1, (uint32_t)color.sourceRGBBlendFactor,
            MTLBlendFactorOneMinusSourceAlpha, MTLBlendOperationAdd,
            MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha, MTLBlendOperationAdd};
        CHECK_EQ(nvmtl_g2_encode_blend_state(&blend, &expected_blend_control, &expected_blend_opt), NVMTL_G2_OK);
        expected_mask = constant ? 0u : 0xdu;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:
            make_pass(texture, MTLLoadActionClear, MTLStoreActionStore)];
        CHECK(enc);
        [enc setRenderPipelineState:pipeline];
        id<MTLBuffer> vertices = [dev newBufferWithLength:ITEM327_REF_BUFFER_BYTES options:MTLResourceStorageModeShared];
        [enc setVertexBuffer:vertices offset:0u atIndex:1u];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        [enc setBlendColorRed:blend_color[0] green:blend_color[1] blue:blend_color[2] alpha:blend_color[3]];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        [enc endEncoding];
        CHECK(!cb.error);
        nvmtl_air_render_capture_t *capture = ((NVMTLCommandBuffer *)cb)->_strictRenderCapture;
        CHECK_EQ(nvmtl_air_render_capture_draw_count(capture), 2u);
        CHECK_EQ(nvmtl_air_render_capture_validate(capture, NULL, 0u), NVMTL_AIR_RENDER_OK);
        for (unsigned draw = 0u; draw < 2u; draw++) {
            nvmtl_air_render_draw_record_t record = {0};
            const float *rgba = draw ? blend_color : zero_color;
            CHECK_EQ(nvmtl_air_render_capture_draw_record(capture, draw, &record), NVMTL_AIR_RENDER_OK);
            CHECK_EQ(record.pipeline.color_write_mask, expected_mask);
            CHECK(memcmp(record.blend_color, rgba, sizeof record.blend_color) == 0);
            check_draws(record.pm4_ib, record.pm4_dwords, 1, rgba);
        }
        table_commit(cb, MTLCommandBufferStatusCompleted);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        CHECK_EQ(observed_renders, (constant + 1u) * 2u);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    setenv("NVMTL_AIR_STRICT", "1", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", argv[1], 1);
    @autoreleasepool {
        id<MTLDevice> dev = [NSClassFromString(@"NVMTLDevice") alloc];
        CHECK(dev);
        if (!dev) return 1;
        // Match the Item 327 harness lifetime for the alloc-only Metal superclass.
        gNVMTLMainDevice = dev;
        test_no_copy(dev);
        CHECK(test_surfaces(dev));
        nvmtl_native_mock_transport *mock = NULL;
        nvmtl_strict_device_ctx_t *ctx = wp_d_create_render_context(&mock, observe_submit);
        Ivar ivar = class_getInstanceVariable([dev class], "_strictNativeCtx");
        CHECK(ctx && mock && ivar);
        if (!ctx || !mock || !ivar) { nvmtl_strict_device_ctx_destroy(ctx); return 1; }
        void *slot = (uint8_t *)(__bridge void *)dev + ivar_getOffset(ivar);
        memcpy(slot, &ctx, sizeof ctx);
        native_device = (nvmtl_native_device *)nvmtl_strict_device_ctx_native_device(ctx);
        @autoreleasepool {
            test_no_copy(dev);
            CHECK_EQ(mock->live_bos, 0u);
            id<MTLTexture> texture = test_surfaces(dev);
            id<MTLCommandQueue> queue = [dev newCommandQueue];
            CHECK(texture && queue && ((NVMTLCommandQueue *)queue)->_strictSubmitQueue);
            fixture_t vfx, ffx;
            build_vs(&vfx);
            build_ps(&ffx);
            NSError *error = nil;
            id<MTLFunction> vs = [load_fixture_library(dev, &vfx, &error) newFunctionWithName:@"item327_vs_interp"];
            id<MTLFunction> fs = [load_fixture_library(dev, &ffx, &error) newFunctionWithName:@"item327_ps_interp"];
            CHECK(vs && fs && !error);
            if (texture && queue) test_presents(queue, texture);
            if (texture && queue && vs && fs) test_blends(dev, queue, texture, vs, fs);
        }
        CHECK_EQ(mock->live_bos, 0u);
        memset(slot, 0, sizeof ctx);
        nvmtl_strict_device_ctx_destroy(ctx);
        check_no_forbidden_runtime("strict WindowServer runtime");
        printf("Track G20-C1 %s: %d checks, %u mock presents, %u mock render submissions\n",
               g_failures ? "FAIL" : "PASS", g_checks, observed_presents, observed_renders);
    }
    return g_failures ? 1 : 0;
}
'''


def checked(command, **kwargs):
    result = integration.run(command, **kwargs)
    if result.returncode:
        raise RuntimeError(f"{command[0]} exited with {result.returncode}\n{result.stdout}")
    return result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    options = parser.parse_args()
    sanitizer = ["-fsanitize=address", "-fno-omit-frame-pointer"] if options.asan else []
    config = integration.ROOT / "tools/item328_native_standalone/strict_config.h"
    cc = os.environ.get("CC", "clang")
    with tempfile.TemporaryDirectory(prefix="track-g20c1-") as directory:
        work = Path(directory)
        artifact = work / "strict"
        env = integration.clean_env({"HOME": directory, "TMPDIR": directory})
        checked(["sh", "tools/item328_native_standalone/build_strict.sh", artifact], env=env)
        compiler = artifact / "libnullarc_air_nir.dylib"
        mode = "real Mesa NIR/ACO"
        if not compiler.is_file():
            compiler, _ = integration.build_frontend_double(work, cc)
            mode = "compiler test double"
        driver = work / "driver.m"
        driver.write_text('#include "NVMTLDevice.m"\n#include "test_wp_d_strict_windowserver_harness.m"\n')
        test = work / "runtime.m"
        test.write_text(HARNESS)
        common = [cc, "-arch", "x86_64", "-O1", *sanitizer, "-Isrc/nmplugin", "-Itests"]
        standalone = ["-DNVMTL_NATIVE_STANDALONE=1", "-include", config]
        objc = [*common, "-fobjc-arc", "-Wno-protocol", "-Wno-incomplete-implementation"]
        driver_obj = work / "driver.o"
        checked([*objc, *standalone, "-DITEM327_WP_D_INTEGRATION=1", "-c", driver, "-o", driver_obj])
        objects = sorted(p for p in (artifact / "objects").glob("*.o") if p.name != "NVMTLDevice.o")
        if options.asan:
            for unit in ("nvmtl_air_render_capture", "nvmtl_native_cmdsched", "nvmtl_native_device"):
                obj = artifact / "objects" / f"{unit}.o"
                checked([*common, *standalone, "-std=c11", "-c", integration.SRC / f"{unit}.c", "-o", obj])
        binary = work / "runtime"
        checked([*objc, test, driver_obj, *objects, "-framework", "CoreFoundation", "-framework", "Foundation",
                 "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal", "-lc++", "-o", binary])
        print(f"Compiler: {mode}")
        print(checked([binary, compiler], env={**env, "ASAN_OPTIONS": "detect_leaks=0"}), end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
