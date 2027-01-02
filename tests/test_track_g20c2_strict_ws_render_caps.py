#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise strict WindowServer render capture and PM4 with a mock transport."""

import argparse
import os
from pathlib import Path
import tempfile

import test_item327_objc_integration as integration
from test_track_g20c1_strict_ws_runtime import checked


HARNESS = r"""
#define main item327_main
#include "test_item327_objc_strict_render.m"
#undef main
#include "nvmtl_native_render_g2.h"
#include "nvmtl_pm4_gfx11_render_ext.h"

static const NSUInteger slots[] = {0, 3, 7, 15};
static const uint16_t indices16[] = {99, 1, 2, 3};
static const uint32_t indices32[] = {99, 0, 1, 2};
static unsigned native_draws, native_clears, native_indexed;

static void check_raster(nvmtl_air_render_draw_record_t *draw, uint32_t cull, uint32_t winding, uint32_t fill)
{
    CHECK_EQ(draw->raster.cull_mode, cull);
    CHECK_EQ(draw->raster.winding, winding);
    CHECK_EQ(draw->raster.fill_mode, fill);
}

static nvmtl_air_render_capture_t *capture(id<MTLCommandBuffer> cb)
{
    return ((NVMTLCommandBuffer *)cb)->_strictRenderCapture;
}

static void check_draw_record(id<MTLCommandBuffer> cb, uint32_t i, nvmtl_air_render_draw_record_t *draw)
{
    CHECK_EQ(nvmtl_air_render_capture_draw_record(capture(cb), i, draw), NVMTL_AIR_RENDER_OK);
}

static int observe(void *ctx, nvmtl_native_queue_kind queue, uint64_t va, uint32_t words,
                   uint64_t fence, uint64_t seq, uint64_t *out)
{
    nvmtl_native_mock_transport *mock = ctx;
    const uint32_t *ib = NULL;
    for (unsigned i = 0; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        const nvmtl_native_mock_bo *bo = &mock->bos[i];
        if (!bo->live || !bo->cpu_ptr || va < bo->gpu_va) continue;
        const uint64_t offset = va - bo->gpu_va;
        if (offset < bo->size && (uint64_t)words * 4u <= bo->size - offset) {
            ib = (const uint32_t *)((const uint8_t *)bo->cpu_ptr + offset);
            break;
        }
    }
    CHECK(ib);
    if (!ib) return NVMTL_NATIVE_ERR_INVALID;
    uint32_t raster = 0u, index_type = UINT32_MAX, base_vertex = 0, base_instance = 0, instances = 0;
    unsigned autos = 0u, indexed = 0u;
    for (size_t i = 0; i < words;) {
        const uint32_t opcode = (ib[i] >> 8u) & 255u;
        const size_t len = ((ib[i] >> 16u) & 0x3fffu) + 2u;
        if ((ib[i] >> 30u) != 3u || len > words - i) break;
        if (opcode == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && len == 3u &&
            ib[i + 1u] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028814_PA_SU_SC_MODE_CNTL)) raster = ib[i + 2u];
        if (opcode == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX && len == 3u &&
            ib[i + 1u] == (2u << 28u | ((NVMTL_EXT_R_03090C_VGT_INDEX_TYPE - NVMTL_GFX11_UCONFIG_REG_BASE) / 4u)))
            index_type = ib[i + 2u];
        if (opcode == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && len == 3u) {
            if (ib[i + 1u] == (NVMTL_R_030928_GE_INDX_OFFSET - NVMTL_GFX11_UCONFIG_REG_BASE) / 4u)
                base_vertex = ib[i + 2u];
            if (ib[i + 1u] == (NVMTL_R_030968_VGT_INSTANCE_BASE_ID - NVMTL_GFX11_UCONFIG_REG_BASE) / 4u)
                base_instance = ib[i + 2u];
        }
        if (opcode == NVMTL_GFX11_PKT3_NUM_INSTANCES) instances = ib[i + 1u];
        if (opcode == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) autos++;
        if (opcode == NVMTL_EXT_PKT3_DRAW_INDEX_2) {
            CHECK_EQ(len, 6u);
            CHECK_EQ(ib[i + 1u], 3u);
            CHECK_EQ(ib[i + 4u], 3u);
            CHECK_EQ(ib[i + 5u], NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA);
            CHECK_EQ(index_type, native_indexed);
            const uint64_t index_va = pm4_address(ib + i + 2u);
            const nvmtl_native_mock_bo *data = nvmtl_native_mock_find_bo_va(mock, index_va);
            const BOOL u32 = index_type == 1u;
            const void *expected = u32 ? (const void *)(indices32 + 1) : indices16 + 1;
            CHECK(data && data->cpu_ptr && data->size >= (u32 ? 12u : 6u));
            if (data && data->cpu_ptr) CHECK(memcmp(data->cpu_ptr, expected, u32 ? 12u : 6u) == 0);
            CHECK_EQ(base_vertex, u32 ? 1u : 0u);
            CHECK_EQ(base_instance, u32 ? 3u : 0u);
            CHECK_EQ(instances, u32 ? 2u : 1u);
            const uint32_t mode = NVMTL_G2_S_028814_CULL_BACK(1u) | NVMTL_G2_S_028814_FACE(1u) |
                NVMTL_G2_S_028814_POLY_MODE(1u) | NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(1u) |
                NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(1u) | NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(1u);
            CHECK_EQ(raster, mode);
            indexed++;
        }
        i += len;
    }
    CHECK(autos + indexed >= 1u && autos + indexed <= 2u);
    native_clears += autos + indexed == 2u;
    native_draws++;
    native_indexed += indexed;
    return nvmtl_native_mock_ops(mock).submit_ib(ctx, queue, va, words, fence, seq, out);
}

static void test_native_draws(id<MTLDevice> dev, id<MTLRenderPipelineState> pso)
{
    nvmtl_native_mock_transport *mock = NULL;
    nvmtl_strict_device_ctx_t *ctx = wp_d_create_render_context(&mock, observe);
    Ivar ivar = class_getInstanceVariable([dev class], "_strictNativeCtx");
    CHECK(ctx && mock && ivar);
    if (!ctx || !mock || !ivar) { nvmtl_strict_device_ctx_destroy(ctx); return; }
    void *slot = (uint8_t *)(__bridge void *)dev + ivar_getOffset(ivar);
    memcpy(slot, &ctx, sizeof ctx);
    @autoreleasepool {
        id<MTLTexture> target = make_target(dev, 64, 32, MTLPixelFormatBGRA8Unorm);
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBuffer> vertex = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> index16 = [dev newBufferWithLength:sizeof indices16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> index32 = [dev newBufferWithLength:sizeof indices32 options:MTLResourceStorageModeShared];
        CHECK(target && queue && cb && vertex && index16.contents && index32.contents);
        memcpy(index16.contents, indices16, sizeof indices16);
        memcpy(index32.contents, indices32, sizeof indices32);
        for (uint32_t pass = 0; pass < 3u; pass++) {
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:
                make_pass(target, MTLLoadActionClear, MTLStoreActionStore)];
            CHECK(enc);
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:vertex offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            if (pass == 0u) {
                for (unsigned draw = 1u; draw < 20u; draw++)
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc setCullMode:MTLCullModeBack];
                [enc setFrontFacingWinding:MTLWindingCounterClockwise];
                [enc setTriangleFillMode:MTLTriangleFillModeLines];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                    indexBuffer:index16 indexBufferOffset:2];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:3 indexType:MTLIndexTypeUInt32
                    indexBuffer:index32 indexBufferOffset:4 instanceCount:2 baseVertex:1 baseInstance:3];
                memset(index16.contents, 0, sizeof indices16);
                memset(index32.contents, 0, sizeof indices32);
            }
            [enc endEncoding];
        }
        CHECK_EQ(nvmtl_air_render_capture_pass_count(capture(cb)), 3u);
        CHECK_EQ(nvmtl_air_render_capture_draw_count(capture(cb)), 24u);
        char error[256] = {0};
        int rc = nvmtl_air_render_capture_validate(capture(cb), error, sizeof error);
        CHECK_EQ(rc, NVMTL_AIR_RENDER_OK);
        if (rc) fprintf(stderr, "validate: %s\n", error);
        nvmtl_air_render_draw_record_t draw = {0};
        check_draw_record(cb, 20, &draw);
        CHECK_EQ(draw.draw_in_pass, 20u);
        CHECK_EQ(draw.index_buffer.offset, 2u);
        CHECK_EQ(draw.vertex_end, 4u);
        check_raster(&draw, MTLCullModeBack, MTLWindingCounterClockwise, MTLTriangleFillModeLines);
        check_draw_record(cb, 21, &draw);
        CHECK_EQ(draw.index_type, MTLIndexTypeUInt32);
        CHECK_EQ(draw.index_buffer.required, 12u);
        CHECK_EQ(draw.base_vertex, 1);
        CHECK_EQ(draw.instance_count, 2u);
        CHECK_EQ(draw.base_instance, 3u);
        check_draw_record(cb, 22, &draw);
        CHECK_EQ(draw.pass_index, 1u);
        CHECK_EQ(draw.draw_in_pass, 0u);
        check_raster(&draw, MTLCullModeNone, MTLWindingClockwise, MTLTriangleFillModeFill);
        table_commit(cb, MTLCommandBufferStatusCompleted);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        CHECK_EQ(native_draws, 24u);
        CHECK_EQ(native_clears, 3u);
        CHECK_EQ(native_indexed, 2u);
    }
    CHECK_EQ(mock->live_bos, 0u);
    memset(slot, 0, sizeof ctx);
    nvmtl_strict_device_ctx_destroy(ctx);
}

static MTLVertexDescriptor *general_layout(void)
{
    MTLVertexDescriptor *layout = [MTLVertexDescriptor vertexDescriptor];
    layout.attributes[0].format = MTLVertexFormatFloat3;
    layout.attributes[0].bufferIndex = 4;
    layout.attributes[1].format = MTLVertexFormatHalf2;
    layout.attributes[1].bufferIndex = 4;
    layout.attributes[1].offset = 12;
    layout.attributes[2].format = MTLVertexFormatUChar4Normalized;
    layout.attributes[2].bufferIndex = 5;
    layout.attributes[15].format = MTLVertexFormatUInt;
    layout.attributes[15].bufferIndex = 6;
    layout.layouts[4].stride = 16;
    layout.layouts[4].stepFunction = MTLVertexStepFunctionPerVertex;
    layout.layouts[4].stepRate = 1;
    layout.layouts[5].stride = 4;
    layout.layouts[5].stepFunction = MTLVertexStepFunctionPerInstance;
    layout.layouts[5].stepRate = 2;
    layout.layouts[6].stepFunction = MTLVertexStepFunctionConstant;
    return layout;
}

static void test_general_layout(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLFunction> fs)
{
    spec_t spec;
    int32_t matrix, position;
    make_attribute_vertex(&spec, "g20c2_attribute_vertex", &matrix, &position);
    id<MTLFunction> vs = render_function(dev, &spec);
    MTLRenderPipelineDescriptor *desc = make_pipe_desc(vs, fs);
    nvmtl_air_render_attribute_layout_t bad_slot = {
        .slot = 31u, .format = NVMTL_AIR_RENDER_VERTEX_FLOAT, .stride = 4u,
        .step_function = NVMTL_AIR_RENDER_STEP_PER_VERTEX, .step_rate = 1u,
    };
    CHECK(!nvmtl_air_render_attribute_layout_valid(&bad_slot));
    for (unsigned i = 0; i < 4u; i++) {
        MTLVertexDescriptor *layout = general_layout();
        if (i == 0) layout.attributes[0].format = MTLVertexFormatChar2;
        if (i == 1) layout.attributes[16].format = MTLVertexFormatFloat;
        if (i == 2) layout.layouts[4].stride = 0;
        if (i == 3) layout.layouts[5].stepRate = 0;
        desc.vertexDescriptor = layout;
        NSError *error = nil;
        CHECK(![dev newRenderPipelineStateWithDescriptor:desc error:&error] && error);
    }
    desc.vertexDescriptor = general_layout();
    NSError *error = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
    CHECK(pso && !error);
    if (!pso) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, pso, MTLLoadActionDontCare);
    id<MTLBuffer> buffer = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    [enc setVertexBuffer:buffer offset:0 atIndex:1];
    [enc setVertexBuffer:buffer offset:0 atIndex:4];
    [enc setVertexBuffer:buffer offset:8 atIndex:5];
    [enc setVertexBuffer:buffer offset:16 atIndex:6];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5];
    [enc endEncoding];
    CHECK(!cb.error);
    CHECK_EQ(nvmtl_air_render_capture_validate(capture(cb), NULL, 0), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_draw_record_t draw = {0};
    check_draw_record(cb, 0, &draw);
    CHECK_EQ(draw.vertex_attribute_mask, 0x8007u);
    CHECK_EQ(draw.vertex_layouts[0].format, MTLVertexFormatFloat3);
    CHECK_EQ(draw.vertex_layouts[1].format, MTLVertexFormatHalf2);
    CHECK_EQ(draw.vertex_attributes[1].offset, 12u);
    CHECK_EQ(draw.vertex_layouts[2].step_rate, 2u);
    CHECK_EQ(draw.vertex_attributes[2].required, 12u);
    CHECK_EQ(draw.vertex_attributes[15].required, 4u);
    CHECK_EQ(draw.vertex_input_table[15].stride, 0u);
    CHECK(!nvmtl_air_render_draw_has_native_layout(&draw));
    CHECK_EQ(draw.pm4_dwords, 0u);
}

static void test_bindings(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pso)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, pso, MTLLoadActionDontCare);
    id<MTLBuffer> vertex = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
    [enc setVertexBuffer:vertex offset:0 atIndex:1];
    MTLTextureDescriptor *td = make_tex_desc(64, 32, MTLPixelFormatBGRA8Unorm);
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [dev newTextureWithDescriptor:td];
    id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    CHECK(texture && sampler);
    for (unsigned i = 0; i < sizeof slots / sizeof slots[0]; i++) {
        [enc setFragmentTexture:texture atIndex:slots[i]];
        [enc setVertexTexture:texture atIndex:slots[i]];
        [enc setFragmentSamplerState:sampler atIndex:slots[i]];
        [enc setVertexSamplerState:sampler atIndex:slots[i]];
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    const id<MTLTexture> __unsafe_unretained cleared[] = {nil};
    [enc setFragmentTextures:cleared withRange:NSMakeRange(15, 1)];
    [enc setVertexTexture:nil atIndex:7];
    [enc setFragmentSamplerState:nil atIndex:3];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    CHECK(!cb.error);
    CHECK_EQ(nvmtl_air_render_capture_validate(capture(cb), NULL, 0), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_draw_record_t draw = {0};
    check_draw_record(cb, 0, &draw);
    for (unsigned i = 0; i < sizeof slots / sizeof slots[0]; i++) {
        CHECK_EQ(draw.textures[slots[i]].resource_id, (uint64_t)(uintptr_t)texture);
        CHECK_EQ(draw.vertex_textures[slots[i]].resource_id, draw.textures[slots[i]].resource_id);
    }
    CHECK_EQ(draw.fragment_sampler_mask, 0x8089u);
    CHECK_EQ(draw.vertex_sampler_mask, 0x8089u);
    check_draw_record(cb, 1, &draw);
    CHECK_EQ(draw.textures[15].resource_id, 0u);
    CHECK_EQ(draw.vertex_textures[7].resource_id, 0u);
    CHECK_EQ(draw.fragment_sampler_mask, 0x8081u);
}

/* Use a real sampled fixture's ISA with synthetic multi-slot NVSC reflection.
 * The mock inspects descriptor order and placement; it never runs the shader. */
static id<MTLFunction> compositor_fixture(id<MTLDevice> dev, NSUInteger bindings)
{
    fixture_t fx;
    build_sample_fixture(&fx, 0, 0u, 0, 0);
    NSError *error = nil;
    NVMTLFunction *fn = (NVMTLFunction *)[load_fixture_library(dev, &fx, &error) newFunctionWithName:@"sample_fragment"];
    CHECK(fn && !error);
    if (!fn) return nil;
    NSMutableString *text = [NSMutableString stringWithString:
        @NVMTL_AIR_NVSC_QUARTZCORE_COMPOSITOR "\n"
         "!air.fragment = !{!0}\n!0 = !{ptr @sample_fragment, !1, !2}\n!1 = !{}\n!2 = !{"];
    for (NSUInteger i = 0; i < bindings * 2u; i++)
        [text appendFormat:@"%@!%lu", i ? @", " : @"", (unsigned long)i + 3u];
    [text appendString:@"}\n"];
    for (NSUInteger i = 0; i < bindings; i++) {
        const NSUInteger slot = bindings == 4u ? slots[i] : i;
        [text appendFormat:@"!%lu = !{i32 %lu, !\"air.texture\", !\"air.location_index\", i32 %lu, !\"texture2d<float, sample>\"}\n"
                            "!%lu = !{i32 %lu, !\"air.sampler\", !\"air.location_index\", i32 %lu}\n",
            (unsigned long)(i * 2u + 3u), (unsigned long)(i * 2u), (unsigned long)slot,
            (unsigned long)(i * 2u + 4u), (unsigned long)(i * 2u + 1u), (unsigned long)slot];
    }
    const uint8_t *old = fn->_spirv.bytes;
    uint32_t entry_len, flags;
    uint64_t old_text, isa_len;
    memcpy(&entry_len, old + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, sizeof entry_len);
    memcpy(&old_text, old + NVMTL_AIR_NVSC_OFF_TEXT_LEN, sizeof old_text);
    memcpy(&isa_len, old + NVMTL_AIR_NVSC_OFF_ISA_LEN, sizeof isa_len);
    memcpy(&flags, old + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, sizeof flags);
    const NSUInteger prefix = NVMTL_AIR_NVSC_HEADER_BYTES + entry_len;
    NSData *reflection = [text dataUsingEncoding:NSUTF8StringEncoding];
    const uint64_t text_len = reflection.length;
    NSMutableData *nvsc = [NSMutableData dataWithBytes:old length:prefix];
    flags &= ~((NVMTL_AIR_NVSC_GFX_N_TEXTURES_MASK << NVMTL_AIR_NVSC_GFX_N_TEXTURES_SHIFT) |
               (NVMTL_AIR_NVSC_GFX_N_SAMPLERS_MASK << NVMTL_AIR_NVSC_GFX_N_SAMPLERS_SHIFT));
    flags |= (uint32_t)bindings << NVMTL_AIR_NVSC_GFX_N_TEXTURES_SHIFT;
    flags |= (uint32_t)bindings << NVMTL_AIR_NVSC_GFX_N_SAMPLERS_SHIFT;
    [nvsc replaceBytesInRange:NSMakeRange(NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, sizeof flags) withBytes:&flags];
    [nvsc replaceBytesInRange:NSMakeRange(NVMTL_AIR_NVSC_OFF_TEXT_LEN, sizeof text_len) withBytes:&text_len];
    [nvsc appendData:reflection];
    [nvsc appendBytes:old + prefix + old_text length:(NSUInteger)isa_len];
    fn->_spirv = nvsc;
    return fn;
}

static void test_compositor(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLFunction> vs)
{
    const NSUInteger counts[] = {4, 16};
    for (unsigned run = 0; run < sizeof counts / sizeof counts[0]; run++) @autoreleasepool {
        const NSUInteger count = counts[run];
        id<MTLFunction> fs = compositor_fixture(dev, count);
        NSError *error = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vs, fs) error:&error];
        if (!pso) fprintf(stderr, "compositor pipeline: %s\n", error.localizedDescription.UTF8String);
        CHECK(pso && !error);
        if (!pso) continue;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, pso, MTLLoadActionDontCare);
        id<MTLBuffer> vb = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        [enc setVertexBuffer:vb offset:0 atIndex:1];
        MTLTextureDescriptor *td = make_tex_desc(64, 32, MTLPixelFormatBGRA8Unorm);
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        for (NSUInteger i = 0; i < count; i++) {
            const NSUInteger slot = count == 4u ? slots[i] : i;
            [enc setFragmentTexture:tex atIndex:slot];
            [enc setFragmentSamplerState:sampler atIndex:slot];
        }
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        if (cb.error) fprintf(stderr, "compositor draw: %s\n", cb.error.localizedDescription.UTF8String);
        CHECK(!cb.error);
        nvmtl_air_render_draw_record_t draw = {0};
        check_draw_record(cb, 0u, &draw);
        CHECK_EQ(draw.pipeline.ps.n_textures, count);
        CHECK_EQ(draw.pipeline.ps.n_samplers, count);
        CHECK_EQ(draw.pipeline.ps.texture_mask, count == 4u ? 0x8089u : 0xffffu);
        CHECK(draw.pm4_dwords > 0u);
        uint32_t packed[4];
        CHECK_EQ(nvmtl_g1_exec_encode_sampler_desc(&draw.fragment_samplers[15], packed), NVMTL_G1_EXEC_OK);
        const uint32_t *last = draw.sample_table + (count * 2u - 1u) * 8u;
        CHECK(memcmp(last, packed, sizeof packed) == 0);
        CHECK(last[-8] || last[-7]);
        CHECK_EQ(nvmtl_air_render_capture_validate(capture(cb), NULL, 0u), NVMTL_AIR_RENDER_OK);
    }
}

static void test_limits(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pso)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLTexture> target = make_target(dev, 64, 32, MTLPixelFormatBGRA8Unorm);
    MTLRenderPassDescriptor *desc = make_pass(target, MTLLoadActionDontCare, MTLStoreActionStore);
    id<MTLBuffer> vertex = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
    for (uint32_t pass = 0; pass < NVMTL_AIR_RENDER_MAX_PASSES; pass++) {
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:desc];
        CHECK(enc);
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vertex offset:0 atIndex:1];
        for (uint32_t draw = 0; draw < NVMTL_AIR_RENDER_MAX_DRAWS; draw++)
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        if (pass == NVMTL_AIR_RENDER_MAX_PASSES - 1u) {
            CHECK(!cb.error);
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK([cb.error.localizedDescription containsString:@"capture full"]);
        }
        [enc endEncoding];
    }
    CHECK_EQ(nvmtl_air_render_capture_draw_count(capture(cb)), NVMTL_AIR_RENDER_MAX_PASSES * NVMTL_AIR_RENDER_MAX_DRAWS);
    CHECK_EQ(nvmtl_air_render_capture_validate(capture(cb), NULL, 0), NVMTL_AIR_RENDER_OK);
    CHECK([cb renderCommandEncoderWithDescriptor:desc] == nil);
    CHECK_EQ(nvmtl_air_render_capture_pass_count(capture(cb)), NVMTL_AIR_RENDER_MAX_PASSES);
}

static void test_refusals(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pso)
{
    id<MTLBuffer> index = [dev newBufferWithLength:12 options:MTLResourceStorageModeShared];
    id<MTLBuffer> vertex = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
    for (unsigned i = 0; i < 12u; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, pso, MTLLoadActionDontCare);
        [enc setVertexBuffer:vertex offset:0 atIndex:1];
        switch (i) {
        case 0: case 1: case 2: case 3: case 4:
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:i == 4 ? UINT32_MAX : 3
                indexType:(MTLIndexType)(i == 3 ? 2 : MTLIndexTypeUInt32) indexBuffer:i == 0 ? nil : index
                indexBufferOffset:i == 1 ? 2 : i == 2 ? 4 : 0];
            break;
        case 5: [enc setFragmentTexture:nil atIndex:16]; break;
        case 6: [enc setVertexTexture:nil atIndex:16]; break;
        case 7: [enc setFragmentSamplerState:nil atIndex:16]; break;
        case 8: [enc setCullMode:(MTLCullMode)3]; break;
        case 9: [enc setFrontFacingWinding:(MTLWinding)2]; break;
        case 10: [enc setTriangleFillMode:(MTLTriangleFillMode)2]; break;
        case 11:
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt32
                indexBuffer:index indexBufferOffset:0 instanceCount:2 baseVertex:-1 baseInstance:0];
            break;
        }
        CHECK(cb.error);
        CHECK_EQ(nvmtl_air_render_capture_draw_count(capture(cb)), 0u);
        [enc endEncoding];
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
        gNVMTLMainDevice = dev;
        fixture_t vfx, ffx;
        build_vs(&vfx);
        build_ps(&ffx);
        NSError *error = nil;
        id<MTLFunction> vs = [load_fixture_library(dev, &vfx, &error) newFunctionWithName:@"item327_vs_interp"];
        id<MTLFunction> fs = [load_fixture_library(dev, &ffx, &error) newFunctionWithName:@"item327_ps_interp"];
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vs, fs) error:&error];
        CHECK(pso && !error);
        if (!pso) return 1;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        CHECK(queue);
        @autoreleasepool { test_general_layout(dev, queue, fs); }
        @autoreleasepool { test_bindings(dev, queue, pso); }
        test_compositor(dev, queue, vs);
        @autoreleasepool { test_limits(dev, queue, pso); }
        @autoreleasepool { test_refusals(dev, queue, pso); }
        test_native_draws(dev, pso);
        check_no_forbidden_runtime("strict WindowServer render capture");
        printf("Track G20-C2 %s: %d checks, %u mock draws (%u indexed), %u pass clears\n",
               g_failures ? "FAIL" : "PASS", g_checks, native_draws, native_indexed, native_clears);
    }
    return g_failures ? 1 : 0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asan", action="store_true")
    parser.add_argument("--leaks", action="store_true", help="Check allocations with macOS leaks")
    options = parser.parse_args()
    asan = options.asan
    if asan and options.leaks:
        parser.error("run the macOS leak check separately from AddressSanitizer")
    sanitizer = ["-fsanitize=address", "-fno-omit-frame-pointer"] if asan else []
    cc = os.environ.get("CC", "clang")
    config = integration.ROOT / "tools/item328_native_standalone/strict_config.h"
    with tempfile.TemporaryDirectory(prefix="track-g20c2-") as directory:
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
        test = work / "render_caps.m"
        test.write_text(HARNESS)
        common = [cc, "-arch", "x86_64", "-O1", *sanitizer, "-Isrc/nmplugin", "-Itests"]
        standalone = ["-DNVMTL_NATIVE_STANDALONE=1", "-include", config]
        objc = [*common, "-fobjc-arc", "-Wno-protocol", "-Wno-incomplete-implementation"]
        driver_obj = work / "driver.o"
        checked([*objc, *standalone, "-DITEM327_WP_D_INTEGRATION=1", "-c", driver, "-o", driver_obj])
        objects = sorted(p for p in (artifact / "objects").glob("*.o") if p.name != "NVMTLDevice.o")
        if asan:
            for unit in ("nvmtl_air_render_capture", "nvmtl_native_submit_bridge", "nvmtl_native_cmdsched", "nvmtl_native_device"):
                obj = artifact / "objects" / f"{unit}.o"
                checked([*common, *standalone, "-std=c11", "-c", integration.SRC / f"{unit}.c", "-o", obj])
        binary = work / "render_caps"
        checked([*objc, test, driver_obj, *objects, "-framework", "CoreFoundation", "-framework", "Foundation",
                 "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal", "-lc++", "-o", binary])
        print(f"Compiler: {mode}")
        run = [binary, compiler]
        if options.leaks:
            run = ["/usr/bin/leaks", "--atExit", "--", *run]
        result = checked(run, env={**env, "ASAN_OPTIONS": "detect_leaks=0"})
        print(result, end="")
        if "Track G20-C2 PASS" not in result:
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
