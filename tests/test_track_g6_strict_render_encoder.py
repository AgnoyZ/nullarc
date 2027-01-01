#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Exercise strict render inline buffers and draw packets with the Item 327 mock transport."""

import os
import pathlib
import tempfile

import test_item327_objc_integration as integration


HARNESS = r'''
#define main item327_main
#include "test_item327_objc_strict_render.m"
#undef main

typedef struct {
    MTLPrimitiveType type;
    uint32_t start, count, instances;
} g6_draw;

static const g6_draw g6_draws[] = {
    {MTLPrimitiveTypeTriangleStrip, 0, 4, 1},
    {MTLPrimitiveTypeTriangle, 0, 6, 1},
    {MTLPrimitiveTypeTriangle, 3, 3, 2},
    {MTLPrimitiveTypeTriangleStrip, 0, 4, 1},
};
static uint64_t g6_expected_va[4][4];
static unsigned g6_observed;

static void g6_check_pm4(const uint32_t *pm4, uint32_t words, const g6_draw *expected)
{
    uint32_t topology = 0, start = UINT32_MAX, instances = 0;
    unsigned draws = 0;
    for (uint32_t i = 0; i < words;) {
        if ((pm4[i] >> 30u) != 3u) { i++; continue; }
        uint32_t size = ((pm4[i] >> 16u) & 0x3fffu) + 2u;
        CHECK(size <= words - i);
        if (size > words - i) return;
        uint32_t opcode = (pm4[i] >> 8u) & 0xffu;
        if (opcode == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && size == 3u &&
            pm4[i + 1] == NVMTL_GFX11_UCFG_IDX(NVMTL_R_030928_GE_INDX_OFFSET))
            start = pm4[i + 2];
        if (opcode == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX && size == 3u &&
            pm4[i + 1] == (NVMTL_GFX11_UCFG_IDX(NVMTL_R_030908_VGT_PRIMITIVE_TYPE) | (1u << 28)))
            topology = pm4[i + 2];
        if (opcode == NVMTL_GFX11_PKT3_NUM_INSTANCES && size == 2u)
            instances = pm4[i + 1];
        if (opcode == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO && size == 3u) {
            CHECK_EQ(topology, expected->type == MTLPrimitiveTypeTriangleStrip
                ? NVMTL_G1_V_008958_DI_PT_TRISTRIP : NVMTL_V_008958_DI_PT_TRILIST);
            CHECK_EQ(start, expected->start);
            CHECK_EQ(pm4[i + 1], expected->count);
            CHECK_EQ(instances, expected->instances);
            CHECK_EQ(pm4[i + 2], NVMTL_V_0287F0_DI_SRC_SEL_AUTO_INDEX);
            draws++;
        }
        i += size;
    }
    CHECK_EQ(draws, 1u);
}

static void g6_check_bytes(nvmtl_native_mock_transport *mock, uint64_t va,
                           size_t length, uint8_t value)
{
    const nvmtl_native_mock_bo *bo = nvmtl_native_mock_find_bo_va(mock, va);
    CHECK(bo && bo->cpu_ptr && bo->size >= length);
    if (!bo || !bo->cpu_ptr || bo->size < length) return;
    const uint8_t *bytes = bo->cpu_ptr;
    BOOL match = YES;
    for (size_t i = 0; i < length; i++) match &= (bytes[i] == value);
    CHECK(match);
}

static int g6_submit(void *ctx, nvmtl_native_queue_kind kind, uint64_t ib_va,
                     uint32_t words, uint64_t fence_va, uint64_t seq, uint64_t *out)
{
    nvmtl_native_mock_transport *mock = ctx;
    const unsigned index = g6_observed++;
    const uint32_t *pm4 = NULL;
    for (unsigned i = 0; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        const nvmtl_native_mock_bo *bo = &mock->bos[i];
        if (!bo->live || !bo->cpu_ptr || ib_va < bo->gpu_va) continue;
        const uint64_t offset = ib_va - bo->gpu_va;
        if (offset < bo->size && words <= (bo->size - offset) / sizeof(uint32_t)) {
            pm4 = (const uint32_t *)((const uint8_t *)bo->cpu_ptr + offset);
            break;
        }
    }
    CHECK(pm4 != NULL);
    if (pm4 && index < 8u) g6_check_pm4(pm4, words, &g6_draws[index % 4u]);
    const unsigned slot = (unsigned)mock->total_submits;
    int rc = observe_render_submit(ctx, kind, ib_va, words, fence_va, seq, out);
    if (rc == 0 && index < 8u) {
        const unsigned draw = index % 4u;
        const render_submission *s = &submitted[slot];
        CHECK_EQ(s->draws, 1u);
        for (unsigned i = 0; i < 3u; i++) {
            CHECK_EQ(s->vs[i], g6_expected_va[draw][i]);
            g6_check_bytes(mock, s->vs[i], 4096u, (uint8_t)(0x54u + i));
        }
        if (index < 4u) {
            CHECK_EQ(s->fs, g6_expected_va[draw][3]);
            g6_check_bytes(mock, s->fs, 64u, draw == 0 ? 0x71u : 0x72u);
        } else {
            CHECK(s->fs && s->fs != g6_expected_va[draw][3]);
            g6_check_bytes(mock, g6_expected_va[draw][3], 64u, 0x71u);
        }
    }
    return rc;
}

static void g6_positive(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock,
                        id<MTLRenderPipelineState> pso, BOOL sampled, BOOL abandon)
{
    const unsigned live = mock->live_bos;
    const unsigned submits = (unsigned)mock->total_submits;
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, pso, MTLLoadActionDontCare);
        NVMTLRenderCommandEncoder *strict = (NVMTLRenderCommandEncoder *)enc;
        nvmtl_air_render_capture_t *capture = ((NVMTLCommandBuffer *)cb)->_strictRenderCapture;
        if (sampled) {
            MTLTextureDescriptor *desc = make_tex_desc(16, 8, MTLPixelFormatBGRA8Unorm);
            desc.usage = MTLTextureUsageShaderRead;
            [enc setFragmentTexture:[dev newTextureWithDescriptor:desc] atIndex:0];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear;
            sd.magFilter = MTLSamplerMinMagFilterLinear;
            [enc setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        }
        uint8_t vertices[4096], fragment[64];
        uint64_t va[4];
        for (unsigned i = 0; i < 3u; i++) {
            memset(vertices, 0x54u + i, sizeof vertices);
            [enc setVertexBytes:vertices length:sizeof vertices atIndex:i];
            memset(vertices, 0, sizeof vertices);
            va[i] = buffer_va(strict->_vbufAt[i]);
            g6_check_bytes(mock, va[i], sizeof vertices, (uint8_t)(0x54u + i));
        }
        memset(fragment, 0x71, sizeof fragment);
        [enc setFragmentBytes:fragment length:sizeof fragment atIndex:0];
        memset(fragment, 0, sizeof fragment);
        uint64_t inline_fragment = va[3] = buffer_va(strict->_fbufAt[0]);
        g6_check_bytes(mock, inline_fragment, sizeof fragment, 0x71u);
        CHECK(cb.error == nil);
        for (unsigned i = 0; i < 4u; i++) {
            if (i == 1u && !sampled) {
                id<MTLBuffer> replacement = [dev newBufferWithLength:sizeof fragment options:0];
                CHECK(replacement.contents != NULL);
                if (!replacement.contents) return;
                memset(replacement.contents, 0x72, sizeof fragment);
                [enc setFragmentBuffer:replacement offset:0 atIndex:0];
                va[3] = buffer_va(replacement);
                CHECK(va[3] != inline_fragment);
                g6_check_bytes(mock, inline_fragment, sizeof fragment, 0x71u);
            }
            memcpy(g6_expected_va[i], va, sizeof va);
            const g6_draw *draw = &g6_draws[i];
            [enc drawPrimitives:draw->type vertexStart:draw->start vertexCount:draw->count
                  instanceCount:draw->instances];
            if (cb.error) fprintf(stderr, "%s\n", cb.error.localizedDescription.UTF8String);
            CHECK(cb.error == nil);
            nvmtl_air_render_draw_record_t record;
            CHECK_EQ(nvmtl_air_render_capture_draw_record(capture, i, &record), NVMTL_AIR_RENDER_OK);
            if (nvmtl_air_render_capture_draw_count(capture) <= i) return;
            CHECK_EQ(record.primitive_type, draw->type);
            CHECK_EQ(record.vertex_start, draw->start);
            CHECK_EQ(record.vertex_count, draw->count);
            CHECK_EQ(record.instance_count, draw->instances);
            CHECK_EQ(record.fragment_buffer_count, sampled ? 0u : 1u);
            if (!sampled) {
                CHECK_EQ(record.fragment_length[0], sizeof fragment);
                CHECK_EQ(*(const uint8_t *)(uintptr_t)record.fragment_base[0], i == 0 ? 0x71u : 0x72u);
            }
            g6_check_pm4(record.pm4_ib, record.pm4_dwords, draw);
        }
        [enc endEncoding];
        if (!abandon) {
            table_commit(cb, MTLCommandBufferStatusCompleted);
            dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        }
    }
    CHECK_EQ(mock->total_submits, submits + (abandon ? 0u : 4u));
    CHECK_EQ(mock->live_bos, live);
}

static void g6_negative(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock,
                        id<MTLRenderPipelineState> pso)
{
    const unsigned live = mock->live_bos;
    const unsigned submits = (unsigned)mock->total_submits;
    const uint8_t bytes[4097] = {0};
    const struct { const void *bytes; NSUInteger length, slot; } invalid_bytes[] = {
        {NULL, 16, 0}, {bytes, 0, 0}, {bytes, sizeof bytes, 0}, {bytes, 16, 31},
    };
    for (unsigned stage = 0; stage < 2u; stage++) {
        for (unsigned i = 0; i < 4u; i++) @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, pso, MTLLoadActionDontCare);
            const unsigned before = mock->live_bos;
            if (stage == 0)
                [enc setVertexBytes:invalid_bytes[i].bytes length:invalid_bytes[i].length atIndex:invalid_bytes[i].slot];
            else
                [enc setFragmentBytes:invalid_bytes[i].bytes length:invalid_bytes[i].length atIndex:invalid_bytes[i].slot];
            CHECK_EQ(mock->live_bos, before);
            CHECK([cb.error.localizedDescription containsString:stage == 0 ?
                @"setVertexBytes refused: invalid bytes, length or index" :
                @"setFragmentBytes refused: invalid bytes, length or index"]);
            [enc endEncoding];
            table_commit(cb, MTLCommandBufferStatusError);
            dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        }
    }
    const struct { MTLPrimitiveType type; NSUInteger start, count, instances; const char *error; } invalid_draws[] = {
        {MTLPrimitiveTypeTriangle, 0, 0, 1, "draw vertex range invalid"},
        {MTLPrimitiveTypeTriangle, 0, 2, 1, "draw vertex range invalid"},
        {MTLPrimitiveTypeTriangleStrip, 0, 2, 1, "draw vertex range invalid"},
        {MTLPrimitiveTypeTriangleStrip, UINT32_MAX - 2u, 3, 1, "draw vertex range invalid"},
        {MTLPrimitiveTypeTriangle, NSUIntegerMax, 3, 1, "arguments exceed the capture range"},
        {MTLPrimitiveTypeTriangle, 0, 3, 0, "draw instance parameters invalid"},
        {MTLPrimitiveTypeLine, 0, 6, 1, "unsupported primitive type"},
        {MTLPrimitiveTypeTriangle, 0, 3, 1, "no valid strict render pipeline state"},
    };
    for (unsigned i = 0; i < sizeof invalid_draws / sizeof invalid_draws[0]; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLTexture> target = make_target(dev, 64, 32, MTLPixelFormatBGRA8Unorm);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:
            make_pass(target, MTLLoadActionDontCare, MTLStoreActionStore)];
        CHECK(enc != nil);
        if (i != 7u) [enc setRenderPipelineState:pso];
        [enc drawPrimitives:invalid_draws[i].type vertexStart:invalid_draws[i].start
              vertexCount:invalid_draws[i].count instanceCount:invalid_draws[i].instances];
        CHECK([cb.error.localizedDescription containsString:@(invalid_draws[i].error)]);
        CHECK_EQ(nvmtl_air_render_capture_draw_count(((NVMTLCommandBuffer *)cb)->_strictRenderCapture), 0u);
        [enc endEncoding];
        table_commit(cb, MTLCommandBufferStatusError);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
    }
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        CHECK([cb renderCommandEncoderWithDescriptor:[MTLRenderPassDescriptor renderPassDescriptor]] == nil);
        CHECK([cb.error.localizedDescription containsString:@"exactly one color attachment"]);
        table_commit(cb, MTLCommandBufferStatusError);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
    }
    CHECK_EQ(mock->total_submits, submits);
    CHECK_EQ(mock->live_bos, live);
}

static void g6_single_buffer(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock)
{
    const unsigned live = mock->live_bos;
    const unsigned submits = (unsigned)mock->total_submits;
    @autoreleasepool {
        fixture_t vs, ps;
        build_vs(&vs);
        build_ps(&ps);
        NSError *error = nil;
        id<MTLFunction> vertex = [load_fixture_library(dev, &vs, &error) newFunctionWithName:@"item327_vs_interp"];
        id<MTLFunction> fragment = [load_fixture_library(dev, &ps, &error) newFunctionWithName:@"item327_ps_interp"];
        CHECK(vertex && fragment && !error);
        if (!vertex || !fragment) return;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:
            make_pipe_desc(vertex, fragment) error:&error];
        CHECK(pso && !error);
        if (!pso) return;
        CHECK(!((NVMTLRenderPipelineState *)pso)->_strictUsesCapturedDraw);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, pso, MTLLoadActionDontCare);
        const uint8_t vertices[96] = {0};
        [enc setVertexBytes:vertices length:sizeof vertices atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        table_commit(cb, MTLCommandBufferStatusCompleted);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
    }
    CHECK_EQ(mock->total_submits, submits + 1u);
    CHECK_EQ(submitted[submits].draws, 1u);
    CHECK_EQ(mock->live_bos, live);
}

static void g6_test(id dev)
{
    nvmtl_native_mock_transport *mock = NULL;
    nvmtl_strict_device_ctx_t *context = wp_d_create_render_context(&mock, g6_submit);
    Ivar ivar = class_getInstanceVariable([dev class], "_strictNativeCtx");
    CHECK(context && ivar);
    if (!context || !ivar) { nvmtl_strict_device_ctx_destroy(context); return; }
    void *storage = (uint8_t *)(__bridge void *)dev + ivar_getOffset(ivar);
    memcpy(storage, &context, sizeof context);
    @autoreleasepool {
        NSString *path = @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib";
        NSData *metallib = [NSData dataWithContentsOfFile:path];
        CHECK(metallib != nil);
        if (metallib) {
            NSError *error = nil;
            dispatch_data_t data = dispatch_data_create(metallib.bytes, metallib.length,
                dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            id<MTLLibrary> lib = [dev newLibraryWithData:data error:&error];
            CHECK(lib && !error);
            id<MTLFunction> vertex = [lib newFunctionWithName:@"ViewportToNDC"];
            id<MTLCommandQueue> queue = [dev newCommandQueue];
            CHECK(vertex && queue && ((NVMTLCommandQueue *)queue)->_strictSubmitQueue);
            for (NSString *name in @[@"ColorFill", @"TextureCopy"]) {
                const BOOL sampled = [name isEqualToString:@"TextureCopy"];
                id<MTLFunction> fragment = [lib newFunctionWithName:name];
                id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:
                    make_pipe_desc(vertex, fragment) error:&error];
                CHECK(pso && !error);
                if (!pso) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); break; }
                g6_positive(dev, queue, mock, pso, sampled, NO);
                g6_positive(dev, queue, mock, pso, sampled, YES);
                if (!sampled) g6_negative(dev, queue, mock, pso);
            }
            g6_single_buffer(dev, queue, mock);
        }
    }
    CHECK_EQ(g6_observed, 9u);
    CHECK_EQ(mock->live_bos, 0u);
    nvmtl_strict_device_ctx_destroy(context);
    memset(storage, 0, sizeof context);
    CHECK_EQ(mock->live_bos, 0u);
    check_no_forbidden_runtime("Track G6 render submission");
}

int main(int argc, char **argv)
{
    const int baseline = item327_main(argc, argv);
    if (baseline != 0 || argc < 4 || strcmp(argv[3], "real") != 0) return baseline;
    @autoreleasepool {
        g6_test(gNVMTLMainDevice);
        printf("EVIDENCE_OBJC_RENDER track_g6=%s submissions=%u live_mock_bos=0\n",
               g_failures ? "FAIL" : "PASS", g6_observed);
    }
    return g_failures ? 1 : 0;
}
'''


def main() -> int:
    if not integration.vulkan_headers_dir():
        integration.fail("Track G6 needs Vulkan headers to compile the shared driver")
        return 1
    if not (os.environ.get("ITEM327_NIR_DYLIB") or os.environ.get("MESA_DIR")):
        integration.fail("Track G6 needs a real compiler via ITEM327_NIR_DYLIB or MESA_DIR")
        return 1
    with tempfile.TemporaryDirectory(prefix="track-g6-") as directory:
        integration.TEST_M = pathlib.Path(directory) / "track_g6.m"
        integration.TEST_M.write_text(HARNESS, encoding="utf-8")
        return integration.main()


if __name__ == "__main__":
    raise SystemExit(main())
