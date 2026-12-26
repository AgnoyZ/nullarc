/*
 * NullArc - Item 324 / AIR 2J 2I production Objective-C offline-capture acceptance.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Executes the real production NVMTLDevice.m strict Objective-C path CPU-only
 * against an explicitly supplied genuine AIR artifact: library load, function
 * creation, compute PSO, host-backed buffer, compute encoder binding/dispatch,
 * endEncoding and commit refusal/callbacks. No GPU/Metal device is opened and
 * strict commit must refuse submission. Dynamic loader/subprocess edges are
 * instrumented to prove no LLVM/air-opt/legacy translator/Vulkan fallback.
 *
 * Usage: item324_air_objc_accept <run-root> <artifact-or-container> <dylib> <entry>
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

#define CHECK(cond) do { g_checks++; if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", __FILE__, __LINE__, \
        #a, _a, #b, _b); g_failures++; } } while (0)

static int g_checks, g_failures;

static _Atomic int g_dlopen_calls, g_dlopen_bad, g_dlsym_calls, g_dlsym_bad, g_spawn_calls;
static char g_last_dlopen[PATH_MAX];

static int item324_path_forbidden(const char *p)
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

/* Symbols named by tests/test_item323_objc_forbidden.h (force-included when
 * compiling production NVMTLDevice.m / the instrumented native loader). */
void *item323_dlopen(const char *path, int mode)
{
    atomic_fetch_add(&g_dlopen_calls, 1);
    if (path) snprintf(g_last_dlopen, sizeof g_last_dlopen, "%s", path);
    else g_last_dlopen[0] = 0;
    if (item324_path_forbidden(path)) {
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

static void check_no_forbidden_runtime(void)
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
    }
    CHECK(dlsym(RTLD_DEFAULT, "vkCreateInstance") == NULL);
}

