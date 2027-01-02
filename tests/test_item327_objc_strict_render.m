/*
 * NullArc - Item 327 macOS CPU-only production Objective-C interpolated-color render integration test.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Executes the real production Objective-C methods compiled from the
 * NVMTLDevice.m umbrella translation unit in strict NVMTL_AIR_STRICT=1 mode:
 * library loading, guarded interpolated vertex-color VS + perspective-center PS function creation,
 * strict render PSO creation, host-backed strict render texture creation,
 * strict vertex buffer binding (Metal index 1, 32-byte interleaved stride), render pass encoder,
 * viewport/scissor/draw, endEncoding and command-buffer commit refusal with
 * callbacks. Fixtures are original hand-authored version-2 bitcode (no real
 * Apple AIR); the VS reads a float4 clip-space vertex by air.vertex_id (no
 * hard-coded output). The CPU reference verifies homogeneous divide, winding,
 * coverage, barycentric coordinates and perspective-correct color interpolation
 * over decoded VS/PS semantics only and cannot prove GPU pixels.
 * Only the hardware and external frontend boundary are isolated: no device
 * init, no Metal GPU/IOKit, no Vulkan/RADV, no GPU submission. Dynamic
 * loader/subprocess edges are instrumented to prove no LLVM, air-opt, legacy
 * translator or Vulkan/RADV fallback is attempted.
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <mach-o/dyld.h>
#import <dlfcn.h>
#import <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void nvlog(const char *fmt, ...);
@interface MTLIOAccelDevice : NSObject
@end
#include "NVMTLObjects.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_native_resource_bridge.h"
#include "nvmtl_native_render_g1_exec.h"
#include "item327_sample_fixture.h"
#include "nvmtl_pm4_gfx11_tex.h"
#include "item327_interpolation_ref.h"

/* ---- instrumented external loader / subprocess boundary ---- */
static _Atomic int g_dlopen_calls;
static _Atomic int g_dlopen_bad;
static _Atomic int g_dlsym_calls;
static _Atomic int g_dlsym_bad;
static _Atomic int g_spawn_calls;
static char g_last_dlopen[PATH_MAX];

static int item323_path_forbidden(const char *p)
{
    if (!p) return 1;
    static const char *const bad[] = {
        "LLVM", "llvm", "air-runtime", "air-opt", "libnvmtl_translate",
        "translate", "libvulkan", "vulkan", "Vk", "radeon", "Radeon", "metal2vulkan", "nvmtl_translate", "libvk",
        "turnip", "Turnip", "libnvk", "IOKit"
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        if (strstr(p, bad[i])) return 1;
    return strstr(p, "libnullarc_air_nir.dylib") == NULL;
}

void *item323_dlopen(const char *path, int mode)
{
    atomic_fetch_add(&g_dlopen_calls, 1);
    if (path) snprintf(g_last_dlopen, sizeof g_last_dlopen, "%s", path);
    else g_last_dlopen[0] = 0;
    if (item323_path_forbidden(path)) {
        atomic_fetch_add(&g_dlopen_bad, 1);
        return NULL;
    }
    return dlopen(path, mode);
}

void *item323_dlsym(void *handle, const char *symbol)
{
    atomic_fetch_add(&g_dlsym_calls, 1);
    if (!symbol || strstr(symbol, "LLVM") || strstr(symbol, "llvm") ||
        strstr(symbol, "translate") || strstr(symbol, "Translate") ||
        strstr(symbol, "vk") || strstr(symbol, "xlate") ||
        strstr(symbol, "air_opt") || strstr(symbol, "air-opt")) {
        atomic_fetch_add(&g_dlsym_bad, 1);
        return NULL;
    }
    return dlsym(handle, symbol);
}

int item323_posix_spawn(pid_t *pid, const char *path,
                        const posix_spawn_file_actions_t *file_actions,
                        const posix_spawnattr_t *attrp,
                        char *const argv[], char *const envp[])
{
    (void)pid; (void)path; (void)file_actions; (void)attrp; (void)argv; (void)envp;
    atomic_fetch_add(&g_spawn_calls, 1);
    return ENOSYS;
}

static void check_no_forbidden_runtime(const char *where)
{
    CHECK_EQ(atomic_load(&g_dlopen_bad), 0);
    CHECK_EQ(atomic_load(&g_dlsym_bad), 0);
    CHECK_EQ(atomic_load(&g_spawn_calls), 0);
    const uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        CHECK(strstr(name, "libLLVM") == NULL);
        CHECK(strstr(name, "libvulkan") == NULL);
        CHECK(strstr(name, "libnvmtl_translate") == NULL);
        CHECK(strstr(name, "libnullarc_air_nir") == NULL || i > 0);
    }
    CHECK(dlsym(RTLD_DEFAULT, "vkCreateInstance") == NULL);
    (void)where;
}

static NSData *wrap_metallib(NSData *air)
{
    if (!air || air.length == 0u || air.length > UINT32_MAX - 20u) return nil;
    const size_t total = 20u + air.length;
    uint8_t *b = (uint8_t *)calloc(1u, total);
    if (!b) return nil;
    const uint32_t magic = 0x0B17C0DEu, version = 0u, offset = 20u;
    const uint32_t size = (uint32_t)air.length;
    memcpy(b + 0u, &magic, 4u);
    memcpy(b + 4u, &version, 4u);
    memcpy(b + 8u, &offset, 4u);
    memcpy(b + 12u, &size, 4u);
    memcpy(b + 20u, air.bytes, air.length);
    return [NSData dataWithBytesNoCopy:b length:total freeWhenDone:YES];
}

static id<MTLLibrary> load_fixture_library(id dev, const fixture_t *fx, NSError **err)
{
    NSData *air = [NSData dataWithBytes:fx->data length:fx->size];
    NSData *mtlb = wrap_metallib(air);
    if (!mtlb) return nil;
    dispatch_data_t dd = dispatch_data_create(mtlb.bytes, mtlb.length,
                                              dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [dev newLibraryWithData:dd error:err];
}

static void build_vs(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    make_item327_vs_interp(&s, "item327_vs_interp");
    build_fixture(&s, fx);
}
static void build_ps(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    make_item327_ps_interp(&s, "item327_ps_interp");
    build_fixture(&s, fx);
}
static void build_ps_legacy(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    make_item327_ps_legacy_const(&s, "item327_ps_legacy");
    build_fixture(&s, fx);
}

static MTLRenderPipelineDescriptor *make_pipe_desc(id<MTLFunction> vf, id<MTLFunction> ff)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vf;
    d.fragmentFunction = ff;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    d.colorAttachments[0].blendingEnabled = NO;
    d.rasterSampleCount = 1;
    d.depthAttachmentPixelFormat = MTLPixelFormatInvalid;
    d.stencilAttachmentPixelFormat = MTLPixelFormatInvalid;
    d.alphaToCoverageEnabled = NO;
    d.alphaToOneEnabled = NO;
    d.rasterizationEnabled = YES;
    d.label = @"item327_render";
    return d;
}

static MTLTextureDescriptor *make_tex_desc(NSUInteger w, NSUInteger h, MTLPixelFormat fmt)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = MTLTextureType2D;
    td.width = w;
    td.height = h;
    td.depth = 1;
    td.mipmapLevelCount = 1;
    td.sampleCount = 1;
    td.arrayLength = 1;
    td.pixelFormat = fmt;
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget;
    return td;
}

static id<MTLTexture> make_target(id dev, NSUInteger w, NSUInteger h, MTLPixelFormat fmt)
{
    return [dev newTextureWithDescriptor:make_tex_desc(w, h, fmt)];
}

static MTLRenderPassDescriptor *make_pass(id<MTLTexture> tex, MTLLoadAction load, MTLStoreAction store)
{
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = load;
    rpd.colorAttachments[0].storeAction = store;
    if (load == MTLLoadActionClear) {
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
    }
    return rpd;
}

static id<MTLBuffer> make_vertex_buffer(id dev, const uint8_t data[ITEM327_REF_BUFFER_BYTES])
{
    id<MTLBuffer> b = [dev newBufferWithLength:ITEM327_REF_BUFFER_BYTES
                                       options:MTLResourceStorageModeShared];
    if (b && b.contents && data) memcpy(b.contents, data, ITEM327_REF_BUFFER_BYTES);
    return b;
}

static void commit_expect_refusal(id<MTLCommandBuffer> cb, const char *needle,
                                  int want_scheduled, int want_completed,
                                  const char *label)
{
    _Atomic int *completed = (_Atomic int *)calloc(1u, sizeof *completed);
    _Atomic int *scheduled = (_Atomic int *)calloc(1u, sizeof *scheduled);
    __block MTLCommandBufferStatus seen_status = MTLCommandBufferStatusNotEnqueued;
    __block NSError *seen_error = nil;
    CHECK(completed && scheduled);
    if (want_completed) {
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            if (done) { seen_status = done.status; seen_error = done.error; }
            atomic_fetch_add(completed, 1);
        }];
    }
    if (want_scheduled) {
        [cb addScheduledHandler:^(id<MTLCommandBuffer> scheduledCb) {
            (void)scheduledCb;
            atomic_fetch_add(scheduled, 1);
        }];
    }
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    [cb commit];
    const uint64_t commit_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0;
    CHECK(commit_ns < 2000000000ull);
    CHECK(cb.status == MTLCommandBufferStatusError);
    CHECK(cb.error != nil);
    NSString *desc = cb.error.localizedDescription ?: @"";
    if (needle && needle[0]) {
        if (![desc containsString:@(needle)]) {
            fprintf(stderr, "FAIL %s: commit error missing '%s': %s\n", label, needle, desc.UTF8String);
            g_failures++;
        }
        g_checks++;
    }
    CHECK([desc containsString:@"GPU submission disabled in strict mode"]);
    const uint64_t t1 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    [cb waitUntilScheduled];
    [cb waitUntilCompleted];
    const uint64_t wait_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t1;
    CHECK(wait_ns < 2000000000ull);
    CHECK_EQ(atomic_load(completed), want_completed);
    CHECK_EQ(atomic_load(scheduled), want_scheduled);
    if (want_completed) {
        CHECK(seen_status == MTLCommandBufferStatusError);
        CHECK(seen_error != nil);
        CHECK([seen_error.localizedDescription containsString:@"GPU submission disabled in strict mode"]);
    }
    free(completed);
    free(scheduled);
}

static void pass_neg(id dev, id qObj, int kind, const char *needle, const char *label)
{
    id<MTLCommandBuffer> cb = [qObj commandBuffer];
    id<MTLTexture> t = nil;
    if (kind != 8) t = make_target(dev, 64, 32, MTLPixelFormatBGRA8Unorm);
    MTLRenderPassDescriptor *rpd = nil;
    if (kind == 0) {
        rpd = nil;
    } else if (kind == 8) {
        NVMTLTexture *foreign = [NVMTLTexture new];
        rpd = make_pass((id<MTLTexture>)foreign, MTLLoadActionDontCare, MTLStoreActionStore);
    } else {
        rpd = make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore);
        switch (kind) {
        case 1: rpd.colorAttachments[1].texture = t; break;
        case 2: rpd.depthAttachment.texture = t; break;
        case 3: rpd.colorAttachments[0].resolveTexture = t; break;
        case 4: rpd.renderTargetArrayLength = 2; break;
        case 5: {
            id<MTLBuffer> vis = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
            rpd.visibilityResultBuffer = vis;
            break;
        }
        case 6: rpd.colorAttachments[0].level = 1; break;
        case 7: rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve; break;
        default: break;
        }
    }
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpd];
    CHECK(e == nil);
    CHECK(cb.error != nil && [cb.error.localizedDescription containsString:@(needle)]);
    commit_expect_refusal(cb, needle, 1, 1, label);
}

static void neg_case(id dev, id qObj, id<MTLRenderPipelineState> pso,
                     const char *needle, const char *label,
                     void (^op)(id<MTLRenderCommandEncoder>))
{
    id<MTLCommandBuffer> cb = [qObj commandBuffer];
    NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
    id<MTLTexture> t = make_target(dev, 64, 32, MTLPixelFormatBGRA8Unorm);
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
    CHECK(e != nil);
    if (pso) [e setRenderPipelineState:pso];
    op(e);
    if (!(cb.error != nil && [cb.error.localizedDescription containsString:@(needle)])) {
        fprintf(stderr, "FAIL %s: missing '%s' in '%s'\n", label, needle,
                cb.error.localizedDescription.UTF8String ?: "(nil)");
        g_failures++;
    }
    g_checks++;
    CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 0u);
    [e endEncoding];
    commit_expect_refusal(cb, needle, 1, 1, label);
}

static void cpu_reference_evidence(const uint8_t buf[ITEM327_REF_BUFFER_BYTES],
                                   const char *tag, uint64_t *out_count,
                                   double *out_area, int *out_sign)
{
    item327_clip_t clip[3];
    item327_color_t color[3];
    double ndc[3][3];
    item327_screen_t scr[3];
    for (uint32_t i = 0; i < 3u; i++) {
        CHECK(item327_ref_vertex_from_buffer(buf, i, &clip[i], &color[i]));
        CHECK(item327_ref_ndc(&clip[i], ndc[i]));
        CHECK(item327_ref_viewport(ndc[i], 64u, 32u, &scr[i]));
    }
    const double area_ndc = item327_ref_area2_ndc(ndc);
    const double area_scr = item327_ref_area2_screen(scr);
    item327_coverage_t cov;
    CHECK(item327_ref_rasterize(scr, 64u, 32u, &cov));
    CHECK(item327_ref_triangle_inside_viewport(scr, 64u, 32u));
    CHECK(cov.count > 0u);
    uint32_t n_samples = 0;
    double persp_affine_max = 0.0;
    item327_color_t first_color = { 0, 0, 0, 0 };
    for (uint32_t y = 0; y < 32u; y++) {
        for (uint32_t x = 0; x < 64u; x++) {
            item327_bary_t b;
            if (!item327_ref_barycentric(scr, (double)x + 0.5, (double)y + 0.5, &b))
                continue;
            item327_color_t c, a;
            CHECK(item327_ref_interpolate(clip, color, &b, &c, &a));
            if (n_samples == 0u) first_color = c;
            n_samples++;
            const double d = item327_ref_color_max_diff(&c, &a);
            if (d > persp_affine_max) persp_affine_max = d;
        }
    }
    CHECK(n_samples > 0u);
    if (out_count) *out_count = cov.count;
    if (out_area) *out_area = area_ndc;
    if (out_sign) *out_sign = area_ndc > 0.0 ? 1 : -1;
    printf("EVIDENCE_OBJC_RENDER ref_%s w0=%.0f w1=%.0f w2=%.0f "
           "ndc_area2=%.4f screen_area2=%.4f cov=%u box=%u,%u..%u,%u "
           "interior_samples=%u persp_affine_max=%.4f "
           "first_color=%.4f,%.4f,%.4f,%.4f "
           "cpu_reference_only=1 gpu_pixels_not_proven=1\n",
           tag, clip[0].w, clip[1].w, clip[2].w, area_ndc, area_scr,
           cov.count, cov.min_x, cov.min_y, cov.max_x, cov.max_y,
           n_samples, persp_affine_max,
           first_color.r, first_color.g, first_color.b, first_color.a);
}

