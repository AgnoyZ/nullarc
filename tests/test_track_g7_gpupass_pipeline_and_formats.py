#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise strict CoreDisplay pipelines on a mock native transport."""

import os
from pathlib import Path
import sys
import tempfile

import test_item327_objc_integration as integration


HARNESS = r'''
#define main item327_main
#include "test_item327_objc_strict_render.m"
#undef main

typedef struct {
    MTLPixelFormat format;
    uint32_t bpp, cb_info;
} g7_format;

static const g7_format formats[] = {
    {MTLPixelFormatBGRA8Unorm,      4u, 0x2880au},
    {MTLPixelFormatBGRA8Unorm_sRGB, 4u, 0x28e0au},
    {MTLPixelFormatRGBA8Unorm,      4u, 0x2800au},
    {MTLPixelFormatRGBA8Unorm_sRGB, 4u, 0x2860au},
    {MTLPixelFormatBGR10A2Unorm,    4u, 0x28809u},
    {MTLPixelFormatRGB10A2Unorm,    4u, 0x28009u},
    {MTLPixelFormatRGBA16Float,     8u, 0x2070cu},
};

static struct {
    uint64_t target, vertices[3], fragments[6], textures[2];
    uint32_t cb_info, pitch_pixels, fragment_count;
} expected;
static unsigned g7_submissions;

static void check_g7_table(nvmtl_native_mock_transport *mock, uint64_t va)
{
    const nvmtl_native_mock_bo *table = nvmtl_native_mock_find_bo_va(mock, va);
    CHECK(table && table->cpu_ptr && table->size >= 128u && !(va & 63u));
    if (!table || !table->cpu_ptr || table->size < 128u) return;
    CHECK(nvmtl_native_mock_find_bo_va(mock, expected.textures[0]));
    CHECK(nvmtl_native_mock_find_bo_va(mock, expected.textures[1]));
    const nvmtl_gfx11_tex2d_linear_desc source = {
        expected.textures[0], 256u * 8u, NVMTL_GFX11_TEX_FMT_BGRA8_UNORM, 16u, 8u, 256u,
    };
    uint32_t descriptors[32] = {0};
    CHECK_EQ(nvmtl_pm4_write_gfx11_tex2d_linear(&source, descriptors), 0);
    /* R32_FLOAT, width 16384, height 1, 1D_ARRAY, last slice 2.
     * Channels (X,0,0,1), SW_LINEAR, base mip/slice 0, no compression. */
    descriptors[8] = (uint32_t)(expected.textures[1] >> 8u);
    descriptors[9] = (uint32_t)(expected.textures[1] >> 40u) | (22u << 20u) | (3u << 30u);
    descriptors[10] = 4095u;
    descriptors[11] = 0xc0000204u;
    descriptors[12] = 2u;
    descriptors[13] = 0x00400000u;
    const nvmtl_g1_sampler_desc sampler = {
        .min_filter = NVMTL_G1_FILTER_LINEAR, .mag_filter = NVMTL_G1_FILTER_NEAREST,
        .address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE, .address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE,
        .max_anisotropy = 1u,
    };
    CHECK_EQ(nvmtl_g1_exec_encode_sampler_desc(&sampler, descriptors + 16u), NVMTL_G1_EXEC_OK);
    CHECK(memcmp(table->cpu_ptr, descriptors, sizeof descriptors) == 0);
}

static int g7_submit(void *ctx, nvmtl_native_queue_kind kind, uint64_t ib_va,
                     uint32_t words, uint64_t fence_va, uint64_t seq, uint64_t *out)
{
    nvmtl_native_mock_transport *mock = ctx;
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
    CHECK(pm4 && kind == NVMTL_NATIVE_QUEUE_GFX);
    if (!pm4) return NVMTL_NATIVE_ERR_INVALID;
    uint32_t cb = 0, spi = 0, pitch = 0, topology = 0, draws = 0, vs_seen = 0, ps_seen = 0;
    uint64_t target = 0;
    for (uint32_t i = 0; i < words;) {
        if ((pm4[i] >> 30u) != 3u) { i++; continue; }
        const uint32_t n = ((pm4[i] >> 16u) & 0x3fffu) + 2u;
        CHECK(n <= words - i);
        if (n > words - i) return NVMTL_NATIVE_ERR_INVALID;
        const uint32_t opcode = (pm4[i] >> 8u) & 0xffu;
        const uint32_t start = pm4[i + 1u];
        if (opcode == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
            for (uint32_t j = 0; j < n - 2u; j++) {
                const uint32_t value = pm4[i + 2u + j];
                const uint32_t reg = start + j;
                if (reg == NVMTL_GFX11_CTX_IDX(0x028c70u)) cb = value;
                if (reg == NVMTL_GFX11_CTX_IDX(0x028714u)) spi = value;
                if (reg == NVMTL_GFX11_CTX_IDX(0x028ec0u)) pitch = ((value >> 14u) & 0x3fffu) + 1u;
                if (reg == NVMTL_GFX11_CTX_IDX(0x028c60u)) target |= (uint64_t)value << 8u;
                if (reg == NVMTL_GFX11_CTX_IDX(0x028e40u)) target |= (uint64_t)value << 40u;
            }
        }
        if (opcode == NVMTL_GFX11_PKT3_SET_SH_REG && start == NVMTL_GFX11_SH_IDX(0xb230u)) {
            CHECK_EQ(n, 12u);
            if (n == 12u) {
                for (uint32_t j = 0; j < 3u; j++)
                    CHECK_EQ(pm4_address(pm4 + i + 2u + j * 2u), expected.vertices[j]);
                vs_seen++;
            }
        }
        if (opcode == NVMTL_GFX11_PKT3_SET_SH_REG && start == NVMTL_GFX11_SH_IDX(0xb030u)) {
            CHECK_EQ(n, 4u + expected.fragment_count * 2u);
            if (n == 4u + expected.fragment_count * 2u) {
                for (uint32_t j = 0; j < expected.fragment_count; j++) {
                    const uint64_t va = pm4_address(pm4 + i + 2u + j * 2u);
                    const nvmtl_native_mock_bo *bo = nvmtl_native_mock_find_bo_va(mock, va);
                    CHECK_EQ(va, expected.fragments[j]);
                    CHECK(bo && bo->cpu_ptr && *(const uint8_t *)bo->cpu_ptr == 0x40u + j);
                }
                check_g7_table(mock, pm4_address(pm4 + i + 2u + expected.fragment_count * 2u));
                ps_seen++;
            }
        }
        if (opcode == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX && n == 3u &&
            start == (NVMTL_GFX11_UCFG_IDX(NVMTL_R_030908_VGT_PRIMITIVE_TYPE) | (1u << 28u)))
            topology = pm4[i + 2u];
        if (opcode == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
            CHECK_EQ(n, 3u);
            CHECK_EQ(pm4[i + 1u], 4u);
            CHECK_EQ(topology, NVMTL_G1_V_008958_DI_PT_TRISTRIP);
            CHECK_EQ(cb, expected.cb_info);
            CHECK_EQ(spi, 4u);
            CHECK_EQ(target, expected.target);
            CHECK_EQ(pitch, expected.pitch_pixels);
            CHECK_EQ(vs_seen, 1u);
            CHECK_EQ(ps_seen, 1u);
            draws++;
        }
        i += n;
    }
    CHECK_EQ(draws, 1u);
    g7_submissions++;
    return nvmtl_native_mock_ops(mock).submit_ib(ctx, kind, ib_va, words, fence_va, seq, out);
}

static uint64_t g7_texture_va(id<MTLTexture> texture)
{
    nvmtl_native_resource_info info = {0};
    CHECK(texture && nvmtl_native_resource_get(((NVMTLTexture *)texture)->_strictResource, &info) == 0);
    return info.gpu_va;
}

typedef enum { COMPLETE, NO_SOURCE, NO_LUT, NO_SAMPLER, NO_BUFFER, WRONG_LUT } g7_binding_case;

static void g7_draw(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock,
                    id<MTLRenderPipelineState> pipeline, const g7_format *format, BOOL full,
                    g7_binding_case binding_case)
{
    const uint32_t live = mock->live_bos;
    const uint64_t submits = mock->total_submits;
    @autoreleasepool {
        memset(&expected, 0, sizeof expected);
        MTLTextureDescriptor *rt = make_tex_desc(65u, 8u, format->format);
        id<MTLTexture> target = [dev newTextureWithDescriptor:rt];
        expected.target = g7_texture_va(target);
        expected.cb_info = format->cb_info;
        const uint32_t pitch = (65u * format->bpp + 255u) & ~255u;
        expected.pitch_pixels = pitch / format->bpp;
        if (!target) return;
        CHECK_EQ(((NVMTLTexture *)target)->_strictPitch, pitch);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        CHECK(enc && !cb.error);
        if (!enc) return;
        [enc setRenderPipelineState:pipeline];

        const size_t vertex_lengths[] = {48u, 48u, 64u};
        const uint8_t vertex_bytes[64] = {0};
        for (uint32_t i = 0; i < 3u; i++) {
            [enc setVertexBytes:vertex_bytes length:vertex_lengths[i] atIndex:i];
            expected.vertices[i] = buffer_va(((NVMTLRenderCommandEncoder *)enc)->_vbufAt[i]);
        }
        const size_t spans[] = {4u, 84u, 64u, 4u, 4u, 64u};
        expected.fragment_count = full ? 6u : 2u;
        for (uint32_t i = 0; i < expected.fragment_count; i++) {
            const uint32_t slot = full ? i : i + 3u;
            if (binding_case == NO_BUFFER && slot == 4u) continue;
            uint8_t bytes[84];
            memset(bytes, 0x40u + i, sizeof bytes);
            [enc setFragmentBytes:bytes length:spans[slot] atIndex:slot];
            expected.fragments[i] = buffer_va(((NVMTLRenderCommandEncoder *)enc)->_fbufAt[slot]);
        }
        MTLTextureDescriptor *source_desc = make_tex_desc(16u, 8u, MTLPixelFormatBGRA8Unorm);
        source_desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> source = [dev newTextureWithDescriptor:source_desc];
        expected.textures[0] = g7_texture_va(source);
        if (binding_case != NO_SOURCE) [enc setFragmentTexture:source atIndex:0];

        MTLTextureDescriptor *lut_desc = [MTLTextureDescriptor new];
        lut_desc.textureType = MTLTextureType1DArray;
        lut_desc.width = 16384u;
        lut_desc.arrayLength = binding_case == WRONG_LUT ? 1u : 3u;
        lut_desc.pixelFormat = MTLPixelFormatR32Float;
        lut_desc.storageMode = MTLStorageModeManaged;
        lut_desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> lut = [dev newTextureWithDescriptor:lut_desc];
        expected.textures[1] = g7_texture_va(lut);
        if (!lut) return;
        CHECK_EQ(((NVMTLTexture *)lut)->_strictPitch, 65536u);
        if (binding_case != NO_LUT) [enc setFragmentTexture:lut atIndex:1];

        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:sd];
        CHECK(sampler);
        if (binding_case != NO_SAMPLER) [enc setFragmentSamplerState:sampler atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        nvmtl_air_render_capture_t *capture = ((NVMTLCommandBuffer *)cb)->_strictRenderCapture;
        if (binding_case == COMPLETE) {
            CHECK(!cb.error);
            nvmtl_air_render_draw_record_t draw = {0};
            CHECK_EQ(nvmtl_air_render_capture_draw_record(capture, 0u, &draw), NVMTL_AIR_RENDER_OK);
            CHECK_EQ(draw.pipeline.ps.desc_table_sgpr_offset, 2u * expected.fragment_count);
            CHECK_EQ(draw.pipeline.ps.user_sgprs, 2u * (expected.fragment_count + 1u));
            CHECK_EQ(draw.pipeline.ps.scratch_bytes_per_wave, 512u);
            CHECK_EQ(draw.fragment_buffer_count, expected.fragment_count);
            CHECK_EQ(draw.textures[1].base, expected.textures[1]);
            CHECK_EQ(draw.sample_table[11], 0xc0000204u);
            CHECK_EQ(draw.sample_table[12], 2u);
        } else {
            NSString *messages[] = {@"", @"T0 is unbound", @"T1 is unbound", @"S0 is unbound",
                                    @"Metal binding 4", @"T1 binding refused"};
            CHECK(cb.error && [cb.error.localizedDescription containsString:messages[binding_case]]);
            CHECK_EQ(nvmtl_air_render_capture_draw_count(capture), 0u);
        }
        [enc endEncoding];
        table_commit(cb, binding_case == COMPLETE ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        CHECK_EQ(mock->total_submits, submits + (binding_case == COMPLETE));
    }
    CHECK_EQ(mock->live_bos, live);
}

static void g7_refuse_nvsc(NVMTLFunction *vertex, NVMTLFunction *fragment, size_t offset, uint8_t value)
{
    NSMutableData *bad = [fragment->_spirv mutableCopy];
    CHECK(offset < bad.length);
    if (offset >= bad.length) return;
    ((uint8_t *)bad.mutableBytes)[offset] = value;
    nvmtl_air_render_pipeline_t *pipeline = NULL;
    char reason[256];
    CHECK_EQ(nvmtl_air_render_pipeline_create(vertex->_spirv.bytes, vertex->_spirv.length,
        bad.bytes, bad.length, &pipeline, reason, sizeof reason), NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
    CHECK(!pipeline && strstr(reason, "stage=fragment") && strstr(reason, "ABI=") && strstr(reason, "buffers=6") &&
          strstr(reason, "textures=2") && strstr(reason, "samplers=1"));
    nvmtl_air_render_pipeline_destroy(pipeline);
}

static void g7_run(id dev, nvmtl_native_mock_transport *mock)
{
    NSData *metallib = [NSData dataWithContentsOfFile:
        @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib"];
    CHECK(metallib);
    if (!metallib) return;
    NSError *error = nil;
    dispatch_data_t data = dispatch_data_create(metallib.bytes, metallib.length,
        dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> lib = [dev newLibraryWithData:data error:&error];
    id<MTLFunction> vertex = [lib newFunctionWithName:@"ViewportToNDC"];
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    CHECK(vertex && queue && ((NVMTLCommandQueue *)queue)->_strictSubmitQueue && !error);
    if (!vertex || !queue) return;
    const uint32_t masks[][2] = {{0u,0u}, {4u,0u}, {8u,0u}, {31u,31u}};
    for (unsigned m = 0; m < 4u; m++) {
        MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
        [values setConstantValue:&masks[m][0] type:MTLDataTypeUInt atIndex:0];
        [values setConstantValue:&masks[m][1] type:MTLDataTypeUInt atIndex:1];
        id<MTLFunction> fragment = [lib newFunctionWithName:@"GPUPass" constantValues:values error:&error];
        CHECK(fragment && !error);
        if (!fragment) return;
        for (unsigned f = 0; f < sizeof formats / sizeof formats[0]; f++) {
            MTLRenderPipelineDescriptor *desc = make_pipe_desc(vertex, fragment);
            desc.colorAttachments[0].pixelFormat = formats[f].format;
            id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
            if (!pipeline) fprintf(stderr, "{%u,%u} pixelFormat=%lu %s\n", masks[m][0], masks[m][1],
                                   (unsigned long)formats[f].format, error.localizedDescription.UTF8String);
            CHECK(pipeline && !error);
            if (!pipeline) return;
            if (m == 1u || m == 3u)
                g7_draw(dev, queue, mock, pipeline, &formats[f], m == 3u, COMPLETE);
            if (m == 3u && f == 0u)
                for (g7_binding_case c = NO_SOURCE; c <= WRONG_LUT; c++)
                    g7_draw(dev, queue, mock, pipeline, &formats[f], YES, c);
        }
        if (m != 3u) continue;
        const MTLPixelFormat refused[] = {MTLPixelFormatInvalid, MTLPixelFormatBC1_RGBA, MTLPixelFormatStencil8,
            MTLPixelFormatRGBA16Unorm, MTLPixelFormatBGRA10_XR, MTLPixelFormatBGRA10_XR_sRGB,
            MTLPixelFormatBGR10_XR, MTLPixelFormatBGR10_XR_sRGB};
        for (unsigned i = 0; i < sizeof refused / sizeof refused[0]; i++) {
            MTLRenderPipelineDescriptor *desc = make_pipe_desc(vertex, fragment);
            desc.colorAttachments[0].pixelFormat = refused[i];
            NSString *diagnostic = [NSString stringWithFormat:@"pixelFormat=%lu", (unsigned long)refused[i]];
            CHECK(![dev newRenderPipelineStateWithDescriptor:desc error:&error]);
            CHECK(error && [error.localizedDescription containsString:diagnostic]);
        }
        g7_refuse_nvsc((NVMTLFunction *)vertex, (NVMTLFunction *)fragment, NVMTL_AIR_NVSC_OFF_ARG_ABI, 99u);
        g7_refuse_nvsc((NVMTLFunction *)vertex, (NVMTLFunction *)fragment, NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR, 0u);
        g7_refuse_nvsc((NVMTLFunction *)vertex, (NVMTLFunction *)fragment, NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE + 4u, 80u);
    }
}

int main(int argc, char **argv)
{
    const int baseline = item327_main(argc, argv);
    if (baseline != 0 || argc != 4 || strcmp(argv[3], "real") != 0) return baseline;
    id dev = gNVMTLMainDevice;
    nvmtl_native_mock_transport *mock = NULL;
    nvmtl_strict_device_ctx_t *ctx = wp_d_create_render_context(&mock, g7_submit);
    Ivar ivar = class_getInstanceVariable([dev class], "_strictNativeCtx");
    CHECK(ctx && mock && ivar);
    if (!ctx || !mock || !ivar) { nvmtl_strict_device_ctx_destroy(ctx); return 1; }
    void *slot = (uint8_t *)(__bridge void *)dev + ivar_getOffset(ivar);
    memcpy(slot, &ctx, sizeof ctx);
    @autoreleasepool { g7_run(dev, mock); }
    CHECK_EQ(g7_submissions, 14u);
    CHECK_EQ(mock->live_bos, 0u);
    nvmtl_strict_device_ctx_destroy(ctx);
    memset(slot, 0, sizeof ctx);
    check_no_forbidden_runtime("Track G7 mixed-resource draws");
    printf("EVIDENCE_OBJC_RENDER track_g7=%s pipelines=28 mixed_submissions=%u live_bos=%u spawn=%d\n",
           g_failures ? "FAIL" : "PASS", g7_submissions, mock->live_bos, atomic_load(&g_spawn_calls));
    return g_failures ? 1 : 0;
}
'''


def main() -> int:
    if sys.argv[1:] == []:
        for mode in ("--normal", "--asan"):
            result = integration.run([sys.executable, __file__, mode], timeout=600)
            print(result.stdout, end="")
            if result.returncode:
                return result.returncode
        return 0
    if sys.argv[1:] not in (["--normal"], ["--asan"]):
        integration.fail("usage: test_track_g7_gpupass_pipeline_and_formats.py [--normal|--asan]")
        return 2
    if not integration.vulkan_headers_dir() or not (
        os.environ.get("ITEM327_NIR_DYLIB") or os.environ.get("MESA_DIR")
    ):
        integration.fail("Track G7 requires Vulkan headers for the shared build and the real Mesa compiler")
        return 1
    if sys.argv[1] == "--normal":
        sys.argv.pop()
    with tempfile.TemporaryDirectory(prefix="track-g7-") as directory:
        integration.TEST_M = Path(directory) / "track_g7.m"
        integration.TEST_M.write_text(HARNESS, encoding="utf-8")
        return integration.main()


if __name__ == "__main__":
    raise SystemExit(main())