static NSData *read_artifact(NSString *path)
{
    NSError *e = nil;
    NSData *d = [NSData dataWithContentsOfFile:path options:0 error:&e];
    if (!d || d.length == 0u) {
        fprintf(stderr, "item324_air_objc_accept: cannot read artifact: %s\n",
                e.localizedDescription.UTF8String ?: "(unknown)");
        return nil;
    }
    return d;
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

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 5) {
            fprintf(stderr, "usage: %s <run-root> <artifact-or-container> <dylib> <entry>\n", argv[0]);
            return 2;
        }
        const char *root = argv[1];
        NSString *artifactPath = [NSString stringWithUTF8String:argv[2]];
        const char *dylib = argv[3];
        const char *entry_c = argv[4];
        NSString *entry = [NSString stringWithUTF8String:entry_c];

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
        unsetenv("NVMTL_AIR_NIR_DYLIB");
        setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);

        Class devClass = NSClassFromString(@"NVMTLDevice");
        CHECK(devClass != Nil);
        if (!devClass) return 1;
        id dev = [devClass alloc];
        gNVMTLMainDevice = dev;
        CHECK(dev != nil);

        NSData *artifact = read_artifact(artifactPath);
        if (!artifact) return 1;
        dispatch_data_t dd = dispatch_data_create(artifact.bytes, artifact.length,
                                                  dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                                  DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError *err = nil;
        id<MTLLibrary> libObj = [dev newLibraryWithData:dd error:&err];
        CHECK(libObj != nil);
        CHECK(err == nil);
        CHECK([libObj isKindOfClass:[NVMTLLibrary class]]);
        NVMTLLibrary *lib = (NVMTLLibrary *)libObj;
        if (!lib) {
            fprintf(stderr, "item324_air_objc_accept: strict library load refused: %s\n",
                    err.localizedDescription.UTF8String ?: "(no reason)");
            return 1;
        }
        CHECK(lib->_fns[entry] != nil);
        CHECK([lib->_stages[entry] isEqualToString:@"kernel"]);
        check_no_forbidden_runtime();

        id<MTLFunction> fnObj = [lib newFunctionWithName:entry];
        CHECK(fnObj != nil);
        CHECK([fnObj isKindOfClass:[NVMTLFunction class]]);
        NVMTLFunction *fn = (NVMTLFunction *)fnObj;
        if (!fn) return 1;
        CHECK([fn->_stage isEqualToString:@"kernel"]);
        CHECK(nvmtl_air_is_nvsc_blob(fn->_spirv));
        CHECK(fn->_spirv.length > NVMTL_AIR_NVSC_HEADER_BYTES);
        if (fn->_spirv.length >= 8u && fn->_spirv.bytes) {
            CHECK(memcmp(fn->_spirv.bytes, "NVSC", 4) == 0);
            CHECK_EQ(((const uint8_t *)fn->_spirv.bytes)[4], NVMTL_AIR_NVSC_VERSION);
        }
        CHECK([lib newFunctionWithName:@"missing_entry_item324"] == nil);
        CHECK_EQ(atomic_load(&g_dlopen_calls), 1);
        CHECK(strstr(g_last_dlopen, "libnullarc_air_nir.dylib") != NULL);
        check_no_forbidden_runtime();

        err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fnObj error:&err];
        CHECK(pso != nil);
        CHECK(err == nil);
        CHECK([pso isKindOfClass:[NVMTLComputePipelineState class]]);
        NVMTLComputePipelineState *ps = (NVMTLComputePipelineState *)pso;
        if (!ps) return 1;
        CHECK(ps->_strictOnly == YES);
        CHECK(ps->_strictPipeline != NULL);
        CHECK_EQ([pso threadExecutionWidth], 32u);
        CHECK([pso maxTotalThreadsPerThreadgroup] >= 64u);
        nvmtl_air_compute_pipeline_info_t pinfo;
        memset(&pinfo, 0, sizeof pinfo);
        CHECK_EQ(nvmtl_air_compute_pipeline_info(ps->_strictPipeline, &pinfo), NVMTL_AIR_COMPUTE_OK);
        CHECK(strcmp(pinfo.entry_name, entry_c) == 0);
        CHECK_EQ(pinfo.n_buffers, 1u);
        CHECK_EQ(pinfo.n_scalars, 0u);
        CHECK_EQ(pinfo.has_thread_position, 1u);
        CHECK_EQ(pinfo.buffer_binding[0], 0u);
        CHECK_EQ(pinfo.buffer_access[0], 3u);
        CHECK_EQ(pinfo.buffer_type_size[0], 4u);
        CHECK_EQ(pinfo.buffer_type_align[0], 4u);
        CHECK_EQ(pinfo.tg[0], 64u);
        CHECK_EQ(pinfo.tg[1], 1u);
        CHECK_EQ(pinfo.tg[2], 1u);
        check_no_forbidden_runtime();

        uint32_t input[64];
        for (uint32_t i = 0; i < 64u; i++)
            input[i] = (i == 1u) ? 0xFFFFFFFFu : (10u + i);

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
        if (!mcb->_strictCapture) return 1;

        id<MTLBuffer> bufObj = [dev newBufferWithBytes:input length:sizeof input
                                                options:MTLResourceStorageModeShared];
        CHECK(bufObj != nil);
        NVMTLBuffer *buf = (NVMTLBuffer *)bufObj;
        if (!buf) return 1;
        CHECK(buf->_strictMem != NULL);
        CHECK(memcmp([buf contents], input, sizeof input) == 0);
        uintptr_t host_base = (uintptr_t)buf->_strictMem;

        id<MTLComputeCommandEncoder> encObj = [cbObj computeCommandEncoder];
        CHECK(encObj != nil);
        NVMTLComputeCommandEncoder *menc = (NVMTLComputeCommandEncoder *)encObj;
        if (!menc) return 1;
        [encObj setComputePipelineState:pso];
        [encObj setBuffer:bufObj offset:0 atIndex:0];
        [encObj dispatchThreadgroups:MTLSizeMake(1, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(mcb->_strictCapture), 1u);
        nvmtl_air_compute_dispatch_record_t rec;
        memset(&rec, 0, sizeof rec);
        CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(mcb->_strictCapture, 0u, &rec),
                 NVMTL_AIR_COMPUTE_OK);
        CHECK_EQ(rec.buffer_count, 1u);
        CHECK_EQ(rec.buffer_binding[0], 0u);
        CHECK_EQ(rec.buffer_offset[0], 0u);
        CHECK_EQ(rec.buffer_length[0], 256u);
        CHECK_EQ(rec.buffer_required[0], 256u);
        CHECK_EQ(rec.buffer_access[0], 3u);
        CHECK_EQ(rec.x_threads, 64u);
        CHECK_EQ(rec.n_user_data, 2u);
        CHECK_EQ(rec.user_data[0], (uint32_t)((uint64_t)host_base & 0xFFFFFFFFu));
        CHECK_EQ(rec.user_data[1], (uint32_t)((uint64_t)host_base >> 32));
        CHECK(rec.pm4_status == NVMTL_PM4_OK);
        CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS);
        CHECK_EQ(rec.pm4_ib[rec.pm4_dwords - 1u], 0xFFFF1000u);
        CHECK_EQ(rec.pipeline.isa_bytes, pinfo.isa_bytes);
        CHECK(rec.pipeline.isa_fnv1a64 == pinfo.isa_fnv1a64);
        char cerr[256];
        cerr[0] = 0;
        CHECK_EQ(nvmtl_air_compute_capture_validate(mcb->_strictCapture, cerr, sizeof cerr),
                 NVMTL_AIR_COMPUTE_OK);
        [encObj endEncoding];
        CHECK(menc->_strictEnded == YES);
        CHECK(memcmp([buf contents], input, sizeof input) == 0);
        check_no_forbidden_runtime();

        commit_expect_refusal(cbObj, "strict AIR offline capture validated");
        CHECK(memcmp([buf contents], input, sizeof input) == 0);
        check_no_forbidden_runtime();
        CHECK_EQ(atomic_load(&g_dlopen_bad), 0);
        CHECK_EQ(atomic_load(&g_dlsym_bad), 0);
        CHECK_EQ(atomic_load(&g_spawn_calls), 0);
        CHECK(strstr(g_last_dlopen, "libnullarc_air_nir.dylib") != NULL);

        printf("EVIDENCE_ITEM324_OBJC isa_bytes=%u instructions=%u vgprs=%u sgprs=%u "
               "rsrc1=0x%08x rsrc2=0x%08x rsrc3=0x%08x user_sgprs=%u buffers=%u "
               "binding=%u access=%u flags=%u tg=%ux%ux%u required=%llu "
               "fnv1a=%016llx pm4_dwords=%u pm4_first=0x%08x pm4_last=0x%08x\n",
               rec.pipeline.isa_bytes, rec.pipeline.instructions, rec.pipeline.vgprs,
               rec.pipeline.sgprs, rec.pipeline.rsrc1, rec.pipeline.rsrc2, rec.pipeline.rsrc3,
               rec.pipeline.user_sgpr_count, rec.buffer_count,
               rec.buffer_binding[0], rec.buffer_access[0], rec.buffer_flags[0],
               rec.tg[0], rec.tg[1], rec.tg[2],
               (unsigned long long)rec.buffer_required[0],
               (unsigned long long)rec.pipeline.isa_fnv1a64,
               rec.pm4_dwords, rec.pm4_ib[0], rec.pm4_ib[rec.pm4_dwords - 1u]);
        printf("item324_air_objc_accept: %s (%d checks) dlopen=%d dlsym=%d spawn=%d\n",
               g_failures ? "FAIL" : "PASS", g_checks,
               atomic_load(&g_dlopen_calls), atomic_load(&g_dlsym_calls),
               atomic_load(&g_spawn_calls));
        return g_failures ? 1 : 0;
    }
}
