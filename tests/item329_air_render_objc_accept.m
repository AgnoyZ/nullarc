/*
 * NullArc - Item 329 production Objective-C strict render fixture verifier.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Executes the real production NVMTLDevice.m / NVMTLObjects strict render
 * path CPU-only against explicitly generated/imported project-owned AIR
 * artifacts (VS and PS container/wrapper inputs): library load, function
 * creation, strict render PSO, strict host-backed target, strict vertex
 * buffer, render pass encoder, viewport/scissor, draw, endEncoding and commit
 * refusal with callbacks. No device init, no Metal GPU/IOKit, no Vulkan/RADV,
 * no LLVM/air-opt/legacy translator/metal2vulkan and no GPU submission.
 *
 * Usage:
 *   item329_air_render_objc_accept <run-root> <supported|expect-unsupported> \
 *       <kind> <vs-artifact-or-container> <vs-entry> \
 *       <ps-artifact-or-container> <ps-entry> <dylib>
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
#include "item326_vertex_ref.h"

#define CHECK(cond) do { g_checks++; if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", __FILE__, __LINE__, \
        #a, _a, #b, _b); g_failures++; } } while (0)
#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); g_checks++; \
    if (!_a || !_b || strcmp(_a, _b) != 0) { fprintf(stderr, "FAIL %s:%d: %s='%s' != %s='%s'\n", \
        __FILE__, __LINE__, #a, _a ? _a : "(null)", #b, _b ? _b : "(null)"); g_failures++; } } while (0)

static int g_checks, g_failures;
static _Atomic int g_dlopen_calls, g_dlopen_bad, g_dlsym_calls, g_dlsym_bad, g_spawn_calls;
static char g_last_dlopen[PATH_MAX];

static int path_forbidden(const char *p)
{
    if (!p) return 1;
    static const char *const bad[] = {
        "LLVM", "llvm", "air-runtime", "air-opt", "libnvmtl_translate",
        "translate", "libvulkan", "vulkan", "metal2vulkan", "Vk", "radeon",
        "Radeon", "turnip", "Turnip", "libnvk", "IOKit"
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
    if (path_forbidden(path)) {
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
        strstr(symbol, "air_opt") || strstr(symbol, "air-opt") ||
        strstr(symbol, "metal2vulkan")) {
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
        CHECK(strstr(name, "metal2vulkan") == NULL);
        CHECK(strstr(name, "Turnip") == NULL && strstr(name, "turnip") == NULL);
    }
    CHECK(dlsym(RTLD_DEFAULT, "vkCreateInstance") == NULL);
    (void)where;
}

static NSData *read_artifact(NSString *path)
{
    NSError *e = nil;
    NSData *d = [NSData dataWithContentsOfFile:path options:0 error:&e];
    if (!d || d.length == 0u) {
        fprintf(stderr, "item329_air_render_objc_accept: cannot read artifact: %s\n",
                e.localizedDescription.UTF8String ?: "(unknown)");
        return nil;
    }
    return d;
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

static id<MTLLibrary> load_library(id dev, NSData *artifact, NSError **err)
{
    if (!artifact) return nil;
    NSData *container = artifact;
    if (artifact.length >= 4u) {
        const uint8_t *b = artifact.bytes;
        const int is_wrapper = (b[0] == 0xde && b[1] == 0xc0 && b[2] == 0x17 && b[3] == 0x0b);
        const int is_mtlb = (b[0] == 'M' && b[1] == 'T' && b[2] == 'L' && b[3] == 'B');
        if (!is_wrapper && !is_mtlb) {
            container = wrap_metallib(artifact);
            if (!container) return nil;
        }
    }
    dispatch_data_t dd = dispatch_data_create(container.bytes, container.length,
                                              dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [dev newLibraryWithData:dd error:err];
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
    d.label = @"item329_render";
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

static MTLRenderPassDescriptor *make_pass(id<MTLTexture> tex, MTLLoadAction load, MTLStoreAction store)
{
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = load;
    rpd.colorAttachments[0].storeAction = store;
    if (load == MTLLoadActionClear)
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
    return rpd;
}

static void commit_expect_refusal(id<MTLCommandBuffer> cb, const char *needle)
{
    _Atomic int *completed = (_Atomic int *)calloc(1u, sizeof *completed);
    _Atomic int *scheduled = (_Atomic int *)calloc(1u, sizeof *scheduled);
    __block MTLCommandBufferStatus seen_status = MTLCommandBufferStatusNotEnqueued;
    __block NSError *seen_error = nil;
    CHECK(completed && scheduled);
    if (!completed || !scheduled) return;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done) { seen_status = done.status; seen_error = done.error; }
        atomic_fetch_add(completed, 1);
    }];
    [cb addScheduledHandler:^(id<MTLCommandBuffer> scheduledCb) {
        (void)scheduledCb;
        atomic_fetch_add(scheduled, 1);
    }];
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    [cb commit];
    const uint64_t commit_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0;
    CHECK(commit_ns < 2000000000ull);
    CHECK(cb.status == MTLCommandBufferStatusError);
    CHECK(cb.error != nil);
    NSString *desc = cb.error.localizedDescription ?: @"";
    CHECK([desc containsString:[NSString stringWithUTF8String:needle]]);
    CHECK([desc containsString:@"GPU submission disabled in strict mode"]);
    [cb waitUntilScheduled];
    [cb waitUntilCompleted];
    CHECK_EQ(atomic_load(completed), 1);
    CHECK_EQ(atomic_load(scheduled), 1);
    CHECK(seen_status == MTLCommandBufferStatusError);
    CHECK(seen_error != nil);
    CHECK([seen_error.localizedDescription containsString:@"GPU submission disabled in strict mode"]);
    free(completed);
    free(scheduled);
}

static void cpu_reference(const uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                          uint64_t *out_count, double *out_area, int *out_sign)
{
    item326_clip_t clip[3];
    double ndc[3][3];
    item326_screen_t scr[3];
    for (uint32_t i = 0; i < 3u; i++) {
        CHECK(item326_ref_clip_from_buffer(buf, i, &clip[i]));
        CHECK(item326_ref_ndc(&clip[i], ndc[i]));
        CHECK(item326_ref_viewport(ndc[i], 64u, 32u, &scr[i]));
    }
    const double area_ndc = item326_ref_area2_ndc(ndc);
    item326_coverage_t cov;
    CHECK(item326_ref_rasterize(scr, 64u, 32u, &cov));
    CHECK(item326_ref_triangle_inside_viewport(scr, 64u, 32u));
    CHECK(cov.count > 0u);
    if (out_count) *out_count = cov.count;
    if (out_area) *out_area = area_ndc;
    if (out_sign) *out_sign = area_ndc > 0.0 ? 1 : -1;
}

static void print_ref_evidence(const uint8_t buf[ITEM326_REF_BUFFER_BYTES], const char *tag)
{
    item326_clip_t clip[3];
    double ndc[3][3];
    item326_screen_t scr[3];
    for (uint32_t i = 0; i < 3u; i++) {
        CHECK(item326_ref_clip_from_buffer(buf, i, &clip[i]));
        CHECK(item326_ref_ndc(&clip[i], ndc[i]));
        CHECK(item326_ref_viewport(ndc[i], 64u, 32u, &scr[i]));
    }
    const double area_ndc = item326_ref_area2_ndc(ndc);
    const double area_scr = item326_ref_area2_screen(scr);
    item326_coverage_t cov;
    CHECK(item326_ref_rasterize(scr, 64u, 32u, &cov));
    printf("EVIDENCE_ITEM329_OBJC_REF ref_%s w0=%.0f w1=%.0f w2=%.0f "
           "ndc_area2=%.4f screen_area2=%.4f cov=%u box=%u,%u..%u,%u "
           "cpu_reference_only=1 gpu_pixels_not_proven=1\n",
           tag, clip[0].w, clip[1].w, clip[2].w, area_ndc, area_scr,
           cov.count, cov.min_x, cov.min_y, cov.max_x, cov.max_y);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 9) {
            fprintf(stderr, "usage: %s <run-root> <supported|expect-unsupported> <kind> "
                            "<vs-artifact> <vs-entry> <ps-artifact> <ps-entry> <dylib>\n",
                    argv[0]);
            return 2;
        }
        const char *root = argv[1];
        const char *mode = argv[2];
        const char *kind = argv[3];
        NSString *vsPath = [NSString stringWithUTF8String:argv[4]];
        const char *vs_entry_c = argv[5];
        NSString *psPath = [NSString stringWithUTF8String:argv[6]];
        const char *ps_entry_c = argv[7];
        const char *dylib = argv[8];
        NSString *vsEntry = [NSString stringWithUTF8String:vs_entry_c];
        NSString *psEntry = [NSString stringWithUTF8String:ps_entry_c];
        const int is_vbo = strcmp(kind, "vertex_buffer") == 0;
        const int is_const = strcmp(kind, "constant") == 0;
        const int expect_unsupported = strcmp(mode, "expect-unsupported") == 0;

        NSString *rootNs = [NSString stringWithUTF8String:root];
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

        NSData *vsArtifact = read_artifact(vsPath);
        NSData *psArtifact = read_artifact(psPath);
        CHECK(vsArtifact != nil && psArtifact != nil);
        if (!vsArtifact || !psArtifact) return 1;

        NSError *err = nil;
        id<MTLLibrary> vlib = load_library(dev, vsArtifact, &err);
        if (expect_unsupported) {
            NSString *reason = nil;
            id<MTLFunction> vfn = nil;
            if (vlib) {
                vfn = [vlib newFunctionWithName:vsEntry];
                if (!vfn) reason = @"strict library load produced no function";
            } else {
                reason = err.localizedDescription ?: @"strict library load refused";
            }
            if (!vfn) {
                /* Try the PS artifact too; any refusal is the recorded first
                 * incompatibility for this declared-unsupported sample. */
                NSError *perr = nil;
                id<MTLLibrary> plib = load_library(dev, psArtifact, &perr);
                id<MTLFunction> pfn = plib ? [plib newFunctionWithName:psEntry] : nil;
                if (!plib && perr && !reason)
                    reason = perr.localizedDescription ?: @"strict PS load refused";
                check_no_forbidden_runtime("unsupported refusal");
                CHECK_EQ(atomic_load(&g_dlopen_bad), 0);
                CHECK_EQ(atomic_load(&g_dlsym_bad), 0);
                CHECK_EQ(atomic_load(&g_spawn_calls), 0);
                CHECK(reason != nil && reason.length > 0u);
                CHECK(pfn == nil || !is_vbo);
                printf("EVIDENCE_ITEM329_OBJC sample=%s unsupported=1 refused=1 "
                       "first_incompatibility_recorded=1 declared_unsupported=1 "
                       "cpu_reference_only=1 gpu_pixels_not_proven=1\n", kind);
                printf("item329_air_render_objc_accept: %s (%d checks) unsupported refusal=%s\n",
                       g_failures ? "FAIL" : "PASS", g_checks,
                       reason.UTF8String ?: "(none)");
                return g_failures ? 1 : 0;
            }
            fprintf(stderr, "FAIL: declared unsupported sample %s loaded strictly\n", kind);
            return 1;
        }

        CHECK(!expect_unsupported && (is_vbo || is_const));
        if (!is_vbo && !is_const) return 1;
        CHECK(vlib != nil && err == nil);
        if (!vlib) {
            fprintf(stderr, "strict VS library load refused: %s\n",
                    err.localizedDescription.UTF8String ?: "(no reason)");
            return 1;
        }
        err = nil;
        id<MTLLibrary> plib = load_library(dev, psArtifact, &err);
        CHECK(plib != nil && err == nil);
        if (!plib) {
            fprintf(stderr, "strict PS library load refused: %s\n",
                    err.localizedDescription.UTF8String ?: "(no reason)");
            return 1;
        }
        NVMTLLibrary *vlibc = (NVMTLLibrary *)vlib;
        NVMTLLibrary *plibc = (NVMTLLibrary *)plib;
        CHECK(vlibc->_fns[vsEntry] != nil && plibc->_fns[psEntry] != nil);
        CHECK([vlibc->_stages[vsEntry] isEqualToString:@"vertex"]);
        CHECK([plibc->_stages[psEntry] isEqualToString:@"fragment"]);
        check_no_forbidden_runtime("library load");

        id<MTLFunction> vfnObj = [vlib newFunctionWithName:vsEntry];
        id<MTLFunction> pfnObj = [plib newFunctionWithName:psEntry];
        CHECK(vfnObj != nil && pfnObj != nil);
        if (!vfnObj || !pfnObj) return 1;
        CHECK([vfnObj isKindOfClass:[NVMTLFunction class]]);
        CHECK([pfnObj isKindOfClass:[NVMTLFunction class]]);
        NVMTLFunction *vfn = (NVMTLFunction *)vfnObj;
        NVMTLFunction *pfn = (NVMTLFunction *)pfnObj;
        CHECK_STR(vfn->_stage.UTF8String, "vertex");
        CHECK_STR(pfn->_stage.UTF8String, "fragment");
        CHECK_EQ([vfnObj functionType], MTLFunctionTypeVertex);
        CHECK_EQ([pfnObj functionType], MTLFunctionTypeFragment);
        CHECK(nvmtl_air_is_nvsc_blob(vfn->_spirv));
        CHECK(nvmtl_air_is_nvsc_blob(pfn->_spirv));
        CHECK(vfn->_spirv.length > NVMTL_AIR_NVSC_HEADER_BYTES);
        CHECK(pfn->_spirv.length > NVMTL_AIR_NVSC_HEADER_BYTES);
        CHECK([vlib newFunctionWithName:@"item329_missing_vs"] == nil);
        CHECK([plib newFunctionWithName:@"item329_missing_ps"] == nil);
        check_no_forbidden_runtime("function creation");

        err = nil;
        id<MTLRenderPipelineState> psoObj =
            [dev newRenderPipelineStateWithDescriptor:make_pipe_desc(vfnObj, pfnObj) error:&err];
        CHECK(psoObj != nil);
        CHECK(err == nil);
        if (!psoObj) {
            fprintf(stderr, "strict render PSO refused: %s\n",
                    err.localizedDescription.UTF8String ?: "(no reason)");
            return 1;
        }
        CHECK([psoObj isKindOfClass:[NVMTLRenderPipelineState class]]);
        NVMTLRenderPipelineState *pso = (NVMTLRenderPipelineState *)psoObj;
        CHECK(pso->_strictOnly == YES);
        CHECK(pso->_strictPipeline != NULL);
        nvmtl_air_render_pipeline_info_t pinfo;
        memset(&pinfo, 0, sizeof pinfo);
        CHECK_EQ(nvmtl_air_render_pipeline_info(pso->_strictPipeline, &pinfo), NVMTL_AIR_RENDER_OK);
        CHECK_STR(pinfo.vs.entry_name, vs_entry_c);
        CHECK_STR(pinfo.ps.entry_name, ps_entry_c);
        CHECK_EQ(pinfo.has_fragment_buffer, 0u);
        CHECK_EQ(pinfo.ps.user_sgprs, 0u);
        CHECK_EQ(pinfo.ps.spi_shader_col_format, 4u);
        CHECK_EQ(pinfo.ps.cb_shader_mask, 0xFu);
        if (is_vbo) {
            CHECK_EQ(pinfo.has_vertex_buffer, 1u);
            CHECK_EQ(pinfo.vertex_buffer_binding, 1u);
            CHECK_EQ(pinfo.vertex_buffer_type_size, 16u);
            CHECK_EQ(pinfo.vertex_buffer_type_align, 16u);
            CHECK_EQ(pinfo.vs.user_sgprs, 2u);
        } else {
            CHECK_EQ(pinfo.has_vertex_buffer, 0u);
            CHECK_EQ(pinfo.vs.user_sgprs, 0u);
        }
        check_no_forbidden_runtime("render pipeline state");

        const uint32_t TW = 64u, TH = 32u;
        const uint32_t pitch = 256u;
        const size_t tlen = (size_t)pitch * TH;
        uint8_t pattern[256 * 32];
        for (size_t i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
        id<MTLTexture> texObj = [dev newTextureWithDescriptor:make_tex_desc(TW, TH, MTLPixelFormatBGRA8Unorm)];
        CHECK(texObj != nil);
        CHECK([texObj isKindOfClass:[NVMTLTexture class]]);
        NVMTLTexture *tex = (NVMTLTexture *)texObj;
        CHECK(tex->_strictMem != NULL);
        CHECK_EQ(tex->_strictMemLen, tlen);
        CHECK_EQ(tex->_strictPitch, pitch);
        [texObj replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0
                    withBytes:pattern bytesPerRow:pitch];
        check_no_forbidden_runtime("render texture");

        uint8_t buf_a[ITEM326_REF_BUFFER_BYTES], buf_b[ITEM326_REF_BUFFER_BYTES];
        item326_ref_put_vertex(buf_a, 0u, -0.75f, -0.5f, 0.25f, 1.0f);
        item326_ref_put_vertex(buf_a, 1u,  0.75f, -0.5f, 0.25f, 1.0f);
        item326_ref_put_vertex(buf_a, 2u,  0.0f,   0.75f, 0.25f, 1.0f);
        item326_ref_put_vertex(buf_b, 0u,  0.5f, -1.0f, -0.5f, 2.0f);
        item326_ref_put_vertex(buf_b, 1u, -0.5f, -1.0f, -0.5f, 2.0f);
        item326_ref_put_vertex(buf_b, 2u,  0.0f,  1.0f,  0.5f, 2.0f);
        uint64_t covA = 0u, covB = 0u;
        double areaA = 0.0, areaB = 0.0;
        int signA = 0, signB = 0;
        if (is_vbo) {
            cpu_reference(buf_a, &covA, &areaA, &signA);
            cpu_reference(buf_b, &covB, &areaB, &signB);
            CHECK(signA != signB && areaA != areaB && covA != covB && covA > 0u && covB > 0u);
            print_ref_evidence(buf_a, "A");
            print_ref_evidence(buf_b, "B");
        }

        id<MTLCommandQueue> qObj = [dev newCommandQueue];
        CHECK(qObj != nil);
        CHECK([qObj isKindOfClass:[NVMTLCommandQueue class]]);
        NVMTLCommandQueue *mq = (NVMTLCommandQueue *)qObj;
        if (!mq) return 1;
        CHECK(mq->_strict == YES);
        id<MTLCommandBuffer> cbObj = [qObj commandBuffer];
        CHECK(cbObj != nil);
        NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cbObj;
        if (!mcb) return 1;
        CHECK(mcb->_strictCapture != NULL);

        id<MTLBuffer> vbObj = nil;
        NVMTLBuffer *vbc = nil;
        if (is_vbo) {
            vbObj = [dev newBufferWithLength:ITEM326_REF_BUFFER_BYTES
                                     options:MTLResourceStorageModeShared];
            CHECK(vbObj != nil);
            if (!vbObj) return 1;
            vbc = (NVMTLBuffer *)vbObj;
            CHECK(vbc->_strictMem != NULL);
            CHECK_EQ(vbc->_strictMemLen, ITEM326_REF_BUFFER_BYTES);
            memcpy(vbc->_strictMem, buf_a, sizeof buf_a);
            CHECK(memcmp([vbObj contents], buf_a, sizeof buf_a) == 0);
        }

        id<MTLRenderCommandEncoder> encObj =
            [cbObj renderCommandEncoderWithDescriptor:make_pass(texObj, MTLLoadActionDontCare, MTLStoreActionStore)];
        CHECK(encObj != nil);
        if (!encObj) return 1;
        CHECK([encObj isKindOfClass:[NVMTLRenderCommandEncoder class]]);
        NVMTLRenderCommandEncoder *renc = (NVMTLRenderCommandEncoder *)encObj;
        [encObj setRenderPipelineState:psoObj];
        [encObj setViewport:(MTLViewport){ 0.0, 0.0, (double)TW, (double)TH, 0.0, 1.0 }];
        [encObj setScissorRect:(MTLScissorRect){ 0, 0, TW, TH }];
        if (is_vbo) [encObj setVertexBuffer:vbObj offset:0 atIndex:1];
        [encObj drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        CHECK_EQ(nvmtl_air_render_capture_draw_count(mcb->_strictRenderCapture), 1u);
        nvmtl_air_render_draw_record_t rec;
        memset(&rec, 0, sizeof rec);
        CHECK_EQ(nvmtl_air_render_capture_draw_record(mcb->_strictRenderCapture, 0u, &rec),
                 NVMTL_AIR_RENDER_OK);
        CHECK_STR(rec.pipeline.vs.entry_name, vs_entry_c);
        CHECK_STR(rec.pipeline.ps.entry_name, ps_entry_c);
        CHECK_EQ(rec.primitive_type, NVMTL_AIR_RENDER_PRIM_TRIANGLE);
        CHECK_EQ(rec.vertex_count, 3u);
        CHECK_EQ(rec.instance_count, 1u);
        CHECK_EQ(rec.g1_draws_emitted, 1u);
        CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
        CHECK_EQ(rec.g1_emitted_clear_quad, 0u);
        CHECK_EQ(rec.load_action, NVMTL_AIR_RENDER_LOAD_DONT_CARE);
        CHECK_EQ(rec.fragment_buffer_count, 0u);
        CHECK_EQ(rec.pipeline.has_vertex_buffer, is_vbo ? 1u : 0u);
        if (is_vbo) {
            CHECK_EQ(rec.vertex_buffer_count, 1u);
            CHECK_EQ(rec.vertex_binding, 1u);
            CHECK_EQ(rec.vertex_offset, 0u);
            CHECK_EQ(rec.vertex_length, ITEM326_REF_BUFFER_BYTES);
            CHECK_EQ(rec.vertex_required, ITEM326_REF_BUFFER_BYTES);
            CHECK_EQ(rec.vertex_resource_id, (uint64_t)(uintptr_t)vbc);
        } else {
            CHECK_EQ(rec.vertex_buffer_count, 0u);
        }
        CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_RENDER_MAX_PM4_DWORDS);
        CHECK_EQ(rec.pipeline.vs.isa_bytes, pinfo.vs.isa_bytes);
        CHECK(rec.pipeline.vs.isa_fnv1a64 == pinfo.vs.isa_fnv1a64);
        CHECK_EQ(rec.pipeline.ps.isa_bytes, pinfo.ps.isa_bytes);
        CHECK(rec.pipeline.ps.isa_fnv1a64 == pinfo.ps.isa_fnv1a64);
        [encObj endEncoding];
        CHECK(renc->_strictEnded == YES);
        char cerr[256];
        cerr[0] = 0;
        CHECK_EQ(nvmtl_air_render_capture_validate(mcb->_strictRenderCapture, cerr, sizeof cerr),
                 NVMTL_AIR_RENDER_OK);
        check_no_forbidden_runtime("render encoder");

        if (is_vbo) {
            CHECK(memcmp(vbc->_strictMem, buf_a, sizeof buf_a) == 0);
            commit_expect_refusal(cbObj, "strict AIR offline capture validated");
            CHECK([cbObj.error.localizedDescription containsString:
                   @"vertex-buffer triangle geometry verified by CPU reference over decoded VS semantics only"]);
            CHECK([cbObj.error.localizedDescription containsString:@"GPU pixels not claimed"]);
            CHECK(![cbObj.error.localizedDescription containsString:@"degenerate triangle"]);
        } else {
            commit_expect_refusal(cbObj, "strict AIR offline capture validated");
            CHECK([cbObj.error.localizedDescription containsString:
                   @"constant VS pipeline preparation only, degenerate triangle, no valid pixels claimed"]);
        }
        uint8_t cur[256 * 32];
        memset(cur, 0, sizeof cur);
        [texObj getBytes:cur bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0];
        CHECK(memcmp(cur, pattern, sizeof pattern) == 0); /* no GPU write to host target */
        if (is_vbo) CHECK(memcmp(vbc->_strictMem, buf_a, sizeof buf_a) == 0);

        check_no_forbidden_runtime("commit refusal");
        CHECK_EQ(atomic_load(&g_dlopen_bad), 0);
        CHECK_EQ(atomic_load(&g_dlsym_bad), 0);
        CHECK_EQ(atomic_load(&g_spawn_calls), 0);
        CHECK(strstr(g_last_dlopen, "libnullarc_air_nir.dylib") != NULL);

        printf("EVIDENCE_ITEM329_OBJC sample=%s mode=real vs_entry=%s vs_isa=%u "
               "vs_fnv=%016llx ps_entry=%s ps_isa=%u ps_fnv=%016llx user_sgprs=%u "
               "binding=%u size=%u align=%u vb_required=%llu pm4_dwords=%u load=%u "
               "clear_quad=%u covA=%llu cpu_reference_only=1 gpu_pixels_not_proven=1\n",
               kind, vs_entry_c, rec.pipeline.vs.isa_bytes,
               (unsigned long long)rec.pipeline.vs.isa_fnv1a64,
               ps_entry_c, rec.pipeline.ps.isa_bytes,
               (unsigned long long)rec.pipeline.ps.isa_fnv1a64,
               rec.pipeline.vs.user_sgprs, rec.pipeline.vertex_buffer_binding,
               rec.pipeline.vertex_buffer_type_size, rec.pipeline.vertex_buffer_type_align,
               (unsigned long long)rec.vertex_required, rec.pm4_dwords, rec.load_action,
               rec.g1_emitted_clear_quad, (unsigned long long)covA);
        printf("item329_air_render_objc_accept: %s (%d checks) dlopen=%d dlsym=%d spawn=%d\n",
               g_failures ? "FAIL" : "PASS", g_checks,
               atomic_load(&g_dlopen_calls), atomic_load(&g_dlsym_calls),
               atomic_load(&g_spawn_calls));
        (void)covB;
        return g_failures ? 1 : 0;
    }
}