int wp_d_test_lifecycle(void);
nvmtl_strict_device_ctx_t *wp_d_create_render_context(nvmtl_native_mock_transport **mock,
    int (*submit)(void *, nvmtl_native_queue_kind, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t *));

typedef struct {
    uint64_t vs[3], fs, table_va;
    uint64_t color_va;
    nullarc_air_nir_vertex_input_desc table[32];
    uint32_t gs_count, draws;
    uint32_t sample_table[16];
    uint8_t positions[36];
} render_submission;
static render_submission submitted[48];
static unsigned fail_at_submit;
static struct { uint64_t src, dst; unsigned packets; } blits[48];

static uint64_t pm4_address(const uint32_t *words)
{
    return words[0] | ((uint64_t)words[1] << 32u);
}

static int observe_render_submit(void *ctx, nvmtl_native_queue_kind kind, uint64_t ib_va,
                                uint32_t dwords, uint64_t fence_va, uint64_t seq, uint64_t *id_out)
{
    nvmtl_native_mock_transport *mock = ctx;
    const uint32_t *pm4 = NULL;
    for (unsigned i = 0; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        const nvmtl_native_mock_bo *bo = &mock->bos[i];
        if (!bo->live || !bo->cpu_ptr || ib_va < bo->gpu_va) continue;
        const uint64_t offset = ib_va - bo->gpu_va;
        if (offset < bo->size && dwords <= (bo->size - offset) / sizeof(uint32_t)) {
            pm4 = (const uint32_t *)((const uint8_t *)bo->cpu_ptr + offset);
            break;
        }
    }
    if (!pm4 ||
        mock->total_submits >= sizeof submitted / sizeof submitted[0])
        return NVMTL_NATIVE_ERR_INVALID;
    render_submission *s = &submitted[mock->total_submits];
    memset(s, 0, sizeof *s);
    for (uint32_t i = 0; i < dwords;) {
        if ((pm4[i] >> 30u) != 3u) { i++; continue; }
        const uint32_t n = ((pm4[i] >> 16u) & 0x3fffu) + 2u;
        if (n > dwords - i) break;
        const uint32_t opcode = (pm4[i] >> 8u) & 0xffu;
        if (pm4[i] == NVMTL_NBLIT_PKT3_DMA_DATA_HEADER && n == NVMTL_NBLIT_DMA_DATA_DWORDS) {
            const unsigned slot = (unsigned)mock->total_submits;
            if (blits[slot].packets++ == 0u) {
                blits[slot].src = pm4_address(pm4 + i + 2u);
                blits[slot].dst = pm4_address(pm4 + i + 4u);
            }
        }
        if (opcode == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) s->draws++;
        if (opcode == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && n == 3u) {
            if (pm4[i + 1u] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028C60_CB_COLOR0_BASE))
                s->color_va = (s->color_va & (UINT64_MAX << 40u)) | ((uint64_t)pm4[i + 2u] << 8u);
            else if (pm4[i + 1u] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028E40_CB_COLOR0_BASE_EXT))
                s->color_va = (s->color_va & ((UINT64_C(1) << 40u) - 1u)) | ((uint64_t)pm4[i + 2u] << 40u);
        }
        if (opcode == NVMTL_GFX11_PKT3_SET_SH_REG && n >= 4u) {
            const uint32_t *data = pm4 + i + 2u;
            if (pm4[i + 1u] == NVMTL_GFX11_SH_IDX(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0) &&
                (n == 10u || n == 12u)) {
                s->gs_count = n - 2u;
                s->vs[0] = pm4_address(data);
                if (s->gs_count == 8u) s->table_va = pm4_address(data + 6u);
                else { s->vs[1] = pm4_address(data + 2u); s->vs[2] = pm4_address(data + 4u); }
            } else if (pm4[i + 1u] == NVMTL_GFX11_SH_IDX(NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0) && n == 4u) {
                s->fs = pm4_address(data);
            }
        }
        i += n;
    }
    if (s->gs_count == 8u) {
        const nvmtl_native_mock_bo *table = nvmtl_native_mock_find_bo_va(mock, s->table_va);
        CHECK(table && table->cpu_ptr && table->size >= sizeof s->table);
        if (table && table->cpu_ptr && table->size >= sizeof s->table) {
            memcpy(s->table, table->cpu_ptr, sizeof s->table);
            const nvmtl_native_mock_bo *positions = nvmtl_native_mock_find_bo_va(mock, s->table[1].buffer_va);
            CHECK(positions && positions->cpu_ptr && positions->size >= sizeof s->positions);
            if (positions && positions->cpu_ptr && positions->size >= sizeof s->positions)
                memcpy(s->positions, positions->cpu_ptr, sizeof s->positions);
        }
        if (mock->total_submits == 1u) CHECK(nvmtl_native_mock_find_bo_va(mock, submitted[0].table_va));
    }
    const nvmtl_native_mock_bo *sample = nvmtl_native_mock_find_bo_va(mock, s->fs);
    if (sample && sample->cpu_ptr && sample->size >= sizeof s->sample_table)
        memcpy(s->sample_table, sample->cpu_ptr, sizeof s->sample_table);
    if (fail_at_submit && mock->total_submits == fail_at_submit) return NVMTL_NATIVE_ERR_TRANSPORT;
    return nvmtl_native_mock_ops(mock).submit_ib(ctx, kind, ib_va, dwords, fence_va, seq, id_out);
}

static MTLVertexDescriptor *table_layout(void)
{
    MTLVertexDescriptor *layout = [MTLVertexDescriptor vertexDescriptor];
    const NSUInteger slots[] = {30u, 4u};
    const NSUInteger strides[] = {20u, 12u};
    const MTLVertexFormat formats[] = {MTLVertexFormatFloat4, MTLVertexFormatFloat2};
    for (unsigned i = 0; i < 2u; i++) {
        layout.attributes[i].format = formats[i];
        layout.attributes[i].bufferIndex = slots[i];
        layout.attributes[i].offset = 4u;
        layout.layouts[slots[i]].stride = strides[i];
        layout.layouts[slots[i]].stepFunction = MTLVertexStepFunctionPerVertex;
        layout.layouts[slots[i]].stepRate = 1u;
    }
    return layout;
}

static uint64_t buffer_va(id<MTLBuffer> buffer)
{
    nvmtl_native_resource_info info;
    NVMTLBuffer *b = (NVMTLBuffer *)buffer;
    return b && nvmtl_native_resource_get(b->_strictResource, &info) == 0 ? info.gpu_va : 0u;
}

static id<MTLFunction> render_function(id dev, spec_t *spec)
{
    fixture_t fixture;
    build_fixture(spec, &fixture);
    NSError *error = nil;
    id<MTLFunction> function = [load_fixture_library(dev, &fixture, &error) newFunctionWithName:@(spec->name)];
    CHECK(function != nil);
    return function;
}

static id<MTLRenderCommandEncoder> native_encoder(id dev, id<MTLCommandBuffer> cb,
                                                id<MTLRenderPipelineState> pso, MTLLoadAction load)
{
    id<MTLTexture> target = make_target(dev, 64, 32, MTLPixelFormatBGRA8Unorm);
    CHECK(target != nil);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:
        make_pass(target, load, MTLStoreActionStore)];
    CHECK(enc != nil);
    [enc setRenderPipelineState:pso];
    return enc;
}

static void table_commit(id<MTLCommandBuffer> cb, MTLCommandBufferStatus status)
{
    [cb commit];
    [cb waitUntilCompleted];
    CHECK_EQ(cb.status, status);
    if (status == MTLCommandBufferStatusCompleted) CHECK(cb.error == nil);
    else {
        CHECK(cb.error != nil);
        if (cb.error) fprintf(stderr, "expected strict submit refusal: %s%c", cb.error.localizedDescription.UTF8String, 10);
    }
}

static uint64_t private_texture_va(id<MTLTexture> texture, nvmtl_native_mock_transport *mock)
{
    CHECK(texture && texture.storageMode == MTLStorageModePrivate);
    if (!texture) return 0u;
    NVMTLTexture *t = (NVMTLTexture *)texture;
    nvmtl_native_resource_info info = {0};
    CHECK_EQ(nvmtl_native_resource_get(t->_strictResource, &info), 0);
    const nvmtl_native_mock_bo *bo = nvmtl_native_mock_find_bo_va(mock, info.gpu_va);
    CHECK(!t->_strictMem && !info.cpu_ptr && bo && !bo->cpu_ptr);
    CHECK(bo && (bo->flags & NVMTL_NATIVE_BO_VRAM) && !(bo->flags & NVMTL_NATIVE_BO_CPU_MAPPED));
    return info.gpu_va;
}

static nvmtl_native_resource_info texture_backing(id<MTLTexture> texture)
{
    nvmtl_native_resource_info info = {0};
    CHECK(texture && nvmtl_native_resource_get(((NVMTLTexture *)texture)->_strictResource, &info) == 0);
    return info;
}

static id<MTLTexture> make_surface_target(id dev)
{
    NSDictionary *properties = @{
        (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @32,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256,
        (id)kIOSurfaceAllocSize: @8192, (id)kIOSurfacePixelFormat: @0x42475241u,
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    CHECK(surface != NULL);
    if (!surface) return nil;
    MTLTextureDescriptor *desc = make_tex_desc(64u, 32u, MTLPixelFormatBGRA8Unorm);
    desc.storageMode = MTLStorageModeManaged;
    desc.usage = MTLTextureUsageUnknown;
    CHECK([dev newTextureWithDescriptor:desc iosurface:surface plane:1u] == nil);
    id<MTLTexture> texture = [dev newTextureWithDescriptor:desc iosurface:surface plane:0u];
    CHECK(texture && texture.iosurface == surface && texture.storageMode == MTLStorageModeManaged);
    CFRelease(surface);
    return texture;
}

static void test_managed_storage(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock)
{
    const unsigned live = mock->live_bos;
    @autoreleasepool {
        const MTLTextureType types[] = { MTLTextureType1D, MTLTextureType1DArray, MTLTextureType2D,
            MTLTextureType2DArray, MTLTextureType3D, MTLTextureTypeCube };
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        for (unsigned i = 0; i < sizeof types / sizeof types[0]; i++) {
            const MTLTextureType type = types[i];
            const BOOL array = type == MTLTextureType1DArray || type == MTLTextureType2DArray;
            const BOOL volume = type == MTLTextureType3D;
            const BOOL oneD = type == MTLTextureType1D || type == MTLTextureType1DArray;
            const NSUInteger slice = array ? 1u : type == MTLTextureTypeCube ? 5u : 0u;
            MTLTextureDescriptor *desc = make_tex_desc(4u, oneD ? 1u : 4u, MTLPixelFormatRGBA16Float);
            desc.textureType = type;
            desc.storageMode = MTLStorageModeManaged;
            desc.arrayLength = array ? 2u : 1u;
            desc.depth = volume ? 3u : 1u;
            desc.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> texture = [dev newTextureWithDescriptor:desc];
            nvmtl_native_resource_info info = texture_backing(texture);
            CHECK(texture.storageMode == MTLStorageModeManaged && info.cpu_ptr &&
                  (info.flags & NVMTL_NATIVE_BO_CPU_MAPPED));
            const MTLRegion region = MTLRegionMake3D(1u, oneD ? 0u : 1u, volume ? 1u : 0u,
                2u, oneD ? 1u : 2u, volume ? 2u : 1u);
            uint64_t input[8], output[8] = {0};
            for (unsigned j = 0; j < 8u; j++) input[j] = UINT64_C(0x0102030405060708) + j;
            const NSUInteger row = region.size.width * sizeof input[0];
            const NSUInteger image = row * region.size.height;
            [texture replaceRegion:region mipmapLevel:0 slice:slice withBytes:input bytesPerRow:row bytesPerImage:image];
            [texture getBytes:output bytesPerRow:row bytesPerImage:image fromRegion:region mipmapLevel:0 slice:slice];
            CHECK(memcmp(input, output, image * region.size.depth) == 0);
            [blit synchronizeTexture:texture slice:slice level:0];
        }
        id<MTLBuffer> buffer = [dev newBufferWithLength:256u options:MTLResourceStorageModeManaged];
        CHECK(buffer.storageMode == MTLStorageModeManaged && buffer.contents != NULL);
        [blit synchronizeResource:buffer];
        [blit endEncoding];
        table_commit(cb, MTLCommandBufferStatusCompleted);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});

        MTLTextureDescriptor *invalid = make_tex_desc(4u, 4u, MTLPixelFormatBGRA8Unorm);
        invalid.storageMode = (MTLStorageMode)99u;
        CHECK([dev newTextureWithDescriptor:invalid] == nil);
        invalid.storageMode = MTLStorageModeMemoryless;
        CHECK([dev newTextureWithDescriptor:invalid] == nil);
        id<MTLCommandBuffer> bad = [queue commandBuffer];
        CHECK([bad renderCommandEncoderWithDescriptor:make_pass((id<MTLTexture>)[NVMTLTexture new],
            MTLLoadActionDontCare, MTLStoreActionStore)] == nil);
        CHECK([bad.error.localizedDescription containsString:@"color attachment has no native BO"]);
        table_commit(bad, MTLCommandBufferStatusError);
    }
    CHECK_EQ(mock->live_bos, live);
    puts("EVIDENCE_OBJC_RENDER managed_lut_shapes=6 managed_sync=1 invalid_storage_refused=1 unbacked_attachment_refused=1");
}

static void draw_backed_target(id dev, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline,
    id<MTLTexture> target, nvmtl_native_mock_transport *mock, uint64_t expectedVA)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:
        make_pass(target, MTLLoadActionDontCare, MTLStoreActionStore)];
    CHECK(enc && expectedVA);
    [enc setRenderPipelineState:pipeline];
    for (unsigned i = 0; i < 4u; i++) {
        id<MTLBuffer> buffer = [dev newBufferWithLength:256u options:0];
        if (i < 3u) [enc setVertexBuffer:buffer offset:0 atIndex:i];
        else [enc setFragmentBuffer:buffer offset:0 atIndex:0];
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    const unsigned before = mock->total_submits;
    table_commit(cb, MTLCommandBufferStatusCompleted);
    CHECK_EQ(mock->total_submits, before + 1u);
    CHECK_EQ(submitted[before].color_va, expectedVA);
    CHECK_EQ(submitted[before].draws, 1u);
    dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
}

