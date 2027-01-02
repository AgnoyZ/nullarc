// SPDX-License-Identifier: MIT
#define main item327_main
#include "test_item327_objc_strict_render.m"
#undef main
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_native_render_g2.h"
#include "nvmtl_pm4_gfx11_render_ext.h"

static unsigned compositor_submits;
static uint32_t expected_count;
static uint32_t expected_targets, expected_exports;
static const MTLPixelFormat formats[] = { MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm_sRGB,
                                         MTLPixelFormatRGBA16Float };

static NVMTLFunction *compile_fixture(const char *path, uint32_t stage, const char *entry)
{
    NSData *air = [NSData dataWithContentsOfFile:@(path)];
    nullarc_air_nir_fc_spec_t spec = {0};
    spec.data_type = NULLARC_AIR_NIR_FC_TYPE_UINT8;
    spec.byte_size = 1u;
    spec.value[0] = 1u;
    nvmtl_air_strict_compile_result_t result = {0};
    const int rc = nvmtl_air_strict_compile_expected_fc(air.bytes, air.length, stage, entry,
        NULL, 0u, &spec, 1u, NULL, &result);
    if (rc != 0) fprintf(stderr, "compile %s: %d (decode %d, block %u record %u offset %zu, guard %u) %s\n", entry, rc,
        result.text.diag.decode_status, result.text.diag.decode_block_id, result.text.diag.decode_record_code,
        result.text.diag.decode_byte_offset, result.text.diag.guard_reason, result.native_error);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    uint8_t *blob = NULL;
    size_t size = 0u;
    NVMTLFunction *function = nil;
    if (!rc && nvmtl_air_strict_compile_serialize(&result, &blob, &size) == 0) {
        function = [NVMTLFunction new];
        function->_spirv = [NSData dataWithBytes:blob length:size];
        function->_fname = @(entry);
        function->_stage = stage == NVMTL_AIR_NVSC_STAGE_VERTEX ? @"vertex" : @"fragment";
    }
    CHECK(function);
    free(blob);
    nvmtl_air_strict_compile_result_free(&result);
    return function;
}

static void reject_blob(NSData *vertex, NSData *fragment)
{
    nvmtl_air_render_pipeline_t *pipeline = NULL;
    CHECK(nvmtl_air_render_pipeline_create(vertex.bytes, vertex.length, fragment.bytes, fragment.length,
                                           &pipeline, NULL, 0u) < 0);
    CHECK(!pipeline);
    nvmtl_air_render_pipeline_destroy(pipeline);
}

static void corrupt_headers(NSData *vertex, NSData *fragment)
{
    reject_blob(vertex, [fragment subdataWithRange:NSMakeRange(0, fragment.length - 1u)]);
    const uint32_t edits[][2] = {
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MAGIC, 0u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_VERSION, 2u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_COUNT, 0u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_COLOR_COUNT, 9u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_COUNT, 17u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_SAMP_COUNT, 17u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_TEX_MASK, 0x18u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_BLEND_FLAGS, 1u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_MASK_FLAGS, 2u},
        {NVMTL_AIR_NVSC_COMPOSITOR_EXT_OFF_RESERVED, 1u},
    };
    for (uint32_t i = 0; i < sizeof edits / sizeof edits[0]; i++) {
        NSMutableData *bad = [fragment mutableCopy];
        nvmtl_air_nvsc_store32((uint8_t *)bad.mutableBytes + bad.length - 64u + edits[i][0], edits[i][1]);
        reject_blob(vertex, bad);
    }
    NSMutableData *bad = [fragment mutableCopy];
    nvmtl_air_nvsc_store32((uint8_t *)bad.mutableBytes + NVMTL_AIR_NVSC_OFF_STAGE, NVMTL_AIR_NVSC_STAGE_VERTEX);
    reject_blob(vertex, bad);
    bad = [vertex mutableCopy];
    nvmtl_air_nvsc_store32((uint8_t *)bad.mutableBytes + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 17u);
    reject_blob(bad, fragment);
    bad = [vertex mutableCopy];
    nvmtl_air_nvsc_store32((uint8_t *)bad.mutableBytes + NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE, (1u << 20u) + 256u);
    reject_blob(bad, fragment);
}

