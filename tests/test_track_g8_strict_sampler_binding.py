#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check CoreDisplay sampler bindings through the strict production mock transport."""

import os
from pathlib import Path
import sys
import tempfile

import test_item327_objc_integration as integration


HARNESS = r'''
#define main item327_main
#include "test_item327_objc_strict_render.m"
#undef main

static struct {
    uint64_t target, vertices[3], fragments[6], textures[2];
    uint32_t fragment_count, texture_count, sampler[4];
} g8_expected;

static int g8_submit(void *ctx, nvmtl_native_queue_kind kind, uint64_t ib_va,
                     uint32_t dwords, uint64_t fence, uint64_t seq, uint64_t *out)
{
    nvmtl_native_mock_transport *mock = ctx;
    const uint32_t *pm4 = NULL;
    for (uint32_t i = 0; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        const nvmtl_native_mock_bo *bo = &mock->bos[i];
        if (!bo->live || !bo->cpu_ptr || ib_va < bo->gpu_va) continue;
        const uint64_t off = ib_va - bo->gpu_va;
        if (off < bo->size && dwords <= (bo->size - off) / 4u) {
            pm4 = (const uint32_t *)((const uint8_t *)bo->cpu_ptr + off);
            break;
        }
    }
    CHECK(pm4 && kind == NVMTL_NATIVE_QUEUE_GFX);
    if (!pm4 || kind != NVMTL_NATIVE_QUEUE_GFX) return NVMTL_NATIVE_ERR_INVALID;
    uint32_t vs_seen = 0, ps_seen = 0, draws = 0;
    uint64_t target = 0;
    for (uint32_t i = 0; i < dwords;) {
        const uint32_t n = ((pm4[i] >> 16u) & 0x3fffu) + 2u;
        if ((pm4[i] >> 30u) != 3u || n > dwords - i) return NVMTL_NATIVE_ERR_INVALID;
        const uint32_t reg = pm4[i + 1u];
        const uint32_t *p = pm4 + i + 2u;
        switch ((pm4[i] >> 8u) & 0xffu) {
        case NVMTL_GFX11_PKT3_SET_CONTEXT_REG:
            if (n == 3u && reg == NVMTL_GFX11_CTX_IDX(NVMTL_R_028C60_CB_COLOR0_BASE))
                target |= (uint64_t)p[0] << 8u;
            if (n == 3u && reg == NVMTL_GFX11_CTX_IDX(NVMTL_R_028E40_CB_COLOR0_BASE_EXT))
                target |= (uint64_t)p[0] << 40u;
            break;
        case NVMTL_GFX11_PKT3_SET_SH_REG:
            if (reg == NVMTL_GFX11_SH_IDX(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0)) {
                CHECK_EQ(n, 12u);
                if (n != 12u) return NVMTL_NATIVE_ERR_INVALID;
                for (uint32_t j = 0; j < 3u; j++) {
                    CHECK_EQ(pm4_address(p + 2u * j), g8_expected.vertices[j]);
                    CHECK(nvmtl_native_mock_find_bo_va(mock, g8_expected.vertices[j]));
                }
                vs_seen++;
            }
            if (reg == NVMTL_GFX11_SH_IDX(NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0)) {
                CHECK_EQ(n, 4u + 2u * g8_expected.fragment_count);
                if (n != 4u + 2u * g8_expected.fragment_count) return NVMTL_NATIVE_ERR_INVALID;
                for (uint32_t j = 0; j < g8_expected.fragment_count; j++) {
                    const uint64_t va = pm4_address(p + 2u * j);
                    CHECK_EQ(va, g8_expected.fragments[j]);
                    CHECK(nvmtl_native_mock_find_bo_va(mock, va));
                }
                const uint64_t va = pm4_address(p + 2u * g8_expected.fragment_count);
                const nvmtl_native_mock_bo *bo = nvmtl_native_mock_find_bo_va(mock, va);
                const size_t bytes = g8_expected.texture_count == 1u ? 64u : 128u;
                CHECK(bo && bo->cpu_ptr && va == bo->gpu_va && bo->size >= bytes && !(va & 63u));
                if (!bo || !bo->cpu_ptr || va != bo->gpu_va || bo->size < bytes)
                    return NVMTL_NATIVE_ERR_INVALID;
                const uint32_t *table = bo->cpu_ptr;
                for (uint32_t j = 0; j < g8_expected.texture_count; j++) {
                    const uint64_t tex = (uint64_t)table[8u*j] << 8u |
                                         (uint64_t)(table[8u*j+1u] & 0xffu) << 40u;
                    CHECK_EQ(tex, g8_expected.textures[j]);
                    CHECK(nvmtl_native_mock_find_bo_va(mock, tex));
                }
                const uint32_t slot = 8u * g8_expected.texture_count;
                CHECK(memcmp(table + slot, g8_expected.sampler, sizeof g8_expected.sampler) == 0);
                for (size_t j = slot + 4u; j < bytes / 4u; j++) CHECK_EQ(table[j], 0u);
                printf("EVIDENCE_OBJC_RENDER G8_S0=%08x,%08x,%08x,%08x textures=%u fragment_buffers=%u\n",
                       table[slot], table[slot+1u], table[slot+2u], table[slot+3u],
                       g8_expected.texture_count, g8_expected.fragment_count);
                ps_seen++;
            }
            break;
        case NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO:
            CHECK_EQ(n, 3u);
            CHECK_EQ(pm4[i + 1u], 4u);
            CHECK_EQ(target, g8_expected.target);
            CHECK(nvmtl_native_mock_find_bo_va(mock, target));
            CHECK_EQ(vs_seen, 1u);
            CHECK_EQ(ps_seen, 1u);
            draws++;
            break;
        }
        i += n;
    }
    CHECK_EQ(draws, 1u);
    return nvmtl_native_mock_ops(mock).submit_ib(ctx, kind, ib_va, dwords, fence, seq, out);
}

typedef void (^g8_bind)(id<MTLRenderCommandEncoder>);

static void g8_draw(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock,
                    id<MTLRenderPipelineState> pipeline, uint32_t fragment_mask, g8_bind bind,
                    const uint32_t sampler[4], NSString *error)
{
    const uint32_t live = mock->live_bos;
    const uint64_t submits = mock->total_submits;
    @autoreleasepool {
        memset(&g8_expected, 0, sizeof g8_expected);
        if (sampler) memcpy(g8_expected.sampler, sampler, sizeof g8_expected.sampler);
        id<MTLTexture> target = make_target(dev, 64, 32, MTLPixelFormatBGRA8Unorm);
        g8_expected.target = texture_backing(target).gpu_va;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:
            make_pass(target, MTLLoadActionDontCare, MTLStoreActionStore)];
        CHECK(enc && !cb.error);
        if (!enc) return;
        [enc setRenderPipelineState:pipeline];

        const uint8_t bytes[84] = {0};
        const size_t vertex_sizes[] = {48u, 48u, 64u};
        for (uint32_t i = 0; i < 3u; i++) {
            [enc setVertexBytes:bytes length:vertex_sizes[i] atIndex:i];
            g8_expected.vertices[i] = buffer_va(((NVMTLRenderCommandEncoder *)enc)->_vbufAt[i]);
        }
        const size_t fragment_sizes[] = {4u, 84u, 64u, 4u, 4u, 64u};
        for (uint32_t i = 0; i < 6u; i++) {
            if (!(fragment_mask & (1u << i))) continue;
            [enc setFragmentBytes:bytes length:fragment_sizes[i] atIndex:i];
            g8_expected.fragments[g8_expected.fragment_count++] = buffer_va(((NVMTLRenderCommandEncoder *)enc)->_fbufAt[i]);
        }
        MTLTextureDescriptor *desc = make_tex_desc(16u, 8u, MTLPixelFormatBGRA8Unorm);
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:desc];
        g8_expected.textures[0] = texture_backing(src).gpu_va;
        g8_expected.texture_count = 1u;
        [enc setFragmentTexture:src atIndex:0];
        if (fragment_mask) {
            desc.textureType = MTLTextureType1DArray;
            desc.width = 16384u;
            desc.height = 1u;
            desc.arrayLength = 3u;
            desc.pixelFormat = MTLPixelFormatR32Float;
            desc.storageMode = MTLStorageModeManaged;
            id<MTLTexture> lut = [dev newTextureWithDescriptor:desc];
            g8_expected.textures[1] = texture_backing(lut).gpu_va;
            g8_expected.texture_count = 2u;
            [enc setFragmentTexture:lut atIndex:1];
        }
        if (bind) bind(enc);
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        nvmtl_air_render_capture_t *capture = ((NVMTLCommandBuffer *)cb)->_strictRenderCapture;
        if (error) {
            CHECK([cb.error.localizedDescription containsString:error]);
            CHECK_EQ(nvmtl_air_render_capture_draw_count(capture), 0u);
        } else {
            nvmtl_air_render_draw_record_t rec = {0};
            CHECK(!cb.error);
            CHECK_EQ(nvmtl_air_render_capture_draw_record(capture, 0u, &rec), NVMTL_AIR_RENDER_OK);
            CHECK_EQ(rec.pipeline.ps.n_samplers, 1u);
            CHECK_EQ(rec.pipeline.ps.sample_mode, fragment_mask ? NVMTL_AIR_NVSC_SAMPLE_BOUND_MODE : NVMTL_AIR_NVSC_SAMPLE_PIXEL_MODE);
            CHECK(memcmp(rec.sample_table + 8u * g8_expected.texture_count, sampler, sizeof g8_expected.sampler) == 0);
        }
        [enc endEncoding];
        table_commit(cb, error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        CHECK_EQ(mock->total_submits, submits + (error == nil));
    }
    CHECK_EQ(mock->live_bos, live);
}

static void g8_run(id dev, nvmtl_native_mock_transport *mock)
{
    NSData *data = [NSData dataWithContentsOfFile:
        @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib"];
    CHECK(data);
    if (!data) return;
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithData:dispatch_data_create(data.bytes, data.length,
        dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&err];
    id<MTLFunction> vs = [lib newFunctionWithName:@"ViewportToNDC"];
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    CHECK(lib && vs && queue && !err);
    if (!vs || !queue) return;
    id<MTLRenderPipelineState> pipes[3];
    const uint32_t masks[][2] = {{31u, 31u}, {4u, 0u}};
    for (uint32_t i = 0; i < 3u; i++) {
        id<MTLFunction> ps;
        if (i == 2u) {
            ps = [lib newFunctionWithName:@"TextureCopy"];
        } else {
            MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
            [values setConstantValue:&masks[i][0] type:MTLDataTypeUInt atIndex:0];
            [values setConstantValue:&masks[i][1] type:MTLDataTypeUInt atIndex:1];
            ps = [lib newFunctionWithName:@"GPUPass" constantValues:values error:&err];
        }
        CHECK(ps && !err);
        if (!ps) return;
        pipes[i] = [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vs, ps) error:&err];
        CHECK(pipes[i] && !err);
        if (!pipes[i]) { fprintf(stderr, "%s\n", err.localizedDescription.UTF8String); return; }
    }

    MTLSamplerDescriptor *desc = [MTLSamplerDescriptor new];
    desc.normalizedCoordinates = NO;
    desc.sAddressMode = desc.tAddressMode = MTLSamplerAddressModeClampToZero;
    desc.minFilter = desc.magFilter = MTLSamplerMinMagFilterLinear;
    id<MTLSamplerState> linear = [dev newSamplerStateWithDescriptor:desc];
    desc.minFilter = desc.magFilter = MTLSamplerMinMagFilterNearest;
    id<MTLSamplerState> nearest = [dev newSamplerStateWithDescriptor:desc];
    CHECK(linear && nearest);

    desc = [MTLSamplerDescriptor new];
    desc.sAddressMode = MTLSamplerAddressModeRepeat;
    desc.tAddressMode = MTLSamplerAddressModeMirrorRepeat;
    desc.rAddressMode = MTLSamplerAddressModeMirrorClampToEdge;
    desc.minFilter = MTLSamplerMinMagFilterLinear;
    desc.mipFilter = MTLSamplerMipFilterLinear;
    desc.maxAnisotropy = 4u;
    desc.compareFunction = MTLCompareFunctionLessEqual;
    desc.lodMinClamp = 0.5f;
    desc.lodMaxClamp = 5.25f;
    id<MTLSamplerState> rich = [dev newSamplerStateWithDescriptor:desc];
    CHECK(rich);

    desc = [MTLSamplerDescriptor new];
    desc.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
    desc.rAddressMode = MTLSamplerAddressModeRepeat;
    desc.borderColor = MTLSamplerBorderColorOpaqueWhite;
    desc.mipFilter = MTLSamplerMipFilterNearest;
    id<MTLSamplerState> border = [dev newSamplerStateWithDescriptor:desc];
    CHECK(border);
    desc.tAddressMode = MTLSamplerAddressModeClampToZero;
    CHECK([dev newSamplerStateWithDescriptor:desc] == nil);

    const uint32_t pixel_linear[] = {0x000080b6u, 0u, 0x00500000u, 0u};
    const uint32_t pixel_nearest[] = {0x080080b6u, 0u, 0u, 0u};
    const uint32_t pixel_static[] = {0x00008092u, 0u, 0x00500000u, 0u};
    const uint32_t rich_original[] = {0x004134c8u, 0x08540080u, 0x08e00000u, 0u};
    const uint32_t rich_clamped[] = {0x004134c8u, 0x08280140u, 0x08e00000u, 0u};
    const uint32_t white_border[] = {0x08000016u, 0x00f00000u, 0x04000000u, 0x80000000u};
    g8_draw(dev, queue, mock, pipes[0], 0x3fu, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentSamplerState:linear atIndex:0];
        [e setVertexSamplerState:border atIndex:0];
    }, pixel_linear, nil);
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        const id<MTLSamplerState> __unsafe_unretained states[] = {nearest, rich};
        [e setFragmentSamplerStates:states withRange:NSMakeRange(0, 2)];
        [e setVertexSamplerStates:states withRange:NSMakeRange(14, 2)];
    }, pixel_nearest, nil);
    g8_draw(dev, queue, mock, pipes[2], 0u, nil, pixel_static, nil);
    g8_draw(dev, queue, mock, pipes[2], 0u, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentSamplerState:nearest atIndex:0];
    }, pixel_static, nil);
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentSamplerState:rich lodMinClamp:1.25f lodMaxClamp:2.5f atIndex:0];
        [e setVertexSamplerState:border lodMinClamp:0.75f lodMaxClamp:3.0f atIndex:0];
    }, rich_clamped, nil);
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentSamplerState:rich atIndex:0];
    }, rich_original, nil);
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        const id<MTLSamplerState> __unsafe_unretained states[] = {rich, border};
        const float lo[] = {1.25f, 0.0f}, hi[] = {2.5f, 15.0f};
        [e setFragmentSamplerStates:states lodMinClamps:lo lodMaxClamps:hi withRange:NSMakeRange(0, 2)];
        [e setVertexSamplerStates:states lodMinClamps:lo lodMaxClamps:hi withRange:NSMakeRange(0, 2)];
    }, rich_clamped, nil);
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        const id<MTLSamplerState> __unsafe_unretained states[] = {border, rich};
        [e setFragmentSamplerStates:states withRange:NSMakeRange(0, 2)];
    }, white_border, nil);

    NSString *unbound = @"strict AIR render draw capture refused (required buffer unbound): required fragment sampler S0 is unbound";
    g8_draw(dev, queue, mock, pipes[0], 0x3fu, nil, NULL, unbound);
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentSamplerState:linear atIndex:0];
        const id<MTLSamplerState> __unsafe_unretained states[] = {nil, linear};
        [e setFragmentSamplerStates:states withRange:NSMakeRange(0, 2)];
        [e setVertexSamplerState:linear atIndex:0];
    }, NULL, unbound);
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentSamplerState:linear atIndex:NSUIntegerMax];
    }, NULL, @"invalid fragment sampler range");
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        const id<MTLSamplerState> __unsafe_unretained states[] = {linear};
        [e setVertexSamplerStates:states withRange:NSMakeRange(15, NSUIntegerMax)];
    }, NULL, @"invalid vertex sampler range");
    g8_draw(dev, queue, mock, pipes[1], 0x18u, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentSamplerState:rich lodMinClamp:3.0f lodMaxClamp:2.0f atIndex:0];
    }, NULL, @"invalid S0 sampler binding");
}

int main(int argc, char **argv)
{
    const int baseline = item327_main(argc, argv);
    if (baseline || argc != 4 || strcmp(argv[3], "real") != 0) return baseline;
    id dev = gNVMTLMainDevice;
    nvmtl_native_mock_transport *mock = NULL;
    nvmtl_strict_device_ctx_t *ctx = wp_d_create_render_context(&mock, g8_submit);
    Ivar ivar = class_getInstanceVariable([dev class], "_strictNativeCtx");
    CHECK(ctx && mock && ivar);
    if (!ctx || !mock || !ivar) { nvmtl_strict_device_ctx_destroy(ctx); return 1; }
    void *slot = (uint8_t *)(__bridge void *)dev + ivar_getOffset(ivar);
    memcpy(slot, &ctx, sizeof ctx);
    @autoreleasepool { g8_run(dev, mock); }
    CHECK_EQ(mock->total_submits, 8u);
    CHECK_EQ(mock->live_bos, 0u);
    printf("EVIDENCE_OBJC_RENDER track_g8=%s submissions=%llu live_bos=%u spawn=%d\n",
           g_failures ? "FAIL" : "PASS", (unsigned long long)mock->total_submits,
           mock->live_bos, atomic_load(&g_spawn_calls));
    nvmtl_strict_device_ctx_destroy(ctx);
    memset(slot, 0, sizeof ctx);
    check_no_forbidden_runtime("Track G8 strict sampler draws");
    return g_failures ? 1 : 0;
}
'''


def main() -> int:
    if sys.argv[1:] not in ([], ["--asan"]):
        integration.fail("usage: test_track_g8_strict_sampler_binding.py [--asan]")
        return 2
    if not (os.environ.get("ITEM327_NIR_DYLIB") or os.environ.get("MESA_DIR")):
        dylib = integration.ROOT / "build/item328_native_standalone/libnullarc_air_nir.dylib"
        if dylib.is_file():
            os.environ["ITEM327_NIR_DYLIB"] = str(dylib)
    if not integration.vulkan_headers_dir() or not (
        os.environ.get("ITEM327_NIR_DYLIB") or os.environ.get("MESA_DIR")
    ):
        integration.fail("Track G8 requires the real Mesa compiler and Vulkan headers for the shared-bundle build")
        return 1
    with tempfile.TemporaryDirectory(prefix="track-g8-") as directory:
        integration.TEST_M = Path(directory) / "track_g8.m"
        integration.TEST_M.write_text(HARNESS, encoding="utf-8")
        return integration.main()


if __name__ == "__main__":
    raise SystemExit(main())