static void test_backed_targets(id dev, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline,
    nvmtl_native_mock_transport *mock, nvmtl_native_device *native)
{
    const unsigned live = mock->live_bos;
    @autoreleasepool {
        id<MTLTexture> surface = make_surface_target(dev);
        nvmtl_native_resource_info info = texture_backing(surface);
        const nvmtl_native_mock_bo *bo = nvmtl_native_mock_find_bo_va(mock, info.gpu_va);
        CHECK(bo && bo->surface_id == IOSurfaceGetID(surface.iosurface) && (bo->flags & NVMTL_NATIVE_BO_IOSURFACE));
        uint32_t pixel = 0x12345678u, output = 0;
        const MTLRegion region = MTLRegionMake2D(2u, 3u, 1u, 1u);
        [surface replaceRegion:region mipmapLevel:0 withBytes:&pixel bytesPerRow:sizeof pixel];
        [surface getBytes:&output bytesPerRow:sizeof output fromRegion:region mipmapLevel:0];
        CHECK_EQ(output, pixel);
        draw_backed_target(dev, queue, pipeline, surface, mock, info.gpu_va);
        id<MTLTexture> view = [surface newTextureViewWithPixelFormat:surface.pixelFormat];
        CHECK_EQ(texture_backing(view).handle, info.handle);
        surface = nil;
        draw_backed_target(dev, queue, pipeline, view, mock, info.gpu_va);
    }
    CHECK_EQ(mock->live_bos, live);

    @autoreleasepool {
        MTLTextureDescriptor *desc = make_tex_desc(64u, 32u, MTLPixelFormatBGRA8Unorm);
        desc.storageMode = MTLStorageModeManaged;
        desc.textureType = MTLTextureType2DArray;
        desc.arrayLength = 2u;
        desc.usage |= MTLTextureUsagePixelFormatView;
        id<MTLTexture> array = [dev newTextureWithDescriptor:desc];
        const nvmtl_native_resource_info info = texture_backing(array);
        id<MTLTexture> view = [array newTextureViewWithPixelFormat:desc.pixelFormat textureType:MTLTextureType2D
            levels:NSMakeRange(0, 1) slices:NSMakeRange(1, 1)];
        CHECK(view.storageMode == MTLStorageModeManaged && view.parentTexture == array);
        CHECK_EQ(texture_backing(view).handle, info.handle);
        CHECK_EQ(texture_backing(view).gpu_va, info.gpu_va + 8192u);
        draw_backed_target(dev, queue, pipeline, view, mock, info.gpu_va + 8192u);
        view = nil;
        CHECK_EQ(texture_backing(array).handle, info.handle);

        desc.storageMode = MTLStorageModePrivate;
        desc.textureType = MTLTextureType2D;
        desc.arrayLength = 1u;
        id<MTLTexture> parent = [dev newTextureWithDescriptor:desc];
        uint64_t parentVA = private_texture_va(parent, mock);
        view = [parent newTextureViewWithPixelFormat:desc.pixelFormat];
        parent = nil;
        draw_backed_target(dev, queue, pipeline, view, mock, parentVA);

        desc.storageMode = MTLStorageModeManaged;
        id<MTLBuffer> buffer = [dev newBufferWithLength:9216u options:MTLResourceStorageModeManaged];
        const uint64_t bufferVA = buffer_va(buffer);
        id<MTLTexture> alias = [buffer newTextureWithDescriptor:desc offset:1024u bytesPerRow:256u];
        CHECK(alias.buffer == buffer && alias.bufferOffset == 1024u);
        CHECK_EQ(texture_backing(alias).gpu_va, bufferVA + 1024u);
        buffer = nil;
        draw_backed_target(dev, queue, pipeline, alias, mock, bufferVA + 1024u);

        MTLHeapDescriptor *heapDesc = [MTLHeapDescriptor new];
        heapDesc.type = MTLHeapTypePlacement;
        heapDesc.storageMode = MTLStorageModeManaged;
        heapDesc.size = 9471u;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:heapDesc];
        CHECK(heap);
        CHECK_EQ([heap maxAvailableSizeWithAlignment:256u], 9216u);
        CHECK([heap newBufferWithLength:1u options:MTLResourceStorageModeManaged offset:9216u] == nil);
        nvmtl_native_resource_info placedInfo;
        @autoreleasepool {
            id<MTLTexture> placed = [heap newTextureWithDescriptor:desc offset:1024u];
            placedInfo = texture_backing(placed);
            CHECK(placed.heap == heap && placed.heapOffset == 1024u);
            CHECK_EQ(heap.usedSize, 8192u);
            [placed makeAliasable];
            CHECK(!placed.isAliasable && heap.usedSize == 8192u);
            nvmtl_native_bo_info heapBO = {0};
            CHECK_EQ(nvmtl_native_device_bo_get(native, placedInfo.handle, &heapBO), 0);
            draw_backed_target(dev, queue, pipeline, placed, mock, heapBO.gpu_va + 1024u);
            CHECK_EQ(nvmtl_native_device_bo_pin(native, placedInfo.handle), 0);
            CHECK_EQ(nvmtl_native_device_bo_pin(native, placedInfo.handle), 0);
        }
        CHECK_EQ(heap.usedSize, 0u);
        CHECK([heap newTextureWithDescriptor:desc offset:1024u] == nil);
        CHECK_EQ(nvmtl_native_device_bo_unpin(native, placedInfo.handle), 0);
        CHECK([heap newTextureWithDescriptor:desc offset:1024u] == nil);
        CHECK_EQ(nvmtl_native_device_bo_unpin(native, placedInfo.handle), 0);
        CHECK_EQ([heap maxAvailableSizeWithAlignment:256u], 9216u);
        @autoreleasepool {
            id<MTLTexture> placed = [heap newTextureWithDescriptor:desc offset:1024u];
            CHECK_EQ(texture_backing(placed).gpu_va, placedInfo.gpu_va);
        }
        CHECK_EQ(heap.usedSize, 0u);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        @autoreleasepool {
            id<MTLBuffer> range = [heap newBufferWithLength:256u options:MTLResourceStorageModeManaged offset:512u];
            CHECK(range && [heap maxAvailableSizeWithAlignment:256u] == 8448u);
            [blit fillBuffer:range range:NSMakeRange(0u, 256u) value:0xA5u];
        }
        [blit endEncoding];
        CHECK([heap newBufferWithLength:256u options:MTLResourceStorageModeManaged offset:512u] == nil);
        table_commit(cb, MTLCommandBufferStatusCompleted);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        CHECK([heap newBufferWithLength:256u options:MTLResourceStorageModeManaged offset:512u] != nil);
    }
    CHECK_EQ(mock->live_bos, live);
    puts("EVIDENCE_OBJC_RENDER iosurface_fill=1 view_release_orders=2 managed_render=1 buffer_offset=1024 heap_offset=1024 heap_retirement=1");
}

static void test_private_blits(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock)
{
    const unsigned base = (unsigned)mock->total_submits;
    const unsigned live = mock->live_bos;
    @autoreleasepool {
        MTLTextureDescriptor *desc = make_tex_desc(16u, 8u, MTLPixelFormatBGRA8Unorm);
        id<MTLTexture> shared = [dev newTextureWithDescriptor:desc];
        nvmtl_native_resource_info sharedInfo = {0};
        CHECK(shared && nvmtl_native_resource_get(((NVMTLTexture *)shared)->_strictResource, &sharedInfo) == 0);
        desc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [dev newTextureWithDescriptor:desc];
        const uint64_t targetVA = private_texture_va(target, mock);
        CHECK(targetVA && sharedInfo.gpu_va);

        uint32_t bytes = 0x12345678u;
        const MTLRegion pixel = MTLRegionMake2D(2u, 3u, 1u, 1u);
        [target replaceRegion:pixel mipmapLevel:0 withBytes:&bytes bytesPerRow:4u];
        [target replaceRegion:pixel mipmapLevel:0 slice:0 withBytes:&bytes bytesPerRow:4u bytesPerImage:4u];
        [target getBytes:&bytes bytesPerRow:4u fromRegion:pixel mipmapLevel:0];
        CHECK_EQ(bytes, 0x12345678u);
        [target getBytes:&bytes bytesPerRow:4u bytesPerImage:4u fromRegion:pixel mipmapLevel:0 slice:0];
        CHECK_EQ(bytes, 0x12345678u);

        desc.width = 0u;
        CHECK([dev newTextureWithDescriptor:desc] == nil);
        desc.width = 16u;
        desc.pixelFormat = MTLPixelFormatBC1_RGBA;
        CHECK([dev newTextureWithDescriptor:desc] == nil);
        desc.pixelFormat = MTLPixelFormatBGRA8Unorm;
        mock->fail_bo_alloc = 1;
        CHECK([dev newTextureWithDescriptor:desc] == nil);
        mock->fail_bo_alloc = 0;

        id<MTLBuffer> buffer = [dev newBufferWithLength:128u options:MTLResourceStorageModeShared];
        const uint64_t bufferVA = buffer_va(buffer);
        CHECK(shared && target && buffer && bufferVA);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
        const MTLSize copy = MTLSizeMake(4u, 2u, 1u);
        const MTLOrigin dst = MTLOriginMake(1u, 2u, 0u);
        [enc copyFromBuffer:buffer sourceOffset:4u sourceBytesPerRow:20u sourceBytesPerImage:0
            sourceSize:copy toTexture:target destinationSlice:0 destinationLevel:0 destinationOrigin:pixel.origin];
        [enc copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:pixel.origin sourceSize:copy
            toTexture:shared destinationSlice:0 destinationLevel:0 destinationOrigin:dst];
        [enc copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:pixel.origin sourceSize:copy
            toBuffer:buffer destinationOffset:48u destinationBytesPerRow:24u destinationBytesPerImage:0];
        [enc endEncoding];
        target = nil;
        shared = nil;
        buffer = nil;
        CHECK(nvmtl_native_mock_find_bo_va(mock, targetVA));
        CHECK(nvmtl_native_mock_find_bo_va(mock, bufferVA));
        table_commit(cb, MTLCommandBufferStatusCompleted);
        CHECK_EQ(mock->total_submits, base + 4u); /* Three copies and the command-buffer fence NOP. */
        const uint64_t imageVA = targetVA + 3u * 256u + 2u * 4u;
        CHECK_EQ(blits[base].src, bufferVA + 4u);
        CHECK_EQ(blits[base].dst, imageVA);
        CHECK_EQ(blits[base + 1u].src, imageVA);
        CHECK_EQ(blits[base + 1u].dst, sharedInfo.gpu_va + 2u * 256u + 4u);
        CHECK_EQ(blits[base + 2u].src, imageVA);
        CHECK_EQ(blits[base + 2u].dst, bufferVA + 48u);
        for (unsigned i = 0; i < 3u; i++) CHECK_EQ(blits[base + i].packets, 2u);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
    }
    CHECK_EQ(mock->live_bos, live);

    const MTLTextureType types[] = { MTLTextureType1D, MTLTextureType1DArray, MTLTextureType2DArray, MTLTextureType3D };
    for (unsigned run = 0; run <= sizeof types / sizeof types[0]; run++) @autoreleasepool {
        const BOOL abandon = run == sizeof types / sizeof types[0];
        const unsigned i = abandon ? 1u : run;
        MTLTextureDescriptor *desc = make_tex_desc(16u, i < 2u ? 1u : 8u, MTLPixelFormatBGRA8Unorm);
        desc.textureType = types[i];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        desc.arrayLength = i == 1u || i == 2u ? 3u : 1u;
        desc.depth = i == 3u ? 3u : 1u;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:desc];
        const uint64_t va = private_texture_va(tex, mock);
        CHECK_EQ(tex.width, 16u);
        CHECK_EQ(tex.height, desc.height);
        CHECK_EQ(tex.depth, desc.depth);
        CHECK_EQ(tex.arrayLength, desc.arrayLength);
        id<MTLBuffer> buffer = [dev newBufferWithLength:128u options:MTLResourceStorageModeShared];
        const NSUInteger slice = i == 1u || i == 2u ? 1u : 0u;
        const MTLOrigin origin = MTLOriginMake(2u, i >= 2u ? 1u : 0u, i == 3u ? 1u : 0u);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
        [enc copyFromBuffer:buffer sourceOffset:0 sourceBytesPerRow:i < 2u ? 0u : 16u
            sourceBytesPerImage:i == 3u ? 32u : 0u sourceSize:MTLSizeMake(4u, i < 2u ? 1u : 2u, i == 3u ? 2u : 1u)
            toTexture:tex destinationSlice:slice destinationLevel:0 destinationOrigin:origin];
        [enc endEncoding];
        CHECK(cb.error == nil);
        if (!abandon) {
            const unsigned slot = (unsigned)mock->total_submits;
            table_commit(cb, MTLCommandBufferStatusCompleted);
            CHECK_EQ(blits[slot].dst, va + (slice + origin.z) * desc.height * 256u + origin.y * 256u + 8u);
            if (i == 3u) CHECK_EQ(blits[slot + 1u].dst, blits[slot].dst + desc.height * 256u);
            dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        } else {
            tex = nil;
            CHECK(nvmtl_native_mock_find_bo_va(mock, va));
        }
    }
    CHECK_EQ(mock->live_bos, live);

    @autoreleasepool {
        const NSUInteger row = 32768u, height = 150u;
        MTLTextureDescriptor *desc = make_tex_desc(row / 4u, height, MTLPixelFormatBGRA8Unorm);
        desc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:desc];
        const uint64_t va = private_texture_va(tex, mock);
        id<MTLBuffer> buffer = [dev newBufferWithLength:row * height options:MTLResourceStorageModeShared];
        const unsigned slot = (unsigned)mock->total_submits;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
        [enc copyFromBuffer:buffer sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:0
            sourceSize:MTLSizeMake(desc.width - 2u, height, 1u) toTexture:tex
            destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(1u, 0, 0)];
        [enc endEncoding];
        table_commit(cb, MTLCommandBufferStatusCompleted);
        CHECK_EQ(mock->total_submits, slot + 3u); /* Two DMA batches plus the fence NOP. */
        CHECK_EQ(blits[slot].dst, va + 4u);
        CHECK_EQ(blits[slot + 1u].dst, va + 4u + (blits[slot].packets / 2u) * row);
        CHECK_EQ(blits[slot].packets + blits[slot + 1u].packets, 2u * height);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
    }
    CHECK_EQ(mock->live_bos, live);

    @autoreleasepool {
        MTLTextureDescriptor *desc = make_tex_desc(16u, 8u, MTLPixelFormatBGRA8Unorm);
        desc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:desc];
        id<MTLBuffer> buffer = [dev newBufferWithLength:128u options:MTLResourceStorageModeShared];
        const unsigned before = (unsigned)mock->total_submits;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
        [enc copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(15u, 0, 0)
            sourceSize:MTLSizeMake(2u, 1u, 1u) toBuffer:buffer destinationOffset:0
            destinationBytesPerRow:8u destinationBytesPerImage:0];
        [enc endEncoding];
        table_commit(cb, MTLCommandBufferStatusError);
        CHECK_EQ(mock->total_submits, before);
    }
    CHECK_EQ(mock->live_bos, live);
    puts("EVIDENCE_OBJC_RENDER private_texture_blits=pass live_mock_bos_recovered=1");
}

static void check_sample_preflight(const char *cache)
{
    const int loads = atomic_load(&g_dlopen_calls);
    for (unsigned i = 0; i < 5u; i++) {
        fixture_t fx;
        build_sample_fixture(&fx, i == 0u, i == 1u ? 1u : 0u, i == 0u, i == 2u);
        if (i == 3u) fx.data[0] ^= 1u;
        const uint32_t stage = i == 4u ? NVMTL_AIR_GATEWAY_STAGE_VERTEX : NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
        nvmtl_air_strict_compile_result_t r;
        CHECK(nvmtl_air_strict_compile_expected(fx.data, fx.size, stage, "sample_fragment", cache, 0u, &r) < 0);
        CHECK_EQ(atomic_load(&g_dlopen_calls), loads);
        nvmtl_air_strict_compile_result_free(&r);
    }
}