static void inspect_packets(const uint32_t *ib, uint32_t words, unsigned clears)
{
    uint32_t cb_slots = 0u, blend_slots = 0u, shader_mask = 0u, target_mask = 0u, exports = 0u;
    unsigned indexed = 0u, autos = 0u;
    for (uint32_t pos = 0; pos < words;) {
        const uint32_t h = ib[pos], op = (h >> 8u) & 255u, count = (h >> 16u) & 0x3FFFu;
        const uint32_t len = op == NVMTL_GFX11_PKT3_NOP && count == 0x3FFFu ? 1u : count + 2u;
        CHECK((h >> 30u) == 3u && len <= words - pos);
        if (len > words - pos) return;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && len >= 3u) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + 4u * ib[pos + 1u];
            const uint32_t value = ib[pos + 2u];
            for (uint32_t i = 0u; i < expected_count; i++) {
                if (base == NVMTL_G2_CB_COLOR_BASE(i) && value) cb_slots |= 1u << i;
                if (base == NVMTL_G2_CB_BLEND_CONTROL(i) && value) blend_slots |= 1u << i;
            }
            if (base == NVMTL_R_02823C_CB_SHADER_MASK) shader_mask = value;
            if (base == NVMTL_R_028238_CB_TARGET_MASK) target_mask = value;
            if (base == NVMTL_R_028714_SPI_SHADER_COL_FORMAT) exports = value;
        }
        if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) autos++;
        if (op == NVMTL_EXT_PKT3_DRAW_INDEX_2) {
            indexed++;
            CHECK_EQ(len, 6u);
            CHECK_EQ(ib[pos + 4u], 3u);
            CHECK_EQ(shader_mask, expected_count == 8u ? UINT32_MAX : 0xFFFu);
            CHECK_EQ(target_mask, expected_targets);
            CHECK_EQ(exports, expected_exports);
        }
        pos += len;
    }
    CHECK_EQ(cb_slots, (1u << expected_count) - 1u);
    CHECK_EQ(blend_slots, 2u);
    CHECK_EQ(indexed, 1u);
    CHECK_EQ(autos, clears);
}

static int observe(void *ctx, nvmtl_native_queue_kind queue, uint64_t va, uint32_t words,
                   uint64_t fence, uint64_t seq, uint64_t *out)
{
    nvmtl_native_mock_transport *mock = ctx;
    const nvmtl_native_mock_bo *bo = NULL;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        const nvmtl_native_mock_bo *candidate = &mock->bos[i];
        if (candidate->live && va >= candidate->gpu_va && va - candidate->gpu_va < candidate->size &&
            (uint64_t)words * sizeof(uint32_t) <= candidate->size - (va - candidate->gpu_va)) {
            bo = candidate;
            break;
        }
    }
    CHECK(bo && bo->cpu_ptr && queue == NVMTL_NATIVE_QUEUE_GFX);
    if (bo && bo->cpu_ptr) {
        const uint32_t *ib = (const uint32_t *)((const uint8_t *)bo->cpu_ptr + (va - bo->gpu_va));
        inspect_packets(ib, words, 2u);
    }
    compositor_submits++;
    return nvmtl_native_mock_ops(mock).submit_ib(ctx, queue, va, words, fence, seq, out);
}

