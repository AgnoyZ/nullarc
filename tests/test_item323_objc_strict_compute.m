/*
 * NullArc - Item 323 macOS CPU-only production Objective-C integration test.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Executes the real production Objective-C methods compiled from the
 * NVMTLDevice.m umbrella translation unit in strict NVMTL_AIR_STRICT=1 mode:
 * library loading (newLibraryWithData:error:), function creation, compute PSO
 * (function and descriptor entries), hardware-free buffer creation, compute
 * encoder binding/dispatch/endEncoding and command-buffer commit. The 2I
 * BUFFER_OPS uint in-place read/add/write sample is the hand-authored AIR
 * fixture. Only the hardware and external frontend boundary are isolated:
 * no device init, no I/O Registry/Metal GPU, no Vulkan/RADV, no real GPU submit.
 * Dynamic-loader/subprocess edges are instrumented to prove no LLVM, air-opt,
 * legacy translator or Vulkan/RADV fallback is attempted.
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
#include "nvmtl_air_compute_capture.h"
#include "item323_air_fixture.h"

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
        return NULL; /* hard isolation: never load forbidden fallbacks */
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
    /* No Vulkan entry point was loaded into this process. */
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

static id<MTLLibrary> load_fixture_library(id dev, fixture_t *fx, NSError **err)
{
    NSData *air = [NSData dataWithBytes:fx->data length:fx->size];
    NSData *mtlb = wrap_metallib(air);
    if (!mtlb) return nil;
    dispatch_data_t dd = dispatch_data_create(mtlb.bytes, mtlb.length,
                                              dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [dev newLibraryWithData:dd error:err];
}

static void make_add_one_fixture(fixture_t *fx)
{
    spec_t s;
    meta_handles_t h;
    memset(&s, 0, sizeof s);
    memset(&h, 0, sizeof h);
    make_add_one(&s, &h);
    build_fixture(&s, fx);
}

static void make_two_buffers_fixture(fixture_t *fx)
{
    spec_t s;
    meta_handles_t h;
    memset(&s, 0, sizeof s);
    memset(&h, 0, sizeof h);
    make_two_buffers(&s, &h);
    build_fixture(&s, fx);
}

/* Commit helper: assert refusal, no hang, status/error and both callbacks. */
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
            if (done) {
                seen_status = done.status;
                seen_error = done.error;
            }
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
    CHECK(commit_ns < 2000000000ull); /* must return promptly, never hang */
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

        /* ---- 1. strict library load + function creation ---- */
        fixture_t addOne;
        make_add_one_fixture(&addOne);
        NSError *err = nil;
        id<MTLLibrary> libObj = load_fixture_library(dev, &addOne, &err);
        CHECK(libObj != nil);
        CHECK(err == nil);
        CHECK([libObj isKindOfClass:[NVMTLLibrary class]]);
        NVMTLLibrary *lib = (NVMTLLibrary *)libObj;
        if (!lib) { fprintf(stderr, "library load failed: %s\n", err.localizedDescription.UTF8String ?: "(nil)"); return 1; }
        CHECK(lib->_fns[@"item319_add_one"] != nil);
        CHECK([lib->_stages[@"item319_add_one"] isEqualToString:@"kernel"]);
        CHECK_STR(lib->_airs[@"item319_add_one"].UTF8String, kGoldenAddOne);
        check_no_forbidden_runtime("library load");

        /* Library refusal: malformed AIR/wrapper fails closed, no fallback. */
        {
            const uint8_t junk[4] = { 'B', 'C', 0xC0, 0xDE };
            NSData *jair = [NSData dataWithBytes:junk length:sizeof junk];
            NSData *jmtlb = wrap_metallib(jair);
            CHECK(jmtlb != nil);
            dispatch_data_t jdd = dispatch_data_create(jmtlb.bytes, jmtlb.length,
                                                       dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                                       DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            NSError *jerr = nil;
            id<MTLLibrary> jlib = [dev newLibraryWithData:jdd error:&jerr];
            CHECK(jlib == nil);
            CHECK(jerr != nil);
            check_no_forbidden_runtime("malformed library");
        }

        id<MTLFunction> fnObj = [lib newFunctionWithName:@"item319_add_one"];
        CHECK(fnObj != nil);
        CHECK([fnObj isKindOfClass:[NVMTLFunction class]]);
        NVMTLFunction *fn = (NVMTLFunction *)fnObj;
        CHECK([fn->_stage isEqualToString:@"kernel"]);
        CHECK(fn->_spirv.length > NVMTL_AIR_NVSC_HEADER_BYTES);
        CHECK(fn->_spirv.bytes != NULL);
        if (fn && fn->_spirv.length >= 4u && fn->_spirv.bytes)
            CHECK(memcmp(fn->_spirv.bytes, "NVSC", 4) == 0);
        if (fn && fn->_spirv.length >= 8u && fn->_spirv.bytes)
            CHECK_EQ(((const uint8_t *)fn->_spirv.bytes)[4], NVMTL_AIR_NVSC_VERSION);
        CHECK([lib newFunctionWithName:@"missing_entry"] == nil);
        {
            MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
            uint32_t cval = 1u;
            [cv setConstantValue:&cval type:MTLDataTypeUInt atIndex:0];
            NSError *cerr = nil;
            id<MTLFunction> cf = [lib newFunctionWithName:@"item319_add_one"
                                           constantValues:cv error:&cerr];
            CHECK(cf == nil);
            CHECK(cerr != nil);
            CHECK([cerr.localizedDescription containsString:@"function constant specialization is not supported"]);
        }
        CHECK_EQ(atomic_load(&g_dlopen_calls), 1);
        CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
        check_no_forbidden_runtime("function creation");

        /* ---- 2. production compute PSO (function + descriptor entries) ---- */
        err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fnObj error:&err];
        CHECK(pso != nil);
        CHECK(err == nil);
        CHECK([pso isKindOfClass:[NVMTLComputePipelineState class]]);
        NVMTLComputePipelineState *ps = (NVMTLComputePipelineState *)pso;
        CHECK(ps->_strictOnly == YES);
        CHECK(ps->_strictPipeline != NULL);
        CHECK_EQ([pso threadExecutionWidth], 32u);
        CHECK([pso maxTotalThreadsPerThreadgroup] >= 64u);
        nvmtl_air_compute_pipeline_info_t pinfo;
        memset(&pinfo, 0, sizeof pinfo);
        CHECK_EQ(nvmtl_air_compute_pipeline_info(ps->_strictPipeline, &pinfo), NVMTL_AIR_COMPUTE_OK);
        CHECK_STR(pinfo.entry_name, "item319_add_one");
        CHECK_EQ(pinfo.n_buffers, 1u);
        CHECK_EQ(pinfo.has_thread_position, 1u);
        CHECK_EQ(pinfo.tg[0], 64u);
        if (strcmp(mode, "real") == 0) CHECK_EQ(pinfo.isa_bytes, 72u);
        else CHECK_EQ(pinfo.isa_bytes, 4u);

        {
            MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
            pd.computeFunction = fnObj;
            pd.maxTotalThreadsPerThreadgroup = 64;
            MTLComputePipelineReflection *refl = nil;
            NSError *derr = nil;
            id<MTLComputePipelineState> pso2 =
                [dev newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionNone
                                                reflection:&refl error:&derr];
            CHECK(pso2 != nil);
            CHECK(derr == nil);
            CHECK([pso2 isKindOfClass:[NVMTLComputePipelineState class]]);
            CHECK(refl != nil);
        }
        {
            /* Non-NVSC / non-kernel / nil inputs fail closed with no fallback. */
            NSError *e1 = nil;
            id nilFn = nil;
            CHECK([dev newComputePipelineStateWithFunction:nilFn error:&e1] == nil);
            CHECK(e1 != nil);
            NVMTLFunction *plain = [NVMTLFunction new];
            plain->_fname = @"plain_spirv";
            plain->_stage = @"kernel";
            plain->_spirv = [NSData dataWithBytes:"SPV" length:3];
            NSError *e2 = nil;
            CHECK([dev newComputePipelineStateWithFunction:plain error:&e2] == nil);
            CHECK(e2 != nil);
            CHECK([e2.localizedDescription containsString:@"compute pipeline refused"]);
            MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
            pd.computeFunction = fnObj;
            pd.supportIndirectCommandBuffers = YES;
            NSError *e3 = nil;
            CHECK([dev newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionNone
                                                  reflection:NULL error:&e3] == nil);
            CHECK(e3 != nil);
            CHECK([e3.localizedDescription containsString:@"indirect command buffers are not supported"]);
            MTLComputePipelineDescriptor *pd2 = [MTLComputePipelineDescriptor new];
            pd2.computeFunction = fnObj;
            MTLLinkedFunctions *lf = [MTLLinkedFunctions new];
            lf.functions = @[fnObj];
            pd2.linkedFunctions = lf;
            NSError *e4 = nil;
            CHECK([dev newComputePipelineStateWithDescriptor:pd2 options:MTLPipelineOptionNone
                                                  reflection:NULL error:&e4] == nil);
            CHECK(e4 != nil);
            CHECK([e4.localizedDescription containsString:@"linked/private/binary functions are not supported"]);
            MTLComputePipelineDescriptor *pd3 = [MTLComputePipelineDescriptor new];
            NSError *e5 = nil;
            CHECK([dev newComputePipelineStateWithDescriptor:pd3 options:MTLPipelineOptionNone
                                                  reflection:NULL error:&e5] == nil);
            CHECK(e5 != nil);
        }
        check_no_forbidden_runtime("compute pipeline state");

        /* ---- 3. valid encoder binding, dispatch, endEncoding, commit ---- */
        uint32_t input[64];
        for (uint32_t i = 0; i < 64u; i++) input[i] = (i == 1u) ? 0xFFFFFFFFu : (10u + i);
        const uint32_t expected_input[4] = { 10u, 0xFFFFFFFFu, 12u, 13u };
        for (uint32_t i = 0; i < 4u; i++) CHECK_EQ(input[i], expected_input[i]);

        id<MTLCommandQueue> qObj = [dev newCommandQueue];
        CHECK(qObj != nil);
        CHECK([qObj isKindOfClass:[NVMTLCommandQueue class]]);
        NVMTLCommandQueue *mq = (NVMTLCommandQueue *)qObj;
        CHECK(mq->_strict == YES);
        id<MTLCommandBuffer> cbObj = [qObj commandBuffer];
        CHECK(cbObj != nil);
        CHECK([cbObj isKindOfClass:[NVMTLCommandBuffer class]]);
        NVMTLCommandBuffer *mcb = (NVMTLCommandBuffer *)cbObj;
        CHECK(mcb->_strictCapture != NULL);
        CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(mcb->_strictCapture), 0u);

        __weak NVMTLBuffer *weakBuf = nil;
        __weak NVMTLComputePipelineState *weakPS = nil;
        uintptr_t host_base = 0u;
        id<MTLComputeCommandEncoder> encObj = nil;
        {
            @autoreleasepool {
                id<MTLBuffer> bufObj = [dev newBufferWithBytes:input length:sizeof input
                                                        options:MTLResourceStorageModeShared];
                CHECK(bufObj != nil);
                CHECK([bufObj isKindOfClass:[NVMTLBuffer class]]);
                NVMTLBuffer *buf = (NVMTLBuffer *)bufObj;
                CHECK_EQ([buf length], (NSUInteger)sizeof input);
                CHECK(buf->_strictMem != NULL);
                CHECK([buf contents] == buf->_strictMem);
                CHECK_EQ([buf contents] == NULL, 0);
                CHECK(memcmp([buf contents], input, sizeof input) == 0);
                host_base = (uintptr_t)buf->_strictMem;
                weakBuf = buf;
                /* Provide our own strongly-held pipeline object for this flow,
                 * then drop it before dispatch to verify CB/capture retention. */
                NSError *perr = nil;
                id<MTLComputePipelineState> localPso =
                    [dev newComputePipelineStateWithFunction:fnObj error:&perr];
                CHECK(localPso != nil);
                weakPS = (NVMTLComputePipelineState *)localPso;
                encObj = [cbObj computeCommandEncoder];
                CHECK(encObj != nil);
                CHECK([encObj isKindOfClass:[NVMTLComputeCommandEncoder class]]);
                [encObj setComputePipelineState:localPso];
                [encObj setBuffer:bufObj offset:0 atIndex:0];
                /* localPso/bufObj drop at pool end; CB retains both */
            }
        }
        CHECK(weakBuf != nil); /* command buffer must keep the bound buffer alive */
        CHECK(weakPS != nil);  /* command buffer must keep the pipeline state alive */
        NVMTLComputeCommandEncoder *menc = (NVMTLComputeCommandEncoder *)encObj;
        CHECK(menc->_cb == mcb);
        CHECK(menc->_strictEnded == NO);
        [encObj dispatchThreadgroups:MTLSizeMake(1, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(mcb->_strictCapture), 1u);
        nvmtl_air_compute_dispatch_record_t rec;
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
        CHECK_EQ(rec.pipeline.n_buffers, 1u);
        CHECK_EQ(rec.pipeline.buffer_access[0], 3u);
        char cerr[256];
        cerr[0] = 0;
        CHECK_EQ(nvmtl_air_compute_capture_validate(mcb->_strictCapture, cerr, sizeof cerr),
                 NVMTL_AIR_COMPUTE_OK);
        [encObj endEncoding];
        CHECK(menc->_strictEnded == YES);
        CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(mcb->_strictCapture), 1u);
        CHECK(memcmp([weakBuf contents], input, sizeof input) == 0); /* no GPU write */
        check_no_forbidden_runtime("valid capture before commit");

        /* Commit: validates capture, refuses submission, reports error, no hang, callbacks once. */
        commit_expect_refusal(cbObj, "strict AIR offline capture validated", 1, 1, "valid commit");
        CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(mcb->_strictCapture), 1u);
        check_no_forbidden_runtime("valid commit");
        /* Commit is idempotent in error and must not re-run callbacks. */
        {
            _Atomic int *again = (_Atomic int *)calloc(1u, sizeof *again);
            [cbObj addCompletedHandler:^(id<MTLCommandBuffer> done) { (void)done; atomic_fetch_add(again, 1); }];
            const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
            [cbObj commit];
            CHECK(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0 < 2000000000ull);
            [cbObj waitUntilCompleted];
            /* The late handler is invoked once; state remains Error. */
            CHECK_EQ(atomic_load(again), 1);
            CHECK(cbObj.status == MTLCommandBufferStatusError);
            CHECK(cbObj.error != nil);
            free(again);
        }
        printf("EVIDENCE_OBJC valid mode=%s isa_bytes=%u fnv1a=%016llx pm4_dwords=%u "
               "user_sgprs=%u binding=%u access=%u flags=%u tg=%ux%ux%u required=%llu\n",
               mode, rec.pipeline.isa_bytes, (unsigned long long)rec.pipeline.isa_fnv1a64,
               rec.pm4_dwords, rec.pipeline.user_sgpr_count, rec.buffer_binding[0],
               rec.buffer_access[0], rec.buffer_flags[0], rec.tg[0], rec.tg[1], rec.tg[2],
               (unsigned long long)rec.buffer_required[0]);

        /* ---- 4. dispatchThreads path (two-block grid, larger buffer) ---- */
        {
            @autoreleasepool {
                id<MTLCommandBuffer> cb2 = [qObj commandBuffer];
                CHECK(cb2 != nil);
                NVMTLCommandBuffer *mcb2 = (NVMTLCommandBuffer *)cb2;
                uint32_t big[128];
                for (uint32_t i = 0; i < 128u; i++) big[i] = i;
                id<MTLBuffer> b2 = [dev newBufferWithLength:sizeof big options:MTLResourceStorageModeShared];
                CHECK(b2 != nil);
                CHECK_EQ([b2 length], (NSUInteger)sizeof big);
                id<MTLComputeCommandEncoder> e2 = [cb2 computeCommandEncoder];
                CHECK(e2 != nil);
                [e2 setComputePipelineState:pso];
                [e2 setBuffer:b2 offset:0 atIndex:0];
                [e2 dispatchThreads:MTLSizeMake(128, 1, 1)
             threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(mcb2->_strictCapture), 1u);
                nvmtl_air_compute_dispatch_record_t r2;
                CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(mcb2->_strictCapture, 0u, &r2),
                         NVMTL_AIR_COMPUTE_OK);
                CHECK_EQ(r2.grid[0], 2u);
                CHECK_EQ(r2.x_threads, 128u);
                CHECK_EQ(r2.buffer_required[0], 512u);
                CHECK_EQ(r2.buffer_length[0], 512u);
                [e2 endEncoding];
                CHECK_EQ(nvmtl_air_compute_capture_validate(mcb2->_strictCapture, cerr, sizeof cerr),
                         NVMTL_AIR_COMPUTE_OK);
                commit_expect_refusal(cb2, "strict AIR offline capture validated", 1, 1, "dispatchThreads commit");
                check_no_forbidden_runtime("dispatchThreads");
            }
        }

        /* ---- 5. two-buffer fixture ABI (out write + in read) ---- */
        {
            fixture_t two;
            make_two_buffers_fixture(&two);
            NSError *terr = nil;
            id<MTLLibrary> tlib = load_fixture_library(dev, &two, &terr);
            CHECK(tlib != nil);
            CHECK(terr == nil);
            id<MTLFunction> tfn = [tlib newFunctionWithName:@"item319_add_two_buffers"];
            CHECK(tfn != nil);
            NSError *perr = nil;
            id<MTLComputePipelineState> tps = [dev newComputePipelineStateWithFunction:tfn error:&perr];
            CHECK(tps != nil && perr == nil);
            id<MTLCommandBuffer> tcb = [qObj commandBuffer];
            CHECK(tcb != nil);
            NVMTLCommandBuffer *mtcb = (NVMTLCommandBuffer *)tcb;
            id<MTLBuffer> outb = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLBuffer> inb = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            CHECK(outb && inb);
            id<MTLComputeCommandEncoder> te = [tcb computeCommandEncoder];
            CHECK(te != nil);
            [te setComputePipelineState:tps];
            [te setBuffer:outb offset:0 atIndex:0];
            [te setBuffer:inb offset:0 atIndex:1];
            [te dispatchThreadgroups:MTLSizeMake(1, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(mtcb->_strictCapture), 1u);
            nvmtl_air_compute_dispatch_record_t trec;
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(mtcb->_strictCapture, 0u, &trec),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(trec.buffer_count, 2u);
            CHECK_EQ(trec.buffer_binding[0], 0u);
            CHECK_EQ(trec.buffer_binding[1], 1u);
            CHECK_EQ(trec.buffer_access[0], 2u); /* out */
            CHECK_EQ(trec.buffer_access[1], 1u); /* in */
            CHECK_EQ(trec.n_user_data, 4u);
            CHECK_EQ(trec.user_data[0], (uint32_t)((uintptr_t)((NVMTLBuffer *)outb)->_strictMem & 0xFFFFFFFFu));
            CHECK_EQ(trec.user_data[2], (uint32_t)((uintptr_t)((NVMTLBuffer *)inb)->_strictMem & 0xFFFFFFFFu));
            [te endEncoding];
            commit_expect_refusal(tcb, "strict AIR offline capture validated", 1, 1, "two buffers commit");
            check_no_forbidden_runtime("two buffers");
        }

        /* ---- 6. missing / out-of-bounds / alignment / foreign bindings ---- */
        {
            /* Missing binding */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 0u);
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"required buffer unbound"]);
            [e endEncoding];
            commit_expect_refusal(cb, "required buffer unbound", 1, 1, "missing binding commit");
        }
        {
            /* Out-of-bounds grid requires 512 bytes on a 256-byte bound buffer. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:b offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 0u);
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"dispatch buffer bounds exceeded"]);
            [e endEncoding];
            commit_expect_refusal(cb, "dispatch buffer bounds exceeded", 1, 1, "out-of-bounds commit");
        }
        {
            /* Offset pushes the required 256-byte range past the 256-byte length. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:b offset:4 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 0u);
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"dispatch buffer bounds exceeded"]);
            [e endEncoding];
            commit_expect_refusal(cb, "dispatch buffer bounds exceeded", 1, 1, "offset out-of-bounds commit");
        }
        {
            /* Misaligned offset is refused at bind time. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:b offset:1 atIndex:0];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 0u);
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"binding offset misaligned"]);
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 0u);
            [e endEncoding];
            commit_expect_refusal(cb, "binding offset misaligned", 1, 1, "alignment commit");
        }
        {
            /* Non-strict / foreign buffer object is refused fail-closed. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            NVMTLBuffer *fake = [NVMTLBuffer new];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:fake offset:0 atIndex:0];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 0u);
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"no strict host backing"]);
            [e endEncoding];
            commit_expect_refusal(cb, "no strict host backing", 1, 1, "foreign buffer commit");
        }
        {
            /* Missing pipeline and unbind ordering. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 0u);
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"no strict NVSC compute pipeline set"]);
            [e endEncoding];
            commit_expect_refusal(cb, "no strict NVSC compute pipeline set", 1, 1, "no pipeline commit");
        }
        {
            /* Non-strict pipeline object refused. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLComputePipelineState *fakePs = [NVMTLComputePipelineState new];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:fakePs];
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"requires a strict native NVSC compute pipeline state"]);
            [e endEncoding];
            commit_expect_refusal(cb, "requires a strict native NVSC compute pipeline state", 1, 1, "fake pipeline commit");
        }
        check_no_forbidden_runtime("binding negatives");

        /* ---- 7. illegal ordering: operations after endEncoding ---- */
        {
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:b offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 1u);
            [e endEncoding];
            /* Further encoding after endEncoding is refused without changing the capture. */
            [e setBuffer:b offset:0 atIndex:0];
            CHECK(cb.error != nil);
            CHECK([cb.error.localizedDescription containsString:@"operation after endEncoding is refused"]);
            [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 1u);
            CHECK_EQ(nvmtl_air_compute_capture_validate(m->_strictCapture, cerr, sizeof cerr),
                     NVMTL_AIR_COMPUTE_OK);
            commit_expect_refusal(cb, "operation after endEncoding is refused", 1, 1, "after-end commit");
        }
        {
            /* Committing with an encoder still open is an illegal order. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:b offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 1u);
            commit_expect_refusal(cb, "endEncoding is required before commit", 1, 1,
                                  "open encoder commit");
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(m->_strictCapture), 1u);
        }
        {
            /* Empty capture commit refuses explicitly and still calls handlers. */
            id<MTLCommandBuffer> cb = [qObj commandBuffer];
            NVMTLCommandBuffer *m = (NVMTLCommandBuffer *)cb;
            char ec[256];
            ec[0] = 0;
            CHECK_EQ(nvmtl_air_compute_capture_validate(m->_strictCapture, ec, sizeof ec),
                     NVMTL_AIR_COMPUTE_ERR_CAPTURE_EMPTY);
            commit_expect_refusal(cb, "strict AIR offline capture refused (capture empty)", 1, 1,
                                  "empty capture commit");
        }
        check_no_forbidden_runtime("ordering negatives");

        /* Final global runtime isolation assertions. */
        CHECK_EQ(atomic_load(&g_dlopen_bad), 0);
        CHECK_EQ(atomic_load(&g_dlsym_bad), 0);
        CHECK_EQ(atomic_load(&g_spawn_calls), 0);
        CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
        printf("test_item323_objc_strict_compute: %s (%d checks) mode=%s dlopen=%d dlsym=%d\n",
               g_failures ? "FAIL" : "PASS", g_checks, mode,
               atomic_load(&g_dlopen_calls), atomic_load(&g_dlsym_calls));
        return g_failures ? 1 : 0;
    }
}