static id<MTLFunction> sample_function(id dev, const char *cache, BOOL pixel)
{
    fixture_t fx;
    build_sample_fixture(&fx, pixel, 0u, 0, 0);
    uint8_t *bytes[2] = {0};
    size_t size[2] = {0};
    for (unsigned i = 0; i < 2u; i++) {
        nvmtl_air_strict_compile_result_t r;
        const int rc = nvmtl_air_strict_compile_expected(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
            "sample_fragment", cache, 0u, &r);
        CHECK_EQ(rc, 0);
        CHECK_EQ(r.text.diag.cache_lookup, i ? NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT : NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
        CHECK_EQ(r.graphics.wave_size, 32u);
        if (rc == 0) CHECK_EQ(nvmtl_air_strict_compile_serialize(&r, &bytes[i], &size[i]), 0);
        nvmtl_air_strict_compile_result_free(&r);
    }
    CHECK(bytes[0] && bytes[1] && size[0] == size[1] && memcmp(bytes[0], bytes[1], size[0]) == 0);
    free(bytes[0]);
    free(bytes[1]);
    NSError *err = nil;
    id<MTLLibrary> lib = load_fixture_library(dev, &fx, &err);
    id<MTLFunction> fn = [lib newFunctionWithName:@"sample_fragment"];
    CHECK(fn && !err);
    return fn;
}

static void test_sample_draws(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock,
                              id<MTLFunction> vertex)
{
    const char *cache = getenv("NVMTL_AIRCACHE");
    check_sample_preflight(cache);
    const unsigned live = mock->live_bos;
    @autoreleasepool {
        id<MTLRenderPipelineState> pipeline[2];
        for (unsigned pixel = 0; pixel < 2u; pixel++) {
            NSError *err = nil;
            id<MTLFunction> fragment = sample_function(dev, cache, pixel);
            pipeline[pixel] = [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vertex, fragment) error:&err];
            CHECK(pipeline[pixel] && !err);
            if (!pipeline[pixel]) { fprintf(stderr, "sample PSO: %s%c", err.localizedDescription.UTF8String, 10); return; }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:sd];
        CHECK(sampler);
        sd.sAddressMode = (MTLSamplerAddressMode)NSUIntegerMax;
        CHECK([dev newSamplerStateWithDescriptor:sd] == nil);

        const int loads = atomic_load(&g_dlopen_calls);
        for (unsigned run = 0; run < 11u; run++) @autoreleasepool {
            const BOOL iosurface = run == 10u;
            const BOOL pixel = run == 1u || run == 3u;
            const BOOL valid = run < 4u || iosurface;
            const unsigned before = (unsigned)mock->total_submits;
            MTLTextureDescriptor *desc = make_tex_desc(16u, 8u, MTLPixelFormatBGRA8Unorm);
            desc.storageMode = iosurface ? MTLStorageModeManaged :
                (run & 2u ? MTLStorageModePrivate : MTLStorageModeShared);
            desc.usage = run == 9u ? MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead;
            id<MTLTexture> source = [dev newTextureWithDescriptor:desc];
            nvmtl_native_resource_info info = {0};
            CHECK(source && nvmtl_native_resource_get(((NVMTLTexture *)source)->_strictResource, &info) == 0);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLTexture> target = iosurface ? make_surface_target(dev) : nil;
            id<MTLRenderCommandEncoder> enc;
            if (iosurface) {
                enc = [cb renderCommandEncoderWithDescriptor:make_pass(target, MTLLoadActionDontCare, MTLStoreActionStore)];
                CHECK(enc != nil);
                [enc setRenderPipelineState:pipeline[pixel]];
            } else {
                enc = native_encoder(dev, cb, pipeline[pixel], MTLLoadActionDontCare);
            }
            uint64_t vertex_va[3];
            for (unsigned i = 0; i < 3u; i++) {
                id<MTLBuffer> buffer = [dev newBufferWithLength:128u options:0];
                vertex_va[i] = buffer_va(buffer);
                [enc setVertexBuffer:buffer offset:0u atIndex:i];
            }
            if (run != 4u) [enc setFragmentTexture:source atIndex:run == 6u ? 1u : 0u];
            if (!pixel && run != 5u) {
                id<MTLSamplerState> binding = run == 8u ? (id<MTLSamplerState>)[NVMTLSamplerState new] : sampler;
                [enc setFragmentSamplerState:binding atIndex:run == 7u ? 1u : 0u];
            }
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            source = nil;
            if (valid) CHECK(nvmtl_native_mock_find_bo_va(mock, info.gpu_va));
            table_commit(cb, valid ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError);
            CHECK_EQ(mock->total_submits, before + valid);
            if (valid) {
                const render_submission *s = &submitted[before];
                if (iosurface) CHECK_EQ(s->color_va, texture_backing(target).gpu_va);
                CHECK_EQ(s->draws, 1u);
                CHECK_EQ(s->gs_count, 10u);
                for (unsigned i = 0; i < 3u; i++) CHECK_EQ(s->vs[i], vertex_va[i]);
                CHECK(s->fs && !(s->fs & 63u) && s->fs != info.gpu_va);
                uint32_t expected[16] = {0};
                const nvmtl_gfx11_tex2d_linear_desc tex = {
                    info.gpu_va, info.size, NVMTL_GFX11_TEX_FMT_BGRA8_UNORM, 16u, 8u, 256u,
                };
                CHECK_EQ(nvmtl_pm4_write_gfx11_tex2d_linear(&tex, expected), 0);
                const nvmtl_g1_sampler_desc samp = {
                    .min_filter = NVMTL_G1_FILTER_LINEAR, .mag_filter = NVMTL_G1_FILTER_LINEAR,
                    .address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE, .address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE,
                    .max_anisotropy = 1u, .unnormalized_coords = pixel,
                };
                CHECK_EQ(nvmtl_g1_exec_encode_sampler_desc(&samp, expected + 8), NVMTL_G1_EXEC_OK);
                CHECK(memcmp(s->sample_table, expected, sizeof expected) == 0);
                CHECK(!nvmtl_native_mock_find_bo_va(mock, s->fs));
            }
            dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        }
        CHECK_EQ(atomic_load(&g_dlopen_calls), loads);
    }
    CHECK_EQ(mock->live_bos, live);
    puts("EVIDENCE_OBJC_RENDER sampled_draws=4 refused_draws=6 nvsc_cold_warm_equal=1 preflight_compiler_loads=0");
    puts("EVIDENCE_OBJC_RENDER iosurface_sampled_draw=1 managed_lut_sample=1");
}

static void test_coredisplay_invalid_air(NSData *air, const char *cache,
                                         const nullarc_air_nir_fc_spec_t *specs)
{
    nvmtl_air_sem_module_t *mod = calloc(1u, sizeof *mod);
    CHECK(mod);
    if (!mod) return;
    nvmtl_air_decode_info_t info = {0};
    const int decoded = nvmtl_air_fragment_static_init_decode(air.bytes, air.length, &info, mod, NULL);
    CHECK_EQ(decoded, NVMTL_AIR_DECODE_OK);
    if (decoded != NVMTL_AIR_DECODE_OK) {
        free(mod);
        return;
    }

    /* Bit offsets are relative to the raw bitcode magic. The expected wire
     * values pin each mutation to the measured CoreDisplay record layout. */
    static const struct {
        size_t offset;
        unsigned width, before, after, block, record;
    } cases[] = {
        {19557u,  6u,  62u,   60u,  8u,  7u},  /* ctor priority 65535 -> 65534 */
        {37392u, 12u, 172u,  182u, 15u, 10u},  /* sampler binding 0 -> 16 */
        {43359u, 12u, 108u,  126u, 12u, 62u},  /* store opcode -> unsupported opcode */
        {43377u, 12u, 116u, 2036u, 12u, 44u},  /* store target -> out-of-range value ID */
    };
    if (info.stream_offset < 4u) {
        CHECK(info.stream_offset >= 4u);
        free(mod);
        return;
    }
    const size_t base = (info.stream_offset - 4u) * 8u;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        NSMutableData *mutated = [air mutableCopy];
        const size_t start = base + cases[i].offset;
        const unsigned width = cases[i].width;
        if (start + width > air.length * 8u) {
            CHECK(start + width <= air.length * 8u);
            continue;
        }
        uint8_t *bytes = mutated.mutableBytes;
        unsigned original = 0;
        for (unsigned j = 0; j < width; j++) {
            const size_t bit = start + j;
            const unsigned mask = 1u << (bit % 8u);
            if (bytes[bit / 8u] & mask) original |= 1u << j;
            bytes[bit / 8u] = (uint8_t)((bytes[bit / 8u] & ~mask) |
                                      ((cases[i].after & (1u << j)) ? mask : 0u));
        }
        CHECK_EQ(original, cases[i].before);
        if (original != cases[i].before) continue;
        nvmtl_air_decode_error_t err = {0};
        CHECK(nvmtl_air_fragment_static_init_decode(mutated.bytes, mutated.length, &info, mod, &err) < 0);
        CHECK_EQ(err.block_id, cases[i].block);
        CHECK_EQ(err.record_code, cases[i].record);
        nvmtl_air_strict_compile_result_t result;
        const int loads = atomic_load(&g_dlopen_calls);
        const int symbols = atomic_load(&g_dlsym_calls);
        CHECK(nvmtl_air_strict_compile_expected_fc(mutated.bytes, mutated.length,
            NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "GPUPass", cache, 0u, specs, 2u, NULL, &result) < 0);
        CHECK(!result.graphics.isa);
        nvmtl_air_strict_compile_result_free(&result);
        CHECK_EQ(atomic_load(&g_dlopen_calls), loads);
        CHECK_EQ(atomic_load(&g_dlsym_calls), symbols);
    }
    free(mod);
    puts("EVIDENCE_OBJC_RENDER gpupass_invalid_ctor=1 gpupass_invalid_record=1 gpupass_invalid_global=1 gpupass_invalid_binding=1");
}

static void test_coredisplay(id dev, id<MTLCommandQueue> queue, nvmtl_native_mock_transport *mock)
{
    NSString *path = @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib";
    NSData *metallib = [NSData dataWithContentsOfFile:path];
    if (!metallib) return;
    NSError *error = nil;
    dispatch_data_t data = dispatch_data_create(metallib.bytes, metallib.length,
        dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NVMTLLibrary *lib = (NVMTLLibrary *)[dev newLibraryWithData:data error:&error];
    CHECK(lib && !error);
    if (!lib) return;
    id<MTLFunction> vs = [lib newFunctionWithName:@"ViewportToNDC"];
    CHECK(vs && [lib newFunctionWithName:@"ColorFill"] && [lib newFunctionWithName:@"TextureCopy"]);
    CHECK(![lib newFunctionWithName:@"GPUPass"]);
    NSData *air = lib->_fns[@"GPUPass"];
    CHECK(air.length > 20u);
    if (!air || !vs) return;

    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    uint32_t zero = 0;
    [values setConstantValue:&zero type:MTLDataTypeUInt atIndex:0];
    unsetenv("NVMTL_AIR_COMPILER_FC");
    CHECK(![lib newFunctionWithName:@"GPUPass" constantValues:values error:&error] && error);
    [values setConstantValue:&zero type:MTLDataTypeUInt atIndex:1];
    id<MTLFunction> ps = [lib newFunctionWithName:@"GPUPass" constantValues:values error:&error];
    CHECK(ps && !error && !lib->_compiledFns[@"GPUPass"]);
    if (!ps) return;

    const char *cache = getenv("NVMTL_AIRCACHE");
    NSString *cold = [@(cache) stringByAppendingPathComponent:@"coredisplay"];
    CHECK([[NSFileManager defaultManager] createDirectoryAtPath:cold withIntermediateDirectories:YES
                                                     attributes:nil error:&error]);
    const nullarc_air_nir_fc_spec_t specs[] = {
        {.index = 0u, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32, .byte_size = 4u},
        {.index = 1u, .data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32, .byte_size = 4u},
    };
    NSData *serialized[2] = {nil, nil};
    size_t isa_bytes = 0;
    for (unsigned i = 0; i < 2u; i++) {
        nvmtl_air_strict_compile_result_t result;
        int rc = nvmtl_air_strict_compile_expected_fc(air.bytes, air.length, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
            "GPUPass", cold.fileSystemRepresentation, 0u, specs, 2u, NULL, &result);
        CHECK_EQ(rc, 0);
        CHECK_EQ(result.text.diag.cache_lookup, i ? NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT : NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
        CHECK_EQ(result.graphics.wave_size, 32u);
        CHECK_EQ(result.graphics.n_buffers, 0u);
        CHECK_EQ(result.graphics.n_textures, 1u);
        CHECK_EQ(result.graphics.n_samplers, 1u);
        CHECK_EQ(result.graphics.user_sgprs, 2u);
        isa_bytes = result.graphics.isa_bytes;
        CHECK(isa_bytes > 0u);
        uint8_t *bytes = NULL;
        size_t length = 0;
        if (rc == 0 && nvmtl_air_strict_compile_serialize(&result, &bytes, &length) == 0)
            serialized[i] = [NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES];
        nvmtl_air_strict_compile_result_free(&result);
    }
    CHECK([serialized[0] isEqualToData:serialized[1]]);
    CHECK([serialized[0] isEqualToData:((NVMTLFunction *)ps)->_spirv]);
    test_coredisplay_invalid_air(air, cache, specs);
    const int loads = atomic_load(&g_dlopen_calls);
    nvmtl_air_strict_compile_result_t refused;
    CHECK(nvmtl_air_strict_compile_expected_fc(air.bytes, air.length - 4u, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
        "GPUPass", cache, 0u, specs, 2u, NULL, &refused) < 0);
    CHECK(!refused.graphics.isa);
    nvmtl_air_strict_compile_result_free(&refused);
    CHECK_EQ(atomic_load(&g_dlopen_calls), loads);
    MTLFunctionConstantValues *wrong = [MTLFunctionConstantValues new];
    [wrong setConstantValue:&zero type:MTLDataTypeUInt atIndex:0];
    [wrong setConstantValue:&zero type:MTLDataTypeUInt atIndex:2];
    CHECK(![lib newFunctionWithName:@"GPUPass" constantValues:wrong error:&error] && error);
    [wrong reset];
    float wrong_type = 0.0f;
    [wrong setConstantValue:&zero type:MTLDataTypeUInt atIndex:0];
    [wrong setConstantValue:&wrong_type type:MTLDataTypeFloat atIndex:1];
    CHECK(![lib newFunctionWithName:@"GPUPass" constantValues:wrong error:&error] && error);

    uint32_t available = 8u;
    [values setConstantValue:&available type:MTLDataTypeUInt atIndex:0];
    id<MTLFunction> enhanced = [lib newFunctionWithName:@"GPUPass" constantValues:values error:&error];
    CHECK(enhanced && !error);
    if (!enhanced) return;
    CHECK(![((NVMTLFunction *)enhanced)->_spirv isEqualToData:serialized[0]]);

    uint32_t all_features = 31u;
    [values setConstantValue:&all_features type:MTLDataTypeUInt atIndex:0];
    [values setConstantValue:&all_features type:MTLDataTypeUInt atIndex:1];
    id<MTLFunction> full = [lib newFunctionWithName:@"GPUPass" constantValues:values error:&error];
    CHECK(full && !error);
    if (full) CHECK(![((NVMTLFunction *)full)->_spirv isEqualToData:serialized[0]]);
    [values setConstantValue:&zero type:MTLDataTypeUInt atIndex:0];
    [values setConstantValue:&zero type:MTLDataTypeUInt atIndex:1];
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    CHECK(![lib newFunctionWithName:@"GPUPass" constantValues:values error:&error] && error);
    unsetenv("NVMTL_AIR_COMPILER_FC");

    const unsigned live = mock->live_bos;
    for (id<MTLFunction> fragment in @[ps, enhanced]) @autoreleasepool {
        id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vs, fragment)
                                                                                error:&error];
        CHECK(pipeline && !error);
        if (!pipeline) return;
        const unsigned before = (unsigned)mock->total_submits;
        MTLTextureDescriptor *desc = make_tex_desc(16u, 8u, MTLPixelFormatBGRA8Unorm);
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> source = [dev newTextureWithDescriptor:desc];
        nvmtl_native_resource_info info = {0};
        CHECK(source && nvmtl_native_resource_get(((NVMTLTexture *)source)->_strictResource, &info) == 0);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:sd];
        CHECK(sampler);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, pipeline, MTLLoadActionDontCare);
        for (unsigned i = 0; i < 3u; i++)
            [enc setVertexBuffer:[dev newBufferWithLength:128u options:0] offset:0u atIndex:i];
        [enc setFragmentTexture:source atIndex:0];
        [enc setFragmentSamplerState:sampler atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        table_commit(cb, MTLCommandBufferStatusCompleted);
        CHECK_EQ(mock->total_submits, before + 1u);
        const render_submission *s = &submitted[before];
        CHECK_EQ(s->draws, 1u);
        CHECK_EQ(s->gs_count, 10u);
        uint32_t expected[16] = {0};
        const nvmtl_gfx11_tex2d_linear_desc tex = {
            info.gpu_va, info.size, NVMTL_GFX11_TEX_FMT_BGRA8_UNORM, 16u, 8u, 256u,
        };
        const nvmtl_g1_sampler_desc samp = {
            .min_filter = NVMTL_G1_FILTER_LINEAR, .mag_filter = NVMTL_G1_FILTER_LINEAR,
            .address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE, .address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE,
            .max_anisotropy = 1u,
        };
        CHECK_EQ(nvmtl_pm4_write_gfx11_tex2d_linear(&tex, expected), 0);
        CHECK_EQ(nvmtl_g1_exec_encode_sampler_desc(&samp, expected + 8), NVMTL_G1_EXEC_OK);
        CHECK(s->fs && !(s->fs & 63u) && memcmp(s->sample_table, expected, sizeof expected) == 0);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
    }
    CHECK_EQ(mock->live_bos, live);
    printf("EVIDENCE_OBJC_RENDER coredisplay=4/4 gpupass_wave=32 isa_bytes=%zu nvsc_cold_warm_equal=1 gpupass_capture=1 gpupass_available8_capture=1%c",
           isa_bytes, 10);
}