static void exercise(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                     NVMTLFunction *vs, NVMTLFunction *fs, uint32_t count)
{
    expected_count = count;
    expected_exports = count == 8u ? 0x44444444u : 0x444u;
    expected_targets = count == 8u ? 0xFFFFFF1Fu : 0xF1Fu;
    NSError *error = nil;
    MTLRenderPipelineDescriptor *descriptor = make_pipe_desc(vs, fs);
    descriptor.vertexDescriptor = [MTLVertexDescriptor new];
    descriptor.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat4;
    descriptor.vertexDescriptor.attributes[0].bufferIndex = 2;
    descriptor.vertexDescriptor.layouts[2].stride = 16;
    descriptor.vertexDescriptor.layouts[2].stepRate = 1;
    descriptor.vertexDescriptor.layouts[2].stepFunction = MTLVertexStepFunctionPerVertex;
    for (uint32_t i = 0u; i < count; i++) descriptor.colorAttachments[i].pixelFormat = formats[i % 3u];
    descriptor.colorAttachments[1].writeMask = MTLColorWriteMaskRed;
    descriptor.colorAttachments[1].blendingEnabled = YES;
    descriptor.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    descriptor.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    NVMTLRenderPipelineState *pipe = (NVMTLRenderPipelineState *)[dev newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!pipe) fprintf(stderr, "pipeline: %s\n", error.localizedDescription.UTF8String);
    CHECK(pipe && !error);
    if (!pipe) return;
    nvmtl_air_render_pipeline_info_t info = {0};
    CHECK_EQ(nvmtl_air_render_pipeline_info(pipe->_strictPipeline, &info), 0);
    CHECK_EQ(info.vs.nvsc_version, 2u);
    CHECK_EQ(info.vs.num_outputs, 13u);
    CHECK_EQ(info.ps.nvsc_version, 3u);
    CHECK_EQ(info.ps.color_attachment_count, count);
    CHECK_EQ(info.ps.texture_mask, (1u << 3u) | (1u << 15u));
    CHECK_EQ(info.ps.sampler_mask, (1u << 1u) | (1u << 7u));

    id<MTLTexture> target = make_target(dev, 64, 32, formats[0]);
    id<MTLCommandBuffer> missing = [queue commandBuffer];
    id<MTLRenderCommandEncoder> incomplete = [missing renderCommandEncoderWithDescriptor:
        make_pass(target, MTLLoadActionLoad, MTLStoreActionStore)];
    CHECK(incomplete);
    [incomplete setRenderPipelineState:pipe];
    CHECK([missing.error.localizedDescription containsString:@"differs from pipeline mask"]);
    [incomplete endEncoding];

    MTLRenderPassDescriptor *pass = make_pass(target, MTLLoadActionClear, MTLStoreActionStore);
    for (uint32_t i = 1u; i < count; i++) {
        pass.colorAttachments[i].texture = make_target(dev, 64, 32, formats[i % 3u]);
        pass.colorAttachments[i].storeAction = i == 1u ? MTLStoreActionDontCare : MTLStoreActionStore;
        pass.colorAttachments[i].loadAction = i == 1u ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.colorAttachments[i].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    CHECK(enc);
    [enc setRenderPipelineState:pipe];
    [enc setVertexBuffer:[dev newBufferWithLength:256 options:MTLResourceStorageModeShared]
                  offset:0 atIndex:info.vs.buffer_binding[0]];
    [enc setVertexBuffer:[dev newBufferWithLength:256 options:MTLResourceStorageModeShared] offset:0 atIndex:2];
    MTLTextureDescriptor *td = make_tex_desc(64, 32, formats[0]);
    td.usage = MTLTextureUsageShaderRead;
    [enc setFragmentTexture:[dev newTextureWithDescriptor:td] atIndex:3];
    [enc setFragmentTexture:[dev newTextureWithDescriptor:td] atIndex:15];
    id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    [enc setFragmentSamplerState:sampler atIndex:1];
    [enc setFragmentSamplerState:sampler atIndex:7];
    const uint16_t indices[] = {0, 1, 2};
    id<MTLBuffer> index = [dev newBufferWithLength:sizeof indices options:MTLResourceStorageModeShared];
    CHECK(index.contents);
    if (index.contents) memcpy(index.contents, indices, sizeof indices);
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                   indexBuffer:index indexBufferOffset:0];
    [enc endEncoding];
    if (cb.error) fprintf(stderr, "encode: %s\n", cb.error.localizedDescription.UTF8String);
    CHECK(!cb.error);
    nvmtl_air_render_capture_t *capture = ((NVMTLCommandBuffer *)cb)->_strictRenderCapture;
    char why[256];
    int rc = nvmtl_air_render_capture_validate(capture, why, sizeof why);
    if (rc) fprintf(stderr, "validate: %d %s\n", rc, why);
    CHECK_EQ(rc, 0);
    nvmtl_air_render_draw_record_t draw = {0};
    CHECK_EQ(nvmtl_air_render_capture_draw_record(capture, 0u, &draw), 0);
    CHECK_EQ(draw.target_mask, (1u << count) - 1u);
    CHECK_EQ(draw.targets[1].clear_color[2], 0.75f);
    CHECK_EQ(draw.targets[1].store_action, NVMTL_AIR_RENDER_STORE_DONT_CARE);
    CHECK_EQ(draw.targets[2].load_action, NVMTL_AIR_RENDER_LOAD_LOAD);
    CHECK_EQ(draw.fragment_sampler_mask, info.ps.sampler_mask);
    CHECK_EQ(draw.g1_draws_emitted, 3u);
    inspect_packets(draw.pm4_ib, draw.pm4_dwords, 2u);
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) fprintf(stderr, "%u-target submission: %s\n", count, cb.error.localizedDescription.UTF8String);
    CHECK_EQ(cb.status, MTLCommandBufferStatusCompleted);
}

