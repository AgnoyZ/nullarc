/*
 * NullArc - Item 325 macOS CPU-only production Objective-C render integration test.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Executes the real production Objective-C methods compiled from the
 * NVMTLDevice.m umbrella translation unit in strict NVMTL_AIR_STRICT=1 mode:
 * library loading, constant VS/PS function creation, strict render PSO
 * creation (descriptor + options/reflection entry), host-backed strict render
 * texture creation, render pass encoder, pipeline/buffer/viewport/scissor/draw,
 * endEncoding and command-buffer commit refusal with callbacks. Fixtures are
 * original hand-authored constant VS/PS bitcode (no real Apple AIR). Only the
 * hardware and external frontend boundary are isolated: no device init, no
 * Metal GPU/IOKit, no Vulkan/RADV, no GPU submission. Dynamic loader/subprocess
 * edges are instrumented to prove no LLVM, air-opt, legacy translator or
 * Vulkan/RADV fallback is attempted.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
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
#include "nvmtl_air_render_capture.h"
#include "item325_air_fixture.h"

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
        "translate", "libvulkan", "vulkan", "Vk", "radeon", "Radeon",
        "turnip", "Turnip", "libnvk", "IOKit"
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        if (strstr(p, bad[i])) return 1;
    return strstr(p, "libnullarc_air_nir.dylib") == NULL;
}

void *item323_dlopen(const char *path, int mode)
{
    atomic_fetch_add(&g_dlopen_calls, 1);
    if (path) {
        snprintf(g_last_dlopen, sizeof g_last_dlopen, "%s", path);
    } else {
        g_last_dlopen[0] = 0;
    }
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
    make_item325_vs(&s, "item325_vs_const");
    build_fixture(&s, fx);
}
static void build_ps(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    make_item325_ps(&s, "item325_ps_const");
    build_fixture(&s, fx);
}
static void build_psb(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    make_item325_ps_buf(&s, "item325_ps_buf");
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
    d.label = @"item325_render";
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

        /* ---- 1. strict library load + VS/PS functions ---- */
        fixture_t fvs, fps, fpsb;
        build_vs(&fvs); build_ps(&fps); build_psb(&fpsb);
        NSError *err = nil;
        id<MTLLibrary> vlib = load_fixture_library(dev, &fvs, &err);
        CHECK(vlib != nil && err == nil);
        id<MTLLibrary> plib = load_fixture_library(dev, &fps, &err);
        CHECK(plib != nil && err == nil);
        id<MTLLibrary> blib = load_fixture_library(dev, &fpsb, &err);
        CHECK(blib != nil && err == nil);
        if (!vlib || !plib || !blib) {
            fprintf(stderr, "library load failed: %s\n", err.localizedDescription.UTF8String ?: "(nil)");
            return 1;
        }
        id<MTLFunction> vfn = [vlib newFunctionWithName:@"item325_vs_const"];
        id<MTLFunction> pfn = [plib newFunctionWithName:@"item325_ps_const"];
        id<MTLFunction> bfn = [blib newFunctionWithName:@"item325_ps_buf"];
        CHECK(vfn != nil && pfn != nil && bfn != nil);
        if (!vfn || !pfn || !bfn) return 1;
        CHECK([vfn isKindOfClass:[NVMTLFunction class]]);
        CHECK([pfn isKindOfClass:[NVMTLFunction class]]);
        CHECK_EQ([(NVMTLFunction *)vfn functionType], MTLFunctionTypeVertex);
        CHECK_EQ([(NVMTLFunction *)pfn functionType], MTLFunctionTypeFragment);
        CHECK_EQ([(NVMTLFunction *)bfn functionType], MTLFunctionTypeFragment);
        CHECK(((NVMTLFunction *)vfn)->_spirv.length > NVMTL_AIR_NVSC_HEADER_BYTES);
        CHECK(((NVMTLFunction *)pfn)->_spirv.length > NVMTL_AIR_NVSC_HEADER_BYTES);
        check_no_forbidden_runtime("function creation");

        /* ---- 2. strict render PSO creation ---- */
        err = nil;
        MTLRenderPipelineDescriptor *pd = make_pipe_desc(vfn, pfn);
        id<MTLRenderPipelineState> psoObj = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        CHECK(psoObj != nil);
        CHECK(err == nil);
        CHECK([psoObj isKindOfClass:[NVMTLRenderPipelineState class]]);
        NVMTLRenderPipelineState *pso = (NVMTLRenderPipelineState *)psoObj;
        CHECK(pso->_strictOnly == YES);
        CHECK(pso->_strictPipeline != NULL);
        CHECK_STR([psoObj.label UTF8String], "item325_render");
        nvmtl_air_render_pipeline_info_t pinfo;
        memset(&pinfo, 0, sizeof pinfo);
        CHECK_EQ(nvmtl_air_render_pipeline_info(pso->_strictPipeline, &pinfo), NVMTL_AIR_RENDER_OK);
        CHECK_STR(pinfo.vs.entry_name, "item325_vs_const");
        CHECK_STR(pinfo.ps.entry_name, "item325_ps_const");
        CHECK_EQ(pinfo.has_fragment_buffer, 0u);
        CHECK_EQ(pinfo.vs.wave_size, 32u);
        CHECK_EQ(pinfo.ps.wave_size, 32u);
        CHECK_EQ(pinfo.vs.num_outputs, 1u);
        CHECK_EQ(pinfo.ps.num_outputs, 1u);
        CHECK_EQ(pinfo.ps.spi_shader_col_format, 4u);
        CHECK_EQ(pinfo.ps.cb_shader_mask, 0xFu);
        CHECK_EQ(pinfo.vs.user_sgprs, 0u);
        CHECK_EQ(pinfo.ps.user_sgprs, 0u);
        if (strcmp(mode, "real") == 0) {
            CHECK_EQ(pinfo.vs.isa_bytes, 80u);
            CHECK_EQ(pinfo.ps.isa_bytes, 28u);
        } else {
            CHECK_EQ(pinfo.vs.isa_bytes, 8u);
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
            CHECK([pso2 isKindOfClass:[NVMTLRenderPipelineState class]]);
        }
        {
            NSError *oerr = nil;
            id<MTLRenderPipelineState> psoOpt =
                [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, pfn)
                                                 options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                              reflection:NULL error:&oerr];
            CHECK(psoOpt == nil);
            CHECK(oerr != nil);
            CHECK([oerr.localizedDescription containsString:@"render pipeline options are not supported"]);
        }
        {
            /* Negative descriptor combinations fail closed with no fallback. */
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
            /* Wrong stage function types. */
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
            d = make_pipe_desc(vfn, pfn);
            MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
            lf.functions = @[vfn];
            d.vertexLinkedFunctions = lf;
            NSError *e13 = nil;
            CHECK([dev newRenderPipelineStateWithDescriptor:d error:&e13] == nil);
            CHECK(e13 != nil && [e13.localizedDescription containsString:@"linked/private/binary functions"]);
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
        CHECK_EQ([texObj width], (NSUInteger)TW);
        CHECK_EQ([texObj height], (NSUInteger)TH);
        CHECK_EQ([texObj pixelFormat], MTLPixelFormatBGRA8Unorm);
        CHECK_EQ([texObj sampleCount], (NSUInteger)1u);
        CHECK_EQ([texObj mipmapLevelCount], (NSUInteger)1u);
        CHECK_EQ([texObj arrayLength], (NSUInteger)1u);
        CHECK_EQ([texObj textureType], MTLTextureType2D);
        CHECK_EQ([texObj storageMode], MTLStorageModeShared);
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
            t = make_tex_desc(TW, TH, MTLPixelFormatBGRA8Unorm);
            t.storageMode = MTLStorageModePrivate;
            CHECK([dev newTextureWithDescriptor:t] == nil);
            t = make_tex_desc(TW, TH, MTLPixelFormatBGRA8Unorm);
            t.arrayLength = 2;
            CHECK([dev newTextureWithDescriptor:t] == nil);
        }
        check_no_forbidden_runtime("render texture");

        /* ---- 4. valid strict render encoder + offline capture + commit refusal ---- */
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
                encObj = [cbObj renderCommandEncoderWithDescriptor:make_pass(localTex, MTLLoadActionDontCare, MTLStoreActionStore)];
                CHECK(encObj != nil);
                CHECK([encObj isKindOfClass:[NVMTLRenderCommandEncoder class]]);
                NVMTLRenderCommandEncoder *menc = (NVMTLRenderCommandEncoder *)encObj;
                CHECK(menc->_cb == mcb);
                CHECK(menc->_strictEnded == NO);
                CHECK(mcb->_strictRenderCapture != NULL);
                CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 0u);
                [encObj setRenderPipelineState:localPso];
                [encObj setViewport:(MTLViewport){ 0.0, 0.0, (double)TW, (double)TH, 0.0, 1.0 }];
                [encObj setScissorRect:(MTLScissorRect){ 0, 0, TW, TH }];
                /* local objects drop here: CB/capture retention must keep them alive. */
            }
            CHECK(weakPS != nil);
            CHECK(weakTex != nil);
            [encObj drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            NVMTLCommandBuffer *mcb2 = (NVMTLCommandBuffer *)cbObj;
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb2->_strictRenderCapture), 1u);
            nvmtl_air_render_draw_record_t rec;
            memset(&rec, 0, sizeof rec);
            CHECK_EQ(nvmtl_air_render_capture_draw_record(mcb2->_strictRenderCapture, 0u, &rec),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(rec.primitive_type, NVMTL_AIR_RENDER_PRIM_TRIANGLE);
            CHECK_EQ(rec.vertex_start, 0u);
            CHECK_EQ(rec.vertex_count, 3u);
            CHECK_EQ(rec.instance_count, 1u);
            CHECK_EQ(rec.base_instance, 0u);
            CHECK_EQ(rec.target_width, TW);
            CHECK_EQ(rec.target_height, TH);
            CHECK_EQ(rec.target_pitch, pitch);
            CHECK_EQ(rec.target_format, NVMTL_AIR_RENDER_FMT_BGRA8_UNORM);
            CHECK_EQ(rec.load_action, NVMTL_AIR_RENDER_LOAD_DONT_CARE);
            CHECK_EQ(rec.store_action, NVMTL_AIR_RENDER_STORE_STORE);
            CHECK_EQ(rec.has_viewport, 1u);
            CHECK_EQ(rec.has_scissor, 1u);
            CHECK_EQ(rec.fragment_buffer_count, 0u);
            CHECK_EQ(rec.g1_fallback_mask, 0u);
            CHECK_EQ(rec.g1_draws_emitted, 1u);
            CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
            CHECK_EQ(rec.g1_emitted_clear_quad, 0u);
            CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_RENDER_MAX_PM4_DWORDS);
            CHECK_EQ(rec.pm4_first, rec.pm4_ib[0]);
            CHECK_EQ(rec.pm4_last, rec.pm4_ib[rec.pm4_dwords - 1u]);
            CHECK_EQ(rec.pipeline.vs.isa_bytes, pinfo.vs.isa_bytes);
            CHECK_EQ(rec.pipeline.ps.isa_bytes, pinfo.ps.isa_bytes);
            CHECK_EQ(rec.pipeline.vs.isa_fnv1a64, pinfo.vs.isa_fnv1a64);
            CHECK_EQ(rec.pipeline.ps.isa_fnv1a64, pinfo.ps.isa_fnv1a64);
            CHECK_STR(rec.pipeline.vs.entry_name, "item325_vs_const");
            CHECK_STR(rec.pipeline.ps.entry_name, "item325_ps_const");
            CHECK_EQ(rec.target_resource_id, (uint64_t)(uintptr_t)(NVMTLTexture *)weakTex);
            uint32_t trefs = 0u;
            CHECK_EQ(nvmtl_air_render_capture_resource_refs(mcb2->_strictRenderCapture,
                                                            rec.target_resource_id, &trefs),
                     NVMTL_AIR_RENDER_OK);
            CHECK(trefs >= 2u);
            char cerr[256]; cerr[0] = 0;
            [encObj endEncoding];
            CHECK(((NVMTLRenderCommandEncoder *)encObj)->_strictEnded == YES);
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb2->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            NVMTLTexture *wt = (NVMTLTexture *)weakTex;
            CHECK(wt != nil && wt->_strictMem != NULL);
            uint8_t cur[256 * 32];
            memset(cur, 0, sizeof cur);
            [wt getBytes:cur bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0];
            CHECK(memcmp(cur, pattern, sizeof pattern) == 0);
            commit_expect_refusal(cbObj, "strict AIR offline capture validated", 1, 1, "valid render commit");
            CHECK([cbObj.error.localizedDescription containsString:@"pipeline preparation only"]);
            CHECK([cbObj.error.localizedDescription containsString:@"degenerate triangle"]);
            CHECK([cbObj.error.localizedDescription containsString:@"no valid pixels claimed"]);
            memset(cur, 0, sizeof cur);
            [wt getBytes:cur bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0];
            CHECK(memcmp(cur, pattern, sizeof pattern) == 0); /* no GPU write */
            printf("EVIDENCE_OBJC_RENDER valid mode=%s vs_isa=%u vs_fnv=%016llx ps_isa=%u "
                   "ps_fnv=%016llx user_sgprs=%u binding=%u pm4_dwords=%u load=%u clear_quad=%u\n",
                   mode, rec.pipeline.vs.isa_bytes,
                   (unsigned long long)rec.pipeline.vs.isa_fnv1a64,
                   rec.pipeline.ps.isa_bytes,
                   (unsigned long long)rec.pipeline.ps.isa_fnv1a64,
                   rec.pipeline.ps.user_sgprs, 0u, rec.pm4_dwords,
                   rec.load_action, rec.g1_emitted_clear_quad);
            check_no_forbidden_runtime("valid render commit");
        }

        /* ---- 5. clear load-action path ---- */
        {
            id<MTLCommandBuffer> cbObj = [qObj commandBuffer];
            CHECK(cbObj != nil);
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cbObj;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatRGBA8Unorm);
            CHECK(t != nil);
            id<MTLRenderCommandEncoder> e =
                [cbObj renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionClear, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:psoObj];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            nvmtl_air_render_draw_record_t rec;
            CHECK_EQ(nvmtl_air_render_capture_draw_record(mcb->_strictRenderCapture, 0u, &rec),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(rec.load_action, NVMTL_AIR_RENDER_LOAD_CLEAR);
            CHECK_EQ(rec.g1_emitted_clear_quad, 1u);
            CHECK(rec.pm4_dwords > 400u);
            [e endEncoding];
            char cerr[256]; cerr[0] = 0;
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            commit_expect_refusal(cbObj, "strict AIR offline capture validated", 1, 1, "clear render commit");
            check_no_forbidden_runtime("clear render commit");
        }

        /* ---- 6. fragment buffer ABI (Metal binding 2, direct float4) ---- */
        {
            NSError *berr = nil;
            id<MTLRenderPipelineState> bpso =
                [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, bfn) error:&berr];
            CHECK(bpso != nil && berr == nil);
            CHECK([bpso isKindOfClass:[NVMTLRenderPipelineState class]]);
            nvmtl_air_render_pipeline_info_t binfo;
            CHECK_EQ(nvmtl_air_render_pipeline_info(((NVMTLRenderPipelineState *)bpso)->_strictPipeline, &binfo),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(binfo.has_fragment_buffer, 1u);
            CHECK_EQ(binfo.fragment_buffer_binding, 2u);
            CHECK_EQ(binfo.fragment_buffer_type_size, 16u);
            CHECK_EQ(binfo.fragment_buffer_type_align, 16u);
            CHECK_EQ(binfo.ps.user_sgprs, 2u);
            CHECK_EQ([bpso label] != nil, 1);

            id<MTLCommandBuffer> cbObj = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cbObj;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLBuffer> fbuf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            CHECK(t && fbuf);
            uint8_t bpat[256];
            for (size_t i = 0; i < sizeof bpat; i++) bpat[i] = (uint8_t)(0xA0u + (i & 0x1Fu));
            memcpy(fbuf.contents, bpat, sizeof bpat);
            id<MTLRenderCommandEncoder> e =
                [cbObj renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:bpso];
            [e setFragmentBuffer:fbuf offset:0 atIndex:2];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            nvmtl_air_render_draw_record_t rec;
            CHECK_EQ(nvmtl_air_render_capture_draw_record(mcb->_strictRenderCapture, 0u, &rec),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(rec.fragment_buffer_count, 1u);
            CHECK_EQ(rec.fragment_binding[0], 2u);
            CHECK_EQ(rec.fragment_offset[0], 0u);
            CHECK_EQ(rec.fragment_length[0], 256u);
            CHECK_EQ(rec.fragment_required[0], 16u);
            CHECK_EQ(rec.fragment_base[0], (uint64_t)(uintptr_t)((NVMTLBuffer *)fbuf)->_strictMem);
            [e endEncoding];
            char cerr[256]; cerr[0] = 0;
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            commit_expect_refusal(cbObj, "strict AIR offline capture validated", 1, 1, "fragment buffer commit");
            CHECK(memcmp(fbuf.contents, bpat, sizeof bpat) == 0); /* no GPU write */
            printf("EVIDENCE_OBJC_RENDER psbuf mode=%s ps_isa=%u ps_fnv=%016llx user_sgprs=%u "
                   "binding=%u size=%u align=%u pm4_dwords=%u\n",
                   mode, binfo.ps.isa_bytes, (unsigned long long)binfo.ps.isa_fnv1a64,
                   binfo.ps.user_sgprs, binfo.fragment_buffer_binding,
                   binfo.fragment_buffer_type_size, binfo.fragment_buffer_type_align,
                   rec.pm4_dwords);
            check_no_forbidden_runtime("fragment buffer commit");
        }

        /* ---- 7. invalid pass combinations / bindings / bounds / order ---- */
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
            /* Non-strict pipeline object is refused fail-closed. */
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
            /* Missing fragment buffer and related binding negatives. */
            NSError *berr = nil;
            id<MTLRenderPipelineState> bpso =
                [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, bfn) error:&berr];
            CHECK(bpso != nil && berr == nil);
            struct { int kind; const char *needle; } cases[] = {
                { 0, "required buffer unbound" },
                { 1, "required buffer unbound" },      /* bound at wrong index 3 */
                { 2, "binding offset misaligned" },    /* offset 8 (4-aligned, not 16) */
                { 3, "binding range invalid" },        /* offset 48, length 60 */
                { 4, "binding range invalid" },        /* offset 64 at bind */
                { 5, "no strict host backing" },       /* foreign buffer */
                { 6, "out-of-range index" },           /* index 32 */
                { 7, "required buffer unbound" },      /* vertex stage only */
            };
            for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
                id<MTLCommandBuffer> cb = [qObj commandBuffer];
                NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
                id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
                uint64_t blen = cases[k].kind == 3 ? 60u : (cases[k].kind == 4 ? 64u : 256u);
                id<MTLBuffer> b = cases[k].kind == 5 ? nil :
                    [dev newBufferWithLength:blen options:MTLResourceStorageModeShared];
                id<MTLRenderCommandEncoder> e =
                    [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
                CHECK(e != nil);
                [e setRenderPipelineState:bpso];
                switch (cases[k].kind) {
                case 0: break;
                case 1: [e setFragmentBuffer:b offset:0 atIndex:3]; break;
                case 2: [e setFragmentBuffer:b offset:8 atIndex:2]; break;
                case 3: [e setFragmentBuffer:b offset:48 atIndex:2]; break;
                case 4: [e setFragmentBuffer:b offset:64 atIndex:2]; break;
                case 5: { NVMTLBuffer *fake = [NVMTLBuffer new]; [e setFragmentBuffer:fake offset:0 atIndex:2]; break; }
                case 6: [e setFragmentBuffer:b offset:0 atIndex:32]; break;
                case 7: [e setVertexBuffer:b offset:0 atIndex:2]; break;
                default: break;
                }
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 0u);
                CHECK(cb.error != nil);
                if (cb.error && ![cb.error.localizedDescription containsString:@(cases[k].needle)]) {
                    fprintf(stderr, "FAIL binding case %zu: missing '%s' in '%s'\n", k,
                            cases[k].needle, cb.error.localizedDescription.UTF8String ?: "");
                    g_failures++;
                }
                g_checks++;
                [e endEncoding];
                commit_expect_refusal(cb, cases[k].needle, 1, 1, "binding negative commit");
            }
        }
        {
            /* Independent invalid-operation negatives, each on a fresh strict CB/encoder. */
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
            neg_case(dev, qObj, psoObj, "scissor rect is empty or outside", "scissor empty",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setScissorRect:(MTLScissorRect){ 0, 0, 0, 32 }];
                     });
            neg_case(dev, qObj, psoObj, "unsupported primitive type", "draw line",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:3];
                     });
            neg_case(dev, qObj, psoObj, "draw vertex range invalid", "draw count 2",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:2];
                     });
            neg_case(dev, qObj, psoObj, "draw vertex range invalid", "draw count 0",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:0];
                     });
            neg_case(dev, qObj, psoObj, "draw instance parameters invalid", "draw instances",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:0];
                     });
            neg_case(dev, qObj, psoObj, "draw instance parameters invalid", "draw base instance",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:1];
                     });
            neg_case(dev, qObj, psoObj, "setVertexBytes refused: invalid bytes, length or index", "vertex bytes",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setVertexBytes:patp length:0 atIndex:0];
                     });
            neg_case(dev, qObj, psoObj, "setFragmentBytes refused: invalid bytes, length or index", "fragment bytes",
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
            neg_case(dev, qObj, psoObj, "indexed draws are not supported", "indexed draw",
                     ^(id<MTLRenderCommandEncoder> e) {
                         id<MTLBuffer> idxb = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
                         [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                                      indexBuffer:idxb indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
                     });
            neg_case(dev, qObj, psoObj, "culling is not supported", "cull",
                     ^(id<MTLRenderCommandEncoder> e) { [e setCullMode:MTLCullModeBack]; });
            neg_case(dev, qObj, psoObj, "line fill mode is not supported", "fill",
                     ^(id<MTLRenderCommandEncoder> e) { [e setTriangleFillMode:MTLTriangleFillModeLines]; });
            neg_case(dev, qObj, psoObj, "invalid blend color", "blend color",
                     ^(id<MTLRenderCommandEncoder> e) {
                         [e setBlendColorRed:__builtin_nanf("") green:0.0 blue:0.0 alpha:1.0];
                     });
            neg_case(dev, qObj, psoObj, "setVertexBufferOffset is not supported", "vertex buffer offset",
                     ^(id<MTLRenderCommandEncoder> e) { [e setVertexBufferOffset:0 atIndex:0]; });
        }
        {
            /* Operations after endEncoding are refused without changing the capture. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLRenderCommandEncoder> e =
                [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:psoObj];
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
                                  "after-end render commit");
        }
        {
            /* Open encoder commit refusal. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLRenderCommandEncoder> e =
                [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            [e setRenderPipelineState:psoObj];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            commit_expect_refusal(cb, "endEncoding is required before commit", 1, 1,
                                  "open render encoder commit");
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
        }
        {
            /* Empty strict render capture commit refuses explicitly and completes callbacks. */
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
            /* Second render encoder on the same CB is refused. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            MTLRenderPassDescriptor *rp = make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore);
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            CHECK(e != nil);
            CHECK([cb renderCommandEncoderWithDescriptor:rp] != nil); /* inert refused encoder */
            CHECK(cb.error != nil && [cb.error.localizedDescription containsString:@"only one strict render pass"]);
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 0u);
            [e endEncoding];
            commit_expect_refusal(cb, "only one strict render pass", 1, 1,
                                  "second render pass commit");
        }
        {
            /* Pipeline switch after a recorded draw is refused without changing the capture. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cb;
            id<MTLTexture> t = make_target(dev, TW, TH, MTLPixelFormatBGRA8Unorm);
            id<MTLRenderCommandEncoder> e =
                [cb renderCommandEncoderWithDescriptor:make_pass(t, MTLLoadActionDontCare, MTLStoreActionStore)];
            CHECK(e != nil);
            [e setRenderPipelineState:psoObj];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            NSError *berr = nil;
            id<MTLRenderPipelineState> bpso =
                [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfn, bfn) error:&berr];
            CHECK(bpso != nil && berr == nil);
            [e setRenderPipelineState:bpso];
            CHECK(cb.error != nil && [cb.error.localizedDescription containsString:@"switching render pipeline after a recorded draw"]);
            CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
            [e endEncoding];
            char cerr[256]; cerr[0] = 0;
            CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                     NVMTL_AIR_RENDER_OK);
            commit_expect_refusal(cb, "switching render pipeline after a recorded draw", 1, 1,
                                  "pipeline switch render commit");
        }

        /* Final runtime isolation assertions. */
        CHECK_EQ(atomic_load(&g_dlopen_bad), 0);
        CHECK_EQ(atomic_load(&g_dlsym_bad), 0);
        CHECK_EQ(atomic_load(&g_spawn_calls), 0);
        CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
        printf("test_item325_objc_strict_render: %s (%d checks) mode=%s dlopen=%d dlsym=%d\n",
               g_failures ? "FAIL" : "PASS", g_checks, mode,
               atomic_load(&g_dlopen_calls), atomic_load(&g_dlsym_calls));
        return g_failures ? 1 : 0;
    }
}