static void test_native_render_submission(id dev, id<MTLFunction> interp_fragment)
{
    CHECK_EQ(wp_d_test_lifecycle(), 0);
    nvmtl_native_mock_transport *mock = NULL;
    nvmtl_strict_device_ctx_t *context = wp_d_create_render_context(&mock, observe_render_submit);
    Ivar ctx_ivar = class_getInstanceVariable([dev class], "_strictNativeCtx");
    CHECK(context && ctx_ivar);
    if (!context || !ctx_ivar) { nvmtl_strict_device_ctx_destroy(context); return; }
    void *ctx_storage = (uint8_t *)(__bridge void *)dev + ivar_getOffset(ctx_ivar);
    memcpy(ctx_storage, &context, sizeof context);
    @autoreleasepool {
        spec_t spec;
        int32_t matrix_type, position_type;
        make_attribute_vertex(&spec, "objc_table_vertex", &matrix_type, &position_type);
        id<MTLFunction> table_vs = render_function(dev, &spec);
        MTLRenderPipelineDescriptor *table_desc = make_pipe_desc(table_vs, interp_fragment);
        for (unsigned invalid = 0; invalid < 5u; invalid++) {
            MTLVertexDescriptor *layout = table_layout();
            if (invalid == 0u) layout = nil;
            if (invalid == 1u) layout.attributes[0].format = MTLVertexFormatChar2;
            if (invalid == 2u) layout.layouts[4].stepFunction = MTLVertexStepFunctionPerPatch;
            if (invalid == 3u) layout.layouts[30].stride = 0u;
            if (invalid == 4u) layout.attributes[1].offset = 8u;
            table_desc.vertexDescriptor = layout;
            NSError *err = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:table_desc error:&err] == nil);
            CHECK([err.localizedDescription containsString:@"unsupported or missing vertex descriptor layout"]);
        }
        table_desc.vertexDescriptor = table_layout();
        NSError *err = nil;
        id<MTLRenderPipelineState> table_pso = [dev newRenderPipelineStateWithDescriptor:table_desc error:&err];
        CHECK(table_pso && !err);
        if (!table_pso) fprintf(stderr, "table pipeline: %s%c", err.localizedDescription.UTF8String, 10);
        table_desc.vertexDescriptor.layouts[30].stride = 0u;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        CHECK(queue && ((NVMTLCommandQueue *)queue)->_strictSubmitQueue);
        for (unsigned invalid = 0; invalid < 5u; invalid++) @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, table_pso, MTLLoadActionDontCare);
            id<MTLBuffer> color = [dev newBufferWithLength:invalid == 2u ? 59u : 128u options:0];
            uint8_t bytes[64] = {0};
            [enc setVertexBytes:bytes length:sizeof bytes atIndex:1];
            [enc setVertexBytes:bytes length:sizeof bytes atIndex:4];
            if (invalid != 0u) [enc setVertexBuffer:color offset:invalid == 3u ? 1u : 0u atIndex:30];
            if (invalid == 1u) [enc setVertexBuffer:nil offset:0 atIndex:30];
            if (invalid == 4u) [enc setVertexBuffer:color offset:0 atIndex:32];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK(cb.error != nil);
            [enc endEncoding];
            table_commit(cb, MTLCommandBufferStatusError);
            CHECK_EQ(mock->total_submits, 0u);
        }
        for (unsigned run = 0; run < 4u; run++) @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = native_encoder(dev, cb, table_pso, MTLLoadActionClear);
            id<MTLBuffer> first = [dev newBufferWithLength:128u options:0];
            id<MTLBuffer> second = [dev newBufferWithLength:128u options:0];
            id<MTLBuffer> matrix = [dev newBufferWithLength:128u options:0];
            uint8_t positions[36];
            memset(positions, 0x57, sizeof positions);
            [enc setVertexBuffer:first offset:0 atIndex:30];
            [enc setVertexBuffer:matrix offset:16u atIndex:1];
            [enc setVertexBytes:positions length:sizeof positions atIndex:4];
            memset(positions, 0, sizeof positions);
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc setVertexBuffer:second offset:0 atIndex:30];
            [enc setVertexBufferOffset:16u atIndex:30];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            CHECK(cb.error == nil);
            const unsigned base = (unsigned)mock->total_submits;
            if (run == 0u) continue; /* Abandon the recorded draws. */
            if (run == 2u) fail_at_submit = base + 1u;
            if (run == 3u) mock->wait_completes_pending = 0;
            table_commit(cb, run == 1u ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError);
            fail_at_submit = 0u;
            CHECK_EQ(mock->total_submits, base + (run == 2u ? 1u : 2u));
            const render_submission *a = &submitted[base], *b = &submitted[base + 1u];
            CHECK_EQ(a->gs_count, 8u);
            CHECK_EQ(b->gs_count, 8u);
            CHECK_EQ(a->draws, 2u);
            CHECK_EQ(b->draws, 1u);
            CHECK(a->table_va && !(a->table_va & 15u) && a->table_va < (UINT64_C(1) << 48));
            CHECK(a->table_va != b->table_va && b->table_va && !(b->table_va & 15u));
            CHECK_EQ(a->vs[0], buffer_va(matrix) + 16u);
            CHECK_EQ(b->vs[0], a->vs[0]);
            CHECK_EQ(a->table[0].buffer_va, buffer_va(first));
            CHECK_EQ(b->table[0].buffer_va, buffer_va(second));
            CHECK_EQ(a->table[0].offset, 4u);
            CHECK_EQ(b->table[0].offset, 20u);
            CHECK_EQ(a->table[0].stride, 20u);
            CHECK_EQ(b->table[0].stride, 20u);
            CHECK_EQ(a->table[1].stride, 12u);
            CHECK_EQ(a->table[1].offset, 4u);
            CHECK_EQ(b->table[1].buffer_va, a->table[1].buffer_va);
            const uint8_t zero[30u * sizeof a->table[0]] = {0};
            CHECK(memcmp(a->table + 2, zero, sizeof zero) == 0);
            CHECK(memcmp(b->table + 2, zero, sizeof zero) == 0);
            for (size_t i = 0; i < sizeof a->positions; i++) CHECK_EQ(a->positions[i], 0x57u);
            CHECK(memcmp(a->positions, b->positions, sizeof a->positions) == 0);
            if (run == 3u) {
                CHECK(nvmtl_native_mock_find_bo_va(mock, a->table_va));
                CHECK(nvmtl_native_mock_find_bo_va(mock, b->table_va));
                mock->wait_completes_pending = 1;
            } else {
                CHECK(!nvmtl_native_mock_find_bo_va(mock, a->table_va));
                CHECK(!nvmtl_native_mock_find_bo_va(mock, b->table_va));
            }
        }
        make_direct_vertex(&spec, "objc_direct_vertex");
        id<MTLFunction> direct_vs = render_function(dev, &spec);
        make_direct_fragment(&spec, "objc_direct_fragment", 0, 1);
        id<MTLFunction> direct_ps = render_function(dev, &spec);
        id<MTLRenderPipelineState> direct = [dev newRenderPipelineStateWithDescriptor:
            make_pipe_desc(direct_vs, direct_ps) error:&err];
        CHECK(direct && !err);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLTextureDescriptor *targetDesc = make_tex_desc(64u, 32u, MTLPixelFormatBGRA8Unorm);
        targetDesc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [dev newTextureWithDescriptor:targetDesc];
        CHECK(private_texture_va(target, mock));
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:
            make_pass(target, MTLLoadActionDontCare, MTLStoreActionStore)];
        CHECK(enc);
        [enc setRenderPipelineState:direct];
        uint64_t vas[4];
        for (unsigned i = 0; i < 4u; i++) {
            id<MTLBuffer> buffer = [dev newBufferWithLength:256u options:0];
            const NSUInteger offset = 16u * (i + 1u);
            vas[i] = buffer_va(buffer) + offset;
            CHECK(vas[i] > offset);
            if (i < 3u) [enc setVertexBuffer:buffer offset:offset atIndex:i];
            else [enc setFragmentBuffer:buffer offset:offset atIndex:0];
        }
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        const unsigned base = (unsigned)mock->total_submits;
        table_commit(cb, MTLCommandBufferStatusCompleted);
        CHECK_EQ(mock->total_submits, base + 1u);
        CHECK_EQ(submitted[base].gs_count, 10u);
        CHECK_EQ(submitted[base].table_va, 0u);
        CHECK_EQ(submitted[base].draws, 1u);
        for (unsigned i = 0; i < 3u; i++) CHECK_EQ(submitted[base].vs[i], vas[i]);
        CHECK_EQ(submitted[base].fs, vas[3]);
        dispatch_sync(((NVMTLCommandQueue *)queue)->_strictSubmitWork, ^{});
        test_private_blits(dev, queue, mock);
        test_sample_draws(dev, queue, mock, direct_vs);
        test_managed_storage(dev, queue, mock);
        test_backed_targets(dev, queue, direct, mock,
            (nvmtl_native_device *)nvmtl_strict_device_ctx_native_device(context));
        test_coredisplay(dev, queue, mock);
    }
    CHECK_EQ(mock->live_bos, 0u);
    nvmtl_strict_device_ctx_destroy(context);
    memset(ctx_storage, 0, sizeof context);
    CHECK_EQ(mock->live_bos, 0u);
    check_no_forbidden_runtime("native table and direct draws");
    printf("EVIDENCE_OBJC_RENDER native_submit table_draws=5 direct_draws=1 live_mock_bos=%u gpu_pixels_not_proven=1%c", mock->live_bos, 10);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 3) {
            fprintf(stderr, "usage: %s <temp-root> <libnullarc_air_nir.dylib> [real|double]\n", argv[0]);
            return 2;
        }
        const char *root = argv[1];
        const char *dylib = argv[2];
        const char *mode = argc >= 4 ? argv[3] : "double";
        NSString *rootNs = @(root);
        [[NSFileManager defaultManager] createDirectoryAtPath:rootNs
                                  withIntermediateDirectories:YES attributes:nil error:NULL];
        NSString *aircache = [rootNs stringByAppendingPathComponent:@"aircache"];
        [[NSFileManager defaultManager] createDirectoryAtPath:aircache
                                  withIntermediateDirectories:YES attributes:nil error:NULL];
        setenv("NVMTL_AIRCACHE", aircache.fileSystemRepresentation, 1);
        setenv("NVMTL_SPVCACHE_OFF", "1", 1);
        setenv("NVMTL_FCCACHE_OFF", "1", 1);
        setenv("NVMTL_LINKCACHE_OFF", "1", 1);
        setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
        setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
        setenv("NVMTL_AIR_STRICT", "1", 1);
        setenv("NVMTL_DIRECT_SASS", "0", 1);
        setenv("NVMTL_NVCONV", "0", 1);
        unsetenv("NVMTL_COMPUTE_BACKEND");
        unsetenv("NVMTL_AIR_COMPILER");
        unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
        unsetenv("NVMTL_AIR_COMPILER_TEX");
        unsetenv("NVMTL_AIR_COMPILER_PHASE15");
        unsetenv("NVMTL_AIR_COMPILER_ARGBUF");
        unsetenv("NVMTL_AIR_COMPILER_TEX3D");
        unsetenv("NVMTL_RENDER_G2_AIR_NIR");
        unsetenv("NVMTL_VENDOR_COMPILER");
        setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);

        Class devClass = NSClassFromString(@"NVMTLDevice");
        CHECK(devClass != Nil);
        if (!devClass) return 1;
        id dev = [devClass alloc];
        gNVMTLMainDevice = dev;
        CHECK(dev != nil);

        /* ---- 1. strict library load + VBO VS / constant PS functions ---- */
        fixture_t fvs, fps;
        build_vs(&fvs); build_ps(&fps);
        NSError *err = nil;
        const char *progname = getprogname();
        setprogname("WindowServer");
        const char *const disabled[] = { "off", "none", "0" };
        for (unsigned i = 0; i < sizeof disabled / sizeof disabled[0]; i++) {
            setenv("NVMTL_AIR_GRAPHICS_COMPILER", disabled[i], 1);
            nvmtl_air_strict_compile_result_t denied;
            CHECK_EQ(nvmtl_air_strict_compile_expected(fvs.data, fvs.size, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                "item327_vs_interp", aircache.fileSystemRepresentation, 0u, &denied), NVMTL_AIR_NIR_ERR_NOT_SELECTED);
            CHECK_EQ(denied.native_status, NVMTL_AIR_NIR_ERR_NOT_SELECTED);
            nvmtl_air_strict_compile_result_free(&denied);
        }
        CHECK_EQ(atomic_load(&g_dlopen_calls), 0);
        unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
        id<MTLLibrary> vlib = load_fixture_library(dev, &fvs, &err);
        CHECK(vlib != nil && err == nil);
        id<MTLLibrary> plib = load_fixture_library(dev, &fps, &err);
        CHECK(plib != nil && err == nil);
        if (!vlib || !plib) {
            fprintf(stderr, "library load failed: %s\n", err.localizedDescription.UTF8String ?: "(nil)");
            return 1;
        }
        id<MTLFunction> vfn = [vlib newFunctionWithName:@"item327_vs_interp"];
        id<MTLFunction> pfn = [plib newFunctionWithName:@"item327_ps_interp"];
        setprogname(progname);
        CHECK(vfn != nil && pfn != nil);
        if (!vfn || !pfn) return 1;
        CHECK([vfn isKindOfClass:[NVMTLFunction class]]);
        CHECK([pfn isKindOfClass:[NVMTLFunction class]]);
        CHECK_EQ([(NVMTLFunction *)vfn functionType], MTLFunctionTypeVertex);
        CHECK_EQ([(NVMTLFunction *)pfn functionType], MTLFunctionTypeFragment);
        CHECK(((NVMTLFunction *)vfn)->_spirv.length > NVMTL_AIR_NVSC_HEADER_BYTES);
        CHECK(((NVMTLFunction *)pfn)->_spirv.length > NVMTL_AIR_NVSC_HEADER_BYTES);
        check_no_forbidden_runtime("function creation");

        /* ---- 2. strict render PSO creation + descriptor negatives ---- */
        err = nil;
        id<MTLRenderPipelineState> psoObj =
            [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, pfn) error:&err];
        CHECK(psoObj != nil);
        CHECK(err == nil);
        CHECK([psoObj isKindOfClass:[NVMTLRenderPipelineState class]]);
        NVMTLRenderPipelineState *pso = (NVMTLRenderPipelineState *)psoObj;
        CHECK(pso->_strictOnly == YES);
        CHECK(pso->_strictPipeline != NULL);
        CHECK_STR([psoObj.label UTF8String], "item327_render");
        nvmtl_air_render_pipeline_info_t pinfo;
        memset(&pinfo, 0, sizeof pinfo);
        CHECK_EQ(nvmtl_air_render_pipeline_info(pso->_strictPipeline, &pinfo), NVMTL_AIR_RENDER_OK);
        CHECK_STR(pinfo.vs.entry_name, "item327_vs_interp");
        CHECK_STR(pinfo.ps.entry_name, "item327_ps_interp");
        CHECK_EQ(pinfo.has_vertex_buffer, 1u);
        CHECK_EQ(pinfo.vertex_buffer_binding, 1u);
        CHECK_EQ(pinfo.vertex_buffer_type_size, 32u);
        CHECK_EQ(pinfo.vertex_buffer_type_align, 16u);
        CHECK_EQ(pinfo.has_fragment_buffer, 0u);
        CHECK_EQ(pinfo.vs.wave_size, 32u);
        CHECK_EQ(pinfo.ps.wave_size, 32u);
        CHECK_EQ(pinfo.vs.num_outputs, 2u);
        CHECK_EQ(pinfo.vs.vs_param_exports, 1u);
        CHECK_EQ(pinfo.vs.vs_has_attr_ring, 1u);
        CHECK_EQ(pinfo.vs.attr_ring_sgpr_offset, 2u);
        CHECK_EQ(pinfo.vs.user_sgprs, 6u);
        CHECK_EQ(pinfo.vs.scratch_bytes_per_wave, 3072u);
        CHECK_EQ(pinfo.ps.num_outputs, 1u);
        CHECK_EQ(pinfo.ps.num_inputs, 1u);
        CHECK_EQ(pinfo.ps.spi_ps_input_cntl_count, 1u);
        CHECK_EQ(pinfo.ps.spi_ps_input_ena, 0x2u);
        CHECK_EQ(pinfo.ps.spi_ps_input_addr, 0x2u);
        CHECK_EQ(pinfo.ps.spi_ps_in_control, 0x8001u);
        CHECK_EQ(pinfo.ps.spi_baryc_cntl, 0x20000u);
        CHECK_EQ(pinfo.ps.user_sgprs, 0u);
        CHECK_EQ(pinfo.ps.spi_shader_col_format, 4u);
        CHECK_EQ(pinfo.ps.cb_shader_mask, 0xFu);
        if (strcmp(mode, "real") == 0) {
            CHECK_EQ(pinfo.vs.isa_bytes, 652u);
            CHECK_EQ(pinfo.ps.isa_bytes, 120u);
        } else {
            CHECK_EQ(pinfo.vs.isa_bytes, 12u);
            CHECK_EQ(pinfo.ps.isa_bytes, 8u);
        }
        {
            MTLRenderPipelineReflection *refl = nil;
            NSError *oerr = nil;
            id<MTLRenderPipelineState> pso2 =
                [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, pfn)
                                                 options:MTLPipelineOptionNone
                                              reflection:&refl error:&oerr];
            CHECK(pso2 != nil);
            CHECK(oerr == nil);
            NSError *oerr2 = nil;
            id<MTLRenderPipelineState> psoOpt =
                [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, pfn)
                                                 options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                              reflection:NULL error:&oerr2];
            CHECK(psoOpt == nil);
            CHECK(oerr2 != nil);
        }
        {
            NSError *e1 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:nil error:&e1] == nil);
            CHECK(e1 != nil);
            MTLRenderPipelineDescriptor *d = make_pipe_desc(vfn, pfn);
            d.fragmentFunction = nil;
            NSError *e2 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e2] == nil);
            CHECK(e2 != nil && [e2.localizedDescription containsString:@"vertex and fragment functions are required"]);
            NVMTLFunction *fake = [NVMTLFunction new];
            fake->_fname = @"fake"; fake->_stage = @"vertex";
            fake->_spirv = [NSData dataWithBytes:"SPV" length:3];
            NVMTLFunction *fakef = [NVMTLFunction new];
            fakef->_fname = @"fakef"; fakef->_stage = @"fragment";
            fakef->_spirv = [NSData dataWithBytes:"SPV" length:3];
            d = make_pipe_desc(fake, fakef);
            NSError *e3 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e3] == nil);
            CHECK(e3 != nil && [e3.localizedDescription containsString:@"render pipeline refused"]);
            d = make_pipe_desc(pfn, pfn);
            NSError *e4 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e4] == nil);
            CHECK(e4 != nil && [e4.localizedDescription containsString:@"stages disagree"]);
            d = make_pipe_desc(vfn, pfn);
            d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
            NSError *e5 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e5] == nil);
            CHECK(e5 != nil && [e5.localizedDescription containsString:@"single color attachment"]);
            d = make_pipe_desc(vfn, pfn);
            d.rasterSampleCount = 2;
            NSError *e6 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e6] == nil);
            CHECK(e6 != nil && [e6.localizedDescription containsString:@"single-sample"]);
            d = make_pipe_desc(vfn, pfn);
            d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            NSError *e7 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e7] == nil);
            CHECK(e7 != nil && [e7.localizedDescription containsString:@"depth/stencil attachments"]);
            d = make_pipe_desc(vfn, pfn);
            d.alphaToCoverageEnabled = YES;
            NSError *e8 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e8] == nil);
            CHECK(e8 != nil && [e8.localizedDescription containsString:@"alpha-to-coverage"]);
            d = make_pipe_desc(vfn, pfn);
            d.colorAttachments[0].blendingEnabled = YES;
            d.colorAttachments[0].rgbBlendOperation = (MTLBlendOperation)UINT32_MAX;
            NSError *e9 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e9] == nil);
            CHECK(e9 != nil && [e9.localizedDescription containsString:@"invalid or unsupported blend operation or factor"]);
            d = make_pipe_desc(vfn, pfn);
            d.colorAttachments[0].writeMask = (MTLColorWriteMask)0x10u;
            NSError *e10 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e10] == nil);
            CHECK(e10 != nil && [e10.localizedDescription containsString:@"invalid color write mask"]);
            d = make_pipe_desc(vfn, pfn);
            d.colorAttachments[0].pixelFormat = MTLPixelFormatBC1_RGBA;
            NSError *e11 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e11] == nil);
            CHECK(e11 != nil && [e11.localizedDescription containsString:@"pixelFormat=130"]);
            d = make_pipe_desc(vfn, pfn);
            MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
            vd.attributes[0].format = MTLVertexFormatFloat2;
            vd.attributes[0].bufferIndex = 0;
            vd.attributes[0].offset = 0;
            vd.layouts[0].stride = 8;
            d.vertexDescriptor = vd;
            NSError *e12 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e12] == nil);
            CHECK(e12 != nil && [e12.localizedDescription containsString:@"vertex input attributes"]);
            CHECK([e12.localizedDescription containsString:@"vertex-buffer/constant VS subset"]);
            d = make_pipe_desc(vfn, pfn);
            MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
            lf.functions = @[vfn];
            d.vertexLinkedFunctions = lf;
            NSError *e13 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e13] == nil);
            CHECK(e13 != nil && [e13.localizedDescription containsString:@"linked/private/binary functions"]);
        }
        /* Interface mismatch: interpolated-color VS paired with a legacy
         * constant PS must fail closed in production pipeline creation. */
        {
            fixture_t fleg;
            build_ps_legacy(&fleg);
            NSError *lerr = nil;
            id<MTLLibrary> llib = load_fixture_library(dev, &fleg, &lerr);
            CHECK(llib != nil && lerr == nil);
            id<MTLFunction> lfn = llib ? [llib newFunctionWithName:@"item327_ps_legacy"] : nil;
            CHECK(lfn != nil);
            if (lfn) {
                NSError *merr = nil;
                id<MTLRenderPipelineState> mpso =
                    [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, lfn) error:&merr];
                CHECK(mpso == nil);
                CHECK(merr != nil &&
                      [merr.localizedDescription containsString:@"strict AIR render pipeline refused"]);
                CHECK(merr != nil &&
                      [merr.localizedDescription containsString:@"stage interface"]);
            }
        }
        check_no_forbidden_runtime("render pipeline state");

        /* ---- 3. strict host-backed render texture + creation negatives ---- */
        const uint32_t TW = 64u, TH = 32u;
        const uint32_t pitch = 256u;
        const size_t tlen = (size_t)pitch * TH;
        uint8_t pattern[256 * 32];
        for (size_t i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
        const uint8_t *patp = pattern;
        id<MTLTexture> texObj = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
        CHECK(texObj != nil);
        CHECK([texObj isKindOfClass:[NVMTLTexture class]]);
        NVMTLTexture *tex = (NVMTLTexture *)texObj;
        CHECK(tex->_strictMem != NULL);
        CHECK_EQ(tex->_strictMemLen, tlen);
        CHECK_EQ(tex->_strictPitch, pitch);
        [texObj replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0
                    withBytes:pattern bytesPerRow:pitch];
        uint8_t readback[256 * 32];
        memset(readback, 0, sizeof readback);
        [texObj getBytes:readback bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, TW, TH)
             mipmapLevel:0];
        CHECK(memcmp(readback, pattern, sizeof pattern) == 0);
        {
            MTLTextureDescriptor *t = make_tex_desc(TW, TH, MTLPixelFormatBGRA8Unorm);
            t.sampleCount = 2;
            CHECK([dev newTextureWithDescriptor:t] == nil);
            t = make_tex_desc(TW, TH, MTLPixelFormatBGRA8Unorm);
            t.mipmapLevelCount = 2;
            CHECK([dev newTextureWithDescriptor:t] == nil);
            t = make_tex_desc(TW, TH, MTLPixelFormatBC1_RGBA);
            CHECK([dev newTextureWithDescriptor:t] == nil);
            t = make_tex_desc(TW, TH, MTLPixelFormatBGRA8Unorm);
            t.usage = MTLTextureUsageShaderWrite;
            CHECK([dev newTextureWithDescriptor:t] == nil);
        }
        {
            MTLTextureDescriptor *t = [MTLTextureDescriptor new]; t.textureType = MTLTextureType1D; t.width = 17; t.height = 1; t.depth = 1; t.mipmapLevelCount = 1; t.sampleCount = 1; t.arrayLength = 1; t.pixelFormat = MTLPixelFormatRGBA8Unorm;
            t.storageMode = MTLStorageModeShared; t.usage = MTLTextureUsageShaderRead;
            NVMTLTexture *one = (NVMTLTexture *)[dev newTextureWithDescriptor:t];
            CHECK(one != nil && one.width == 17 && one.height == 1 && one.textureType == MTLTextureType1D);
            uint8_t one_in[68], one_out[68]; for (NSUInteger i = 0; i < sizeof one_in; i++) one_in[i] = (uint8_t)(i * 3u);
            [one replaceRegion:MTLRegionMake1D(0, 17) mipmapLevel:0 withBytes:one_in bytesPerRow:0];
            memset(one_out, 0, sizeof one_out); [one getBytes:one_out bytesPerRow:0 fromRegion:MTLRegionMake1D(0, 17) mipmapLevel:0];
            CHECK(memcmp(one_in, one_out, sizeof one_in) == 0);
            [one getBytes:one_out bytesPerRow:0 fromRegion:MTLRegionMake1D(1, 3) mipmapLevel:0];
            CHECK(memcmp(one_in + 4, one_out, 12) == 0);
            t.width = 0; CHECK([dev newTextureWithDescriptor:t] == nil);
            t.width = NSUIntegerMax; CHECK([dev newTextureWithDescriptor:t] == nil);

            t = [MTLTextureDescriptor new]; t.textureType = MTLTextureType1DArray; t.width = 17; t.height = 1; t.depth = 1; t.mipmapLevelCount = 1; t.sampleCount = 1; t.arrayLength = 3; t.pixelFormat = MTLPixelFormatRGBA8Unorm;
            t.storageMode = MTLStorageModeShared; t.usage = MTLTextureUsageShaderRead;
            NVMTLTexture *array = (NVMTLTexture *)[dev newTextureWithDescriptor:t];
            CHECK(array != nil && array.arrayLength == 3 && array.textureType == MTLTextureType1DArray);
            uint8_t layer[68], layer_out[68]; memset(layer, 0x5a, sizeof layer);
            [array replaceRegion:MTLRegionMake1D(0, 17) mipmapLevel:0 slice:2 withBytes:layer bytesPerRow:0 bytesPerImage:0];
            memset(layer_out, 0, sizeof layer_out); [array getBytes:layer_out bytesPerRow:0 bytesPerImage:0 fromRegion:MTLRegionMake1D(0, 17) mipmapLevel:0 slice:2];
            CHECK(memcmp(layer, layer_out, sizeof layer) == 0);
            [array replaceRegion:MTLRegionMake1D(0, 17) mipmapLevel:0 slice:3 withBytes:layer bytesPerRow:0 bytesPerImage:0];
            [array getBytes:layer_out bytesPerRow:0 bytesPerImage:0 fromRegion:MTLRegionMake1D(0, 17) mipmapLevel:0 slice:3];
            CHECK(memcmp(layer, layer_out, sizeof layer) == 0);
            t.arrayLength = 0; CHECK([dev newTextureWithDescriptor:t] == nil);

            t = [MTLTextureDescriptor new]; t.textureType = MTLTextureType3D; t.width = 5; t.height = 4; t.depth = 3; t.mipmapLevelCount = 1; t.sampleCount = 1; t.arrayLength = 1; t.pixelFormat = MTLPixelFormatRGBA16Float;
            t.storageMode = MTLStorageModeShared; t.usage = MTLTextureUsageShaderRead;
            NVMTLTexture *volume = (NVMTLTexture *)[dev newTextureWithDescriptor:t];
            CHECK(volume != nil && volume.width == 5 && volume.height == 4 && volume.depth == 3);
            uint16_t voxels[5 * 4 * 3 * 4], voxels_out[5 * 4 * 3 * 4];
            for (NSUInteger i = 0; i < sizeof voxels / sizeof voxels[0]; i++) voxels[i] = (uint16_t)(i * 29u);
            [volume replaceRegion:MTLRegionMake3D(0, 0, 0, 5, 4, 3) mipmapLevel:0 slice:0 withBytes:voxels bytesPerRow:40 bytesPerImage:160];
            memset(voxels_out, 0, sizeof voxels_out); [volume getBytes:voxels_out bytesPerRow:40 bytesPerImage:160 fromRegion:MTLRegionMake3D(0, 0, 0, 5, 4, 3) mipmapLevel:0 slice:0];
            CHECK(memcmp(voxels, voxels_out, sizeof voxels) == 0);
            [volume getBytes:voxels_out bytesPerRow:40 bytesPerImage:160 fromRegion:MTLRegionMake3D(0, 0, 2, 5, 4, 2) mipmapLevel:0 slice:0];
            CHECK(memcmp(voxels, voxels_out, sizeof voxels) == 0);
            [volume getBytes:voxels_out bytesPerRow:NSUIntegerMax bytesPerImage:0 fromRegion:MTLRegionMake3D(0, 0, 0, 5, 4, 3) mipmapLevel:0 slice:0];
            CHECK(memcmp(voxels, voxels_out, sizeof voxels) == 0);

            t = [MTLTextureDescriptor new]; t.textureType = MTLTextureType2DArray; t.width = 7; t.height = 5; t.depth = 1; t.mipmapLevelCount = 1; t.sampleCount = 1; t.arrayLength = 2; t.pixelFormat = MTLPixelFormatRGBA8Unorm;
            t.storageMode = MTLStorageModeShared; t.usage = MTLTextureUsageShaderRead;
            NVMTLTexture *array2d = (NVMTLTexture *)[dev newTextureWithDescriptor:t];
            CHECK(array2d != nil && array2d.arrayLength == 2);
            CHECK_EQ(array2d->_strictPitch, 256u);
            CHECK_EQ(array2d->_strictSlicePitch, 1280u);
            uint8_t rows[7 * 5 * 4], rows_out[7 * 5 * 4]; memset(rows, 0xa7, sizeof rows);
            [array2d replaceRegion:MTLRegionMake2D(0, 0, 7, 5) mipmapLevel:0 slice:1 withBytes:rows bytesPerRow:28 bytesPerImage:140];
            memset(rows_out, 0, sizeof rows_out); [array2d getBytes:rows_out bytesPerRow:28 bytesPerImage:140 fromRegion:MTLRegionMake2D(0, 0, 7, 5) mipmapLevel:0 slice:1];
            CHECK(memcmp(rows, rows_out, sizeof rows) == 0);
            t.arrayLength = 0; CHECK([dev newTextureWithDescriptor:t] == nil);
            t.arrayLength = 2; t.textureType = MTLTextureTypeCube; CHECK([dev newTextureWithDescriptor:t] == nil);
            t = [MTLTextureDescriptor new]; t.textureType = MTLTextureType3D; t.width = 7; t.height = 5; t.depth = 0; t.mipmapLevelCount = 1; t.sampleCount = 1; t.arrayLength = 1; t.pixelFormat = MTLPixelFormatRGBA8Unorm;
            t.storageMode = MTLStorageModeShared; t.usage = MTLTextureUsageShaderRead; CHECK([dev newTextureWithDescriptor:t] == nil);
        }
        check_no_forbidden_runtime("render texture");

        /* ---- 4. valid strict vertex-buffer render encoder + offline capture ---- */
        uint8_t buf_a[ITEM327_REF_BUFFER_BYTES], buf_b[ITEM327_REF_BUFFER_BYTES];
        uint8_t buf_c[ITEM327_REF_BUFFER_BYTES];
        item327_ref_put_vertex(buf_a, 0u, -0.75f, -0.5f, 0.25f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f);
        item327_ref_put_vertex(buf_a, 1u,  0.75f, -0.5f, 0.25f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f);
        item327_ref_put_vertex(buf_a, 2u,  0.0f,   0.75f, 0.25f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        item327_ref_put_vertex(buf_b, 0u,  0.5f, -1.0f, -0.5f, 1.0f, 0.9f, 0.1f, 0.2f, 1.0f);
        item327_ref_put_vertex(buf_b, 1u, -0.5f, -1.0f, -0.5f, 2.0f, 0.1f, 0.8f, 0.3f, 1.0f);
        item327_ref_put_vertex(buf_b, 2u,  0.0f,  1.0f,  0.5f, 4.0f, 0.2f, 0.3f, 0.9f, 1.0f);
        item327_ref_put_vertex(buf_c, 0u, -0.75f, -0.5f, 0.25f, 1.0f, 0.2f, 0.3f, 0.4f, 0.5f);
        item327_ref_put_vertex(buf_c, 1u,  0.75f, -0.5f, 0.25f, 1.0f, 0.6f, 0.7f, 0.8f, 0.9f);
        item327_ref_put_vertex(buf_c, 2u,  0.0f,   0.75f, 0.25f, 1.0f, 1.0f, 0.9f, 0.1f, 0.3f);
        uint64_t covA = 0u, covB = 0u, covC = 0u;
        double areaA = 0.0, areaB = 0.0, areaC = 0.0;
        int signA = 0, signB = 0, signC = 0;
        cpu_reference_evidence(buf_a, "A", &covA, &areaA, &signA);
        cpu_reference_evidence(buf_b, "B", &covB, &areaB, &signB);
        cpu_reference_evidence(buf_c, "C", &covC, &areaC, &signC);
        CHECK(signA != signB);
        CHECK(areaA != areaB);
        CHECK(covA != covB && covA > 0u && covB > 0u);
        CHECK(covC == covA && areaC == areaA);

        id<MTLCommandQueue> qObj = [dev newCommandQueue];
        CHECK(qObj != nil);
        NVMTLCommandQueue *mq = (NVMTLCommandQueue *)qObj;
        CHECK(mq->_strict == YES);
        {
            id<MTLCommandBuffer> cbObj = [qObj commandBuffer];
            CHECK(cbObj != nil);
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cbObj;
            CHECK(mcb->_strictCapture != NULL);
            CHECK(mcb->_strictRenderCapture == NULL);
            __weak NVMTLRenderPipelineState *weakPS = nil;
            __weak NVMTLTexture *weakTex = nil;
            __weak NVMTLBuffer *weakVB = nil;
            id<MTLRenderCommandEncoder> encObj = nil;
            @autoreleasepool {
                NSError *perr = nil;
                id<MTLRenderPipelineState> localPso =
                    [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, pfn) error:&perr];
                CHECK(localPso != nil && perr == nil);
                weakPS = (NVMTLRenderPipelineState *)localPso;
                id<MTLTexture> localTex = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
                CHECK(localTex != nil);
                [localTex replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0
                              withBytes:pattern bytesPerRow:pitch];
                weakTex = (NVMTLTexture *)localTex;
                id<MTLBuffer> localVB = make_vertex_buffer(dev, buf_a);
                CHECK(localVB != nil);
                weakVB = (NVMTLBuffer *)localVB;
                encObj = [cbObj renderCommandEncoderWithDescriptor:make_pass(localTex, MTLLoadActionDontCare, MTLStoreActionStore)];
                CHECK(encObj != nil);
                CHECK([encObj isKindOfClass:[NVMTLRenderCommandEncoder class]]);
                [encObj setRenderPipelineState:localPso];
                [encObj setViewport:(MTLViewport){ 0.0, 0.0, (double)TW, (double)TH, 0.0, 1.0 }];
                [encObj setScissorRect:(MTLScissorRect){ 0, 0, TW, TH }];
                [encObj setVertexBuffer:localVB offset:0 atIndex:1];
                /* local objects drop here: CB/capture retention keeps them alive. */
            }
            CHECK(weakPS != nil);
            CHECK(weakTex != nil);
            CHECK(weakVB != nil);
            [encObj drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            NVMTLCommandBuffer *mcb2 = (NVMTLCommandBuffer *)cbObj;
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb2->_strictRenderCapture), 1u);
            nvmtl_air_render_draw_record_t rec;
            memset(&rec, 0, sizeof rec);
            CHECK_EQ(nvmtl_air_render_capture_draw_record(mcb2->_strictRenderCapture, 0u, &rec),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(rec.vertex_buffer_count, 1u);
            CHECK_EQ(rec.vertex_binding, 1u);
            CHECK_EQ(rec.vertex_offset, 0u);
            CHECK_EQ(rec.vertex_length, ITEM327_REF_BUFFER_BYTES);
            CHECK_EQ(rec.vertex_required, ITEM327_REF_BUFFER_BYTES);
            CHECK_EQ(rec.fragment_buffer_count, 0u);
            CHECK_EQ(rec.g1_draws_emitted, 1u);
            CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
            CHECK_EQ(rec.g1_emitted_clear_quad, 0u);
            CHECK_EQ(rec.pipeline.has_vertex_buffer, 1u);
            CHECK_EQ(rec.pipeline.vertex_buffer_binding, 1u);
            CHECK_EQ(rec.pipeline.vertex_buffer_type_size, 32u);
            CHECK_EQ(rec.pipeline.vs.num_outputs, 2u);
            CHECK_EQ(rec.pipeline.vs.vs_param_exports, 1u);
            CHECK_EQ(rec.pipeline.vs.vs_has_attr_ring, 1u);
            CHECK_EQ(rec.pipeline.vs.attr_ring_sgpr_offset, 2u);
            CHECK_EQ(rec.pipeline.ps.num_inputs, 1u);
            CHECK_EQ(rec.pipeline.ps.spi_ps_input_cntl_count, 1u);
            CHECK_EQ(rec.pipeline.ps.spi_ps_input_ena, 0x2u);
            CHECK_EQ(rec.pipeline.ps.spi_ps_input_addr, 0x2u);
            CHECK_EQ(rec.pipeline.ps.spi_ps_in_control, 0x8001u);
            CHECK_EQ(rec.pipeline.ps.spi_baryc_cntl, 0x20000u);
            CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_RENDER_MAX_PM4_DWORDS);
            CHECK_STR(rec.pipeline.vs.entry_name, "item327_vs_interp");
            CHECK_STR(rec.pipeline.ps.entry_name, "item327_ps_interp");
            CHECK_EQ(rec.vertex_resource_id, (uint64_t)(uintptr_t)(NVMTLBuffer *)weakVB);
            uint32_t vrefs = 0u;
            CHECK_EQ(nvmtl_air_render_capture_resource_refs(mcb2->_strictRenderCapture,
                                                            rec.vertex_resource_id, &vrefs),
                     NVMTL_AIR_RENDER_OK);
            CHECK(vrefs >= 2u);
            char cerr[256]; cerr[0] = 0;
            [encObj endEncoding];
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb2->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            NVMTLTexture *wt = (NVMTLTexture *)weakTex;
            NVMTLBuffer *wb = (NVMTLBuffer *)weakVB;
            CHECK(wt != nil && wt->_strictMem != NULL);
            CHECK(wb != nil && wb->_strictMem != NULL);
            uint8_t cur[256 * 32];
            memset(cur, 0, sizeof cur);
            [wt getBytes:cur bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0];
            CHECK(memcmp(cur, pattern, sizeof pattern) == 0);
            commit_expect_refusal(cbObj, "strict AIR offline capture validated", 1, 1, "valid VBO render commit");
            CHECK([cbObj.error.localizedDescription containsString:@"interpolated vertex-color triangle geometry verified by CPU barycentric reference over decoded VS/PS semantics only"]);
            CHECK([cbObj.error.localizedDescription containsString:@"GPU pixels not claimed"]);
            CHECK(![cbObj.error.localizedDescription containsString:@"degenerate triangle"]);
            memset(cur, 0, sizeof cur);
            [wt getBytes:cur bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0];
            CHECK(memcmp(cur, pattern, sizeof pattern) == 0); /* no GPU write */
            CHECK(memcmp(wb->_strictMem, buf_a, sizeof buf_a) == 0); /* no GPU write */
            printf("EVIDENCE_OBJC_RENDER interp mode=%s vs_isa=%u vs_fnv=%016llx ps_isa=%u "
                   "ps_fnv=%016llx user_sgprs=%u binding=%u size=%u align=%u "
                   "vs_exports=%u attr_ring=%u attr_off=%u ps_inputs=%u ps_cntl=%u "
                   "spi_vs_out_config=%u spi_ps_ena=%u spi_ps_addr=%u spi_ps_in_control=%u "
                   "spi_baryc=%u scratch=%u vb_required=%llu pm4_dwords=%u load=%u "
                   "clear_quad=%u covA=%llu cpu_reference_only=1 gpu_pixels_not_proven=1\n",
                   mode, rec.pipeline.vs.isa_bytes,
                   (unsigned long long)rec.pipeline.vs.isa_fnv1a64,
                   rec.pipeline.ps.isa_bytes,
                   (unsigned long long)rec.pipeline.ps.isa_fnv1a64,
                   rec.pipeline.vs.user_sgprs, rec.pipeline.vertex_buffer_binding,
                   rec.pipeline.vertex_buffer_type_size, rec.pipeline.vertex_buffer_type_align,
                   rec.pipeline.vs.vs_param_exports, rec.pipeline.vs.vs_has_attr_ring,
                   rec.pipeline.vs.attr_ring_sgpr_offset, rec.pipeline.ps.num_inputs,
                   rec.pipeline.ps.spi_ps_input_cntl_count,
                   rec.pipeline.vs.spi_vs_out_config, rec.pipeline.ps.spi_ps_input_ena,
                   rec.pipeline.ps.spi_ps_input_addr, rec.pipeline.ps.spi_ps_in_control,
                   rec.pipeline.ps.spi_baryc_cntl, rec.pipeline.vs.scratch_bytes_per_wave,
                   (unsigned long long)rec.vertex_required, rec.pm4_dwords,
                   rec.load_action, rec.g1_emitted_clear_quad, (unsigned long long)covA);
            check_no_forbidden_runtime("valid VBO render commit");
        }

        /* ---- 5. second vertex buffer input (w=2, reversed winding) ---- */
        {
            id<MTLCommandBuffer> cbObj = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cbObj;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLBuffer> vb = make_vertex_buffer(dev, buf_b);
            CHECK(t && vb);
            id<MTLRenderCommandEncoder> e =
                [cbObj renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:psoObj];
            [e setVertexBuffer:vb offset:0 atIndex:1];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            nvmtl_air_render_draw_record_t rec;
            CHECK_EQ(nvmtl_air_render_capture_draw_record(mcb->_strictRenderCapture, 0u, &rec),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(rec.vertex_buffer_count, 1u);
            CHECK_EQ(rec.vertex_required, ITEM327_REF_BUFFER_BYTES);
            [e endEncoding];
            char cerr[256]; cerr[0] = 0;
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            commit_expect_refusal(cbObj, "strict AIR offline capture validated", 1, 1, "input B render commit");
            CHECK(memcmp(vb.contents, buf_b, sizeof buf_b) == 0);
            CHECK(covB != covA && areaB != areaA);
            printf("EVIDENCE_OBJC_RENDER interpb mode=%s vb_required=%llu pm4_dwords=%u "
                   "covB=%llu cov_changed=1 winding_flipped=1 w=1,2,4 cpu_reference_only=1 "
                   "gpu_pixels_not_proven=1\n",
                   mode, (unsigned long long)rec.vertex_required, rec.pm4_dwords,
                   (unsigned long long)covB);
        }

        /* ---- 5b. third buffer input: geometry unchanged, colors changed ---- */
        {
            id<MTLCommandBuffer> cbObj = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cbObj;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLBuffer> vb = make_vertex_buffer(dev, buf_c);
            CHECK(t && vb);
            id<MTLRenderCommandEncoder> e =
                [cbObj renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:psoObj];
            [e setVertexBuffer:vb offset:0 atIndex:1];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            nvmtl_air_render_draw_record_t rec;
            CHECK_EQ(nvmtl_air_render_capture_draw_record(mcb->_strictRenderCapture, 0u, &rec),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(rec.vertex_required, ITEM327_REF_BUFFER_BYTES);
            [e endEncoding];
            char cerr[256]; cerr[0] = 0;
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            commit_expect_refusal(cbObj, "strict AIR offline capture validated", 1, 1, "color C render commit");
            CHECK(memcmp(vb.contents, buf_c, sizeof buf_c) == 0);
            CHECK(covC == covA && areaC == areaA);
            printf("EVIDENCE_OBJC_RENDER interpc mode=%s covC=%llu cov_same_as_A=1 "
                   "color_changed=1 vertex_buffer_unchanged=1 cpu_reference_only=1 "
                   "gpu_pixels_not_proven=1\n",
                   mode, (unsigned long long)covC);
        }

        /* ---- 6. clear load-action path with a vertex buffer ---- */
        {
            id<MTLCommandBuffer> cbObj = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cbObj;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatRGBA8Unorm);
            id<MTLBuffer> vb = make_vertex_buffer(dev, buf_a);
            CHECK(t && vb);
            id<MTLRenderCommandEncoder> e =
                [cbObj renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionClear, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:psoObj];
            [e setVertexBuffer:vb offset:0 atIndex:1];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            nvmtl_air_render_draw_record_t rec;
            CHECK_EQ(nvmtl_air_render_capture_draw_record(mcb->_strictRenderCapture, 0u, &rec),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(rec.load_action, NVMTL_AIR_RENDER_LOAD_CLEAR);
            CHECK_EQ(rec.g1_emitted_clear_quad, 1u);
            CHECK_EQ(rec.g1_draws_emitted, 2u);
            [e endEncoding];
            char cerr[256]; cerr[0] = 0;
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            commit_expect_refusal(cbObj, "strict AIR offline capture validated", 1, 1, "clear VBO render commit");
            check_no_forbidden_runtime("clear VBO render commit");
        }

        /* ---- 7. vertex buffer binding negatives ---- */
        {
            struct { int kind; const char *needle; } cases[] = {
                { 0, "required buffer unbound" },      /* missing binding */
                { 1, "required buffer unbound" },      /* wrong index 0 */
                { 2, "required buffer unbound" },      /* bound only at fragment stage */
                { 3, "binding offset misaligned" },    /* offset 8 */
                { 4, "binding range invalid" },        /* offset 16 in 48-byte buffer */
                { 5, "binding range invalid" },        /* 47-byte buffer */
                { 6, "required buffer unbound" },      /* nil buffer */
                { 7, "out-of-range index" },           /* index 32 */
                { 8, "no strict host backing" },       /* foreign NVMTLBuffer */
            };
            for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
                id<MTLCommandBuffer> cb = [qObj commandBuffer];
                NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
                id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
                NSUInteger blen = (cases[k].kind == 5) ? ITEM327_REF_BUFFER_BYTES - 1u
                                                       : ITEM327_REF_BUFFER_BYTES;
                id<MTLBuffer> b = [dev newBufferWithLength:blen options:MTLResourceStorageModeShared];
                id<MTLRenderCommandEncoder> e =
                    [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
                CHECK(e != nil);
                [e setRenderPipelineState:psoObj];
                switch (cases[k].kind) {
                case 0: break;
                case 1: [e setVertexBuffer:b offset:0 atIndex:0]; break;
                case 2: [e setFragmentBuffer:b offset:0 atIndex:1]; break;
                case 3: [e setVertexBuffer:b offset:8 atIndex:1]; break;
                case 4: [e setVertexBuffer:b offset:16 atIndex:1]; break;
                case 5: [e setVertexBuffer:b offset:0 atIndex:1]; break;
                case 6: [e setVertexBuffer:nil offset:0 atIndex:1]; break;
                case 7: [e setVertexBuffer:b offset:0 atIndex:32]; break;
                case 8: { NVMTLBuffer *fake = [NVMTLBuffer new]; [e setVertexBuffer:fake offset:0 atIndex:1]; break; }
                default: break;
                }
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 0u);
                CHECK(cb.error != nil);
                if (cb.error && ![cb.error.localizedDescription containsString:@(cases[k].needle)]) {
                    fprintf(stderr, "FAIL vertex binding case %zu: missing '%s' in '%s'\n", k,
                            cases[k].needle, cb.error.localizedDescription.UTF8String ?: "");
                    g_failures++;
                }
                g_checks++;
                [e endEncoding];
                commit_expect_refusal(cb, cases[k].needle, 1, 1, "vertex binding negative commit");
            }
        }

        /* ---- 8. invalid pass / state / order / lifecycle negatives ---- */
        {
            pass_neg(dev, qObj, 0, "nil descriptor", "nil render pass commit");
            pass_neg(dev, qObj, 1, "only one color attachment", "multi-attachment render pass commit");
            pass_neg(dev, qObj, 2, "depth/stencil attachments", "depth render pass commit");
            pass_neg(dev, qObj, 3, "resolve textures", "resolve render pass commit");
            pass_neg(dev, qObj, 4, "array render targets", "array render pass commit");
            pass_neg(dev, qObj, 5, "visibility queries", "visibility render pass commit");
            pass_neg(dev, qObj, 6, "level/slice/depthPlane", "attachment level render pass commit");
            pass_neg(dev, qObj, 7, "load/store action", "store action render pass commit");
            pass_neg(dev, qObj, 8, "no strict host backing", "foreign texture render pass commit");
        }
        {
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLRenderCommandEncoder> e =
                [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            NVMTLRenderPipelineState *fakePs = [NVMTLRenderPipelineState new];
            [e setRenderPipelineState:fakePs];
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"requires a strict native NVSC render pipeline state"]);
            [e endEncoding];
            commit_expect_refusal(cb, "requires a strict native NVSC render pipeline state", 1, 1,
                                  "fake render pipeline commit");
        }
        {
            neg_case(dev, qObj, nil, "no pipeline set", "draw before pipeline",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                     });
            neg_case(dev, qObj, psoObj, "viewport is outside", "viewport bounds",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setViewport:(MTLViewport){ 0.0, 0.0, 65.0, 32.0, 0.0, 1.0 }];
                     });
            neg_case(dev, qObj, psoObj, "scissor rect is empty or outside", "scissor bounds",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setScissorRect:(MTLScissorRect){ 60, 0, 8, 32 }];
                     });
            neg_case(dev, qObj, psoObj, "unsupported primitive type", "draw line",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:3];
                     });
            neg_case(dev, qObj, psoObj, "draw vertex range invalid", "draw count 2",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:2];
                     });
            neg_case(dev, qObj, psoObj, "draw instance parameters invalid", "draw instances",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:0];
                     });
            neg_case(dev, qObj, psoObj, "setVertexBytes refused", "vertex bytes",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setVertexBytes:patp length:0 atIndex:0];
                     });
            neg_case(dev, qObj, psoObj, "setFragmentBytes refused", "fragment bytes",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setFragmentBytes:patp length:16 atIndex:31];
                     });
            neg_case(dev, qObj, psoObj, "invalid T0 texture binding", "fragment texture",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setFragmentTexture:texObj atIndex:0];
                     });
            neg_case(dev, qObj, psoObj, "invalid S0 sampler binding", "fragment sampler",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setFragmentSamplerState:[NVMTLSamplerState new] atIndex:0];
                     });
            neg_case(dev, qObj, psoObj, "indexed draw range or offset alignment", "misaligned indexed draw",
                     ^(id<MTLRenderCommandEncoder> e) {
                         id<MTLBuffer> idxb = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
                         [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                                      indexBuffer:idxb indexBufferOffset:1 instanceCount:1 baseVertex:0 baseInstance:0];
                     });
            neg_case(dev, qObj, psoObj, "invalid setCullMode state", "cull",
                     ^(id<MTLRenderCommandEncoder> e) { [e setCullMode:(MTLCullMode)3u]; });
            neg_case(dev, qObj, psoObj, "invalid setTriangleFillMode state", "fill",
                     ^(id<MTLRenderCommandEncoder> e) { [e setTriangleFillMode:(MTLTriangleFillMode)2u]; });
            neg_case(dev, qObj, psoObj, "invalid blend color", "blend color",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setBlendColorRed:__builtin_nanf("") green:0.0 blue:0.0 alpha:1.0];
                     });
            neg_case(dev, qObj, psoObj, "setVertexBufferOffset is not supported", "vertex buffer offset",
                     ^(id<MTLRenderCommandEncoder> e) { [e setVertexBufferOffset:0 atIndex:1]; });
        }
        {
            /* EndEncoding/order/lifetime negatives with a real bound VBO draw. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLBuffer> vb = make_vertex_buffer(dev, buf_a);
            id<MTLRenderCommandEncoder> e =
                [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:psoObj];
            [e setVertexBuffer:vb offset:0 atIndex:1];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            [e endEncoding];
            [e setViewport:(MTLViewport){ 0.0, 0.0, 64.0, 32.0, 0.0, 1.0 }];
            CHECK(cb.error != nil && [cb.error.localizedDescription containsString:@"operation after endEncoding is refused"]);
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            char cerr[256]; cerr[0] = 0;
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            commit_expect_refusal(cb, "operation after endEncoding is refused", 1, 1,
                                  "after-end VBO render commit");
        }
        {
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLBuffer> vb = make_vertex_buffer(dev, buf_a);
            id<MTLRenderCommandEncoder> e =
                [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            [e setRenderPipelineState:psoObj];
            [e setVertexBuffer:vb offset:0 atIndex:1];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            commit_expect_refusal(cb, "endEncoding is required before commit", 1, 1,
                                  "open VBO render encoder commit");
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
        }
        {
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLRenderCommandEncoder> e =
                [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            [e endEncoding];
            commit_expect_refusal(cb, "strict AIR offline capture refused (capture empty)", 1, 1,
                                  "empty render capture commit");
        }
        {
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            MTLRenderPassDescriptor *rp = make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore);
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            CHECK(e != nil);
            CHECK([cb renderCommandEncoderWithDescriptor:rp] == nil);
            CHECK(cb.error != nil && [cb.error.localizedDescription containsString:@"has an active encoder"]);
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 0u);
            [e endEncoding];
            commit_expect_refusal(cb, "has an active encoder", 1, 1,
                                  "second render pass commit");
        }
        {
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLBuffer> vb = make_vertex_buffer(dev, buf_a);
            id<MTLRenderCommandEncoder> e =
                [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:psoObj];
            [e setVertexBuffer:vb offset:0 atIndex:1];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            NSError *perr = nil;
            id<MTLRenderPipelineState> pso2 =
                [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, pfn) error:&perr];
            CHECK(pso2 != nil && perr == nil);
            [e setRenderPipelineState:pso2];
            CHECK(cb.error != nil && [cb.error.localizedDescription containsString:@"switching render pipeline after a recorded draw"]);
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            [e endEncoding];
            char cerr[256]; cerr[0] = 0;
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            commit_expect_refusal(cb, "switching render pipeline after a recorded draw", 1, 1,
                                  "pipeline switch VBO render commit");
        }

        if (strcmp(mode, "real") == 0) test_native_render_submission(dev, pfn);
        CHECK_EQ(atomic_load(&g_dlopen_bad), 0);
        CHECK_EQ(atomic_load(&g_dlsym_bad), 0);
        CHECK_EQ(atomic_load(&g_spawn_calls), 0);
        CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
        {
            const uint32_t nimg = _dyld_image_count();
            uint32_t forbidden_images = 0u, nir_images = 0u;
            for (uint32_t i = 0; i < nimg; i++) {
                const char *name = _dyld_get_image_name(i);
                if (!name) continue;
                if (strstr(name, "libnullarc_air_nir.dylib")) nir_images++;
                if (strstr(name, "libLLVM") || strstr(name, "libvulkan") ||
                    strstr(name, "metal2vulkan") || strstr(name, "Turnip") ||
                    strstr(name, "turnip") || strstr(name, "libnvmtl_translate"))
                    forbidden_images++;
            }
            CHECK_EQ(forbidden_images, 0u);
            CHECK_EQ(nir_images, 1u);
            CHECK(dlsym(RTLD_DEFAULT, "vkCreateInstance") == NULL);
            printf("EVIDENCE_OBJC_DEPS mode=%s dlopen=%d dlsym=%d spawn=%d "
                   "dlopen_bad=%d dlsym_bad=%d loaded_images=%u nir_images=%u "
                   "forbidden_images=%u vkcreateinstance_absent=1\n",
                   mode, atomic_load(&g_dlopen_calls), atomic_load(&g_dlsym_calls),
                   atomic_load(&g_spawn_calls), atomic_load(&g_dlopen_bad),
                   atomic_load(&g_dlsym_bad), nimg, nir_images, forbidden_images);
        }
        printf("test_item327_objc_strict_render: %s (%d checks) mode=%s dlopen=%d dlsym=%d\n",
               g_failures ? "FAIL" : "PASS", g_checks, mode,
               atomic_load(&g_dlopen_calls), atomic_load(&g_dlsym_calls));
        return g_failures ? 1 : 0;
    }
}