int main(int argc, char **argv)
{
    if (argc != 5) return 2;
    setenv("NVMTL_AIR_STRICT", "1", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", argv[1], 1);
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    @autoreleasepool {
        id<MTLDevice> dev = [NSClassFromString(@"NVMTLDevice") alloc];
        gNVMTLMainDevice = dev;
        NVMTLFunction *vs = compile_fixture(argv[2], NVMTL_AIR_NVSC_STAGE_VERTEX, "g20d1_vertex");
        NVMTLFunction *fs3 = compile_fixture(argv[3], NVMTL_AIR_NVSC_STAGE_FRAGMENT, "fixed_frag_lpf_cpf");
        NVMTLFunction *fs8 = compile_fixture(argv[4], NVMTL_AIR_NVSC_STAGE_FRAGMENT, "fixed_frag_lpf_cpf");
        if (!vs || !fs3 || !fs8) return 1;
        corrupt_headers(vs->_spirv, fs3->_spirv);
        fixture_t vfx, ffx;
        build_vs(&vfx);
        build_ps(&ffx);
        NSError *error = nil;
        id<MTLFunction> legacy_vs = [load_fixture_library(dev, &vfx, &error) newFunctionWithName:@"item327_vs_interp"];
        id<MTLFunction> legacy_fs = [load_fixture_library(dev, &ffx, &error) newFunctionWithName:@"item327_ps_interp"];
        CHECK([dev newRenderPipelineStateWithDescriptor:make_pipe_desc(legacy_vs, legacy_fs) error:&error]);
        CHECK(!error);
        nvmtl_native_mock_transport *mock = NULL;
        nvmtl_strict_device_ctx_t *ctx = wp_d_create_render_context(&mock, observe);
        Ivar ivar = class_getInstanceVariable([dev class], "_strictNativeCtx");
        CHECK(ctx && mock && ivar);
        if (!ctx || !mock || !ivar) { nvmtl_strict_device_ctx_destroy(ctx); return 1; }
        void *slot = (uint8_t *)(__bridge void *)dev + ivar_getOffset(ivar);
        memcpy(slot, &ctx, sizeof ctx);
        @autoreleasepool {
            id<MTLCommandQueue> queue = [dev newCommandQueue];
            @autoreleasepool { exercise(dev, queue, vs, fs3, 3u); }
            @autoreleasepool { exercise(dev, queue, vs, fs8, 8u); }
        }
        CHECK_EQ(compositor_submits, 2u);
        CHECK_EQ(mock->live_bos, 0u);
        memset(slot, 0, sizeof ctx);
        nvmtl_strict_device_ctx_destroy(ctx);
        check_no_forbidden_runtime("strict compositor closure");
    }
    printf("Track G20-C3 %s: %d checks, %u mock submissions\n", g_failures ? "FAIL" : "PASS", g_checks, compositor_submits);
    return g_failures ? 1 : 0;
}
