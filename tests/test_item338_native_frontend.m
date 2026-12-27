/*
 * NullArc - Item 338 (stage 3I) strict Native Metal ObjC frontend -> 3H ABI
 * lifecycle integration test (CPU-only, offline).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Executes real production Objective-C methods from NVMTLDevice.m with the
 * strict hand-authored AIR fixtures to produce real 2I compute / 2L render
 * captures, then commits them through the strict ObjC frontend entry into the
 * pure-C frontend adapter -> real 3D/3E/3F/3G -> 3H integration ABI. Only the
 * outermost mock device transport and outer completion/timeout/device-loss
 * events are injected by the test harness. No GPU, IOKit device, Metal device
 * init, real submission or pixel output is performed or claimed.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <mach-o/dyld.h>
#import <dlfcn.h>
#import <spawn.h>
#include <pthread.h>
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

#import "NVMTLObjects.h"
#include "nvmtl_native_frontend_objc.h"
#include "item338_native_frontend_harness.h"
#include "item338_fixture.h"

static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ(a, b) do { \
    long long _a = (long long)(a), _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

#define CHECK_STR(a, b) do { \
    const char *_a = (a), *_b = (b); \
    g_checks++; \
    if (!_a || !_b || strcmp(_a, _b) != 0) { \
        fprintf(stderr, "FAIL %s:%d: %s='%s' != %s='%s'\n", __FILE__, __LINE__, #a, \
                _a ? _a : "(null)", #b, _b ? _b : "(null)"); \
        g_failures++; \
    } \
} while (0)

static uint64_t fe_cb_handle(id<MTLCommandBuffer> cb)
{
    return cb ? [(NVMTLCommandBuffer *)cb nvmtlNativeFrontendHandle] : 0u;
}

static uint64_t fe_q_handle(id<MTLCommandQueue> q)
{
    return q ? [(NVMTLCommandQueue *)q nvmtlNativeFrontendHandle] : 0u;
}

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
    int bad_image = 0;
    const uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (strstr(name, "libLLVM") || strstr(name, "libvulkan") ||
            strstr(name, "libnvmtl_translate"))
            bad_image = 1;
    }
    CHECK_EQ(bad_image, 0);
    CHECK(dlsym(RTLD_DEFAULT, "vkCreateInstance") == NULL);
    CHECK(dlsym(RTLD_DEFAULT, "LLVMContextCreate") == NULL);
    CHECK(dlsym(RTLD_DEFAULT, "nvmtl_translate") == NULL);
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

static id<MTLLibrary> load_fixture_library(id dev, const item338_fixture_t *fx, NSError **err)
{
    NSData *air = [NSData dataWithBytes:fx->data length:fx->size];
    NSData *mtlb = wrap_metallib(air);
    if (!mtlb) return nil;
    dispatch_data_t dd = dispatch_data_create(mtlb.bytes, mtlb.length,
                                              dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [dev newLibraryWithData:dd error:err];
}

@interface CBProbe : NSObject {
@public
    _Atomic int scheduled;
    _Atomic int completed;
    MTLCommandBufferStatus seen_status;
    NSError *__strong seen_error;
}
@end
@implementation CBProbe @end

static CBProbe *probe_attach(id<MTLCommandBuffer> cb)
{
    CBProbe *p = [CBProbe new];
    p->seen_status = MTLCommandBufferStatusNotEnqueued;
    [cb addScheduledHandler:^(id<MTLCommandBuffer> b) {
        (void)b;
        atomic_fetch_add(&p->scheduled, 1);
    }];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        if (b) {
            p->seen_status = b.status;
            p->seen_error = b.error;
        }
        atomic_fetch_add(&p->completed, 1);
    }];
    return p;
}

static MTLRenderPipelineDescriptor *make_render_desc(id<MTLFunction> vf, id<MTLFunction> ff)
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
    d.label = @"item338_render";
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

static MTLRenderPassDescriptor *make_pass(id<MTLTexture> tex)
{
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    return rpd;
}

static id<MTLCommandBuffer> encode_compute_cb(id dev, id<MTLCommandQueue> q,
                                              id<MTLComputePipelineState> pso,
                                              uint8_t fill)
{
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    if (b.contents) memset(b.contents, fill, 256);
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    [e setBuffer:b offset:0 atIndex:0];
    [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding];
    return cb;
}

static id<MTLCommandBuffer> encode_render_cb(id<MTLCommandQueue> q,
                                             id<MTLRenderPipelineState> pso,
                                             id<MTLTexture> tex, id<MTLBuffer> vb,
                                             BOOL draw, BOOL end_encoding)
{
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_pass(tex)];
    if (!e) return cb;
    [e setRenderPipelineState:pso];
    [e setViewport:(MTLViewport){ 0.0, 0.0, 64.0, 32.0, 0.0, 1.0 }];
    [e setScissorRect:(MTLScissorRect){ 0, 0, 64, 32 }];
    [e setVertexBuffer:vb offset:0 atIndex:1];
    if (draw) [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    if (end_encoding) [e endEncoding];
    return cb;
}

static void wait_prompt(id<MTLCommandBuffer> cb, const char *label)
{
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    [cb waitUntilCompleted];
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0;
    if (dt >= 2000000000ull) {
        fprintf(stderr, "FAIL %s: waitUntilCompleted stalled %llu ns\n", label,
                (unsigned long long)dt);
        g_failures++;
    }
    g_checks++;
}

static void commit_error_expect(id<MTLCommandBuffer> cb, const char *needle,
                                const char *label)
{
    CBProbe *p = probe_attach(cb);
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    [cb commit];
    const uint64_t commit_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0;
    CHECK(commit_ns < 2000000000ull);
    CHECK(cb.status == MTLCommandBufferStatusError);
    CHECK(cb.error != nil);
    NSString *desc = cb.error.localizedDescription ?: @"";
    if (needle && needle[0] && ![desc containsString:@(needle)]) {
        fprintf(stderr, "FAIL %s: error missing '%s': %s\n", label, needle, desc.UTF8String);
        g_failures++;
    }
    g_checks++;
    wait_prompt(cb, label);
    CHECK_EQ(atomic_load(&p->scheduled), 1);
    CHECK_EQ(atomic_load(&p->completed), 1);
    CHECK(p->seen_status == MTLCommandBufferStatusError);
    CHECK(p->seen_error != nil);
}

static int commit_pending(id<MTLCommandBuffer> cb, CBProbe *p, const char *label)
{
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    [cb commit];
    const uint64_t commit_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0;
    CHECK(commit_ns < 2000000000ull);
    if (cb.status == MTLCommandBufferStatusError) {
        fprintf(stderr, "FAIL %s: commit errored: %s\n", label,
                cb.error.localizedDescription.UTF8String ?: "(nil)");
        g_failures++;
        return 0;
    }
    [cb waitUntilScheduled];
    CHECK_EQ(atomic_load(&p->scheduled), 1);
    CHECK_EQ(atomic_load(&p->completed), 0);
    CHECK(fe_cb_handle(cb) != 0u);
    return 1;
}

static void finish_pending(id<MTLCommandBuffer> cb, CBProbe *p, const char *label,
                           BOOL want_ok)
{
    wait_prompt(cb, label);
    CHECK_EQ(atomic_load(&p->completed), 1);
    if (want_ok) {
        CHECK(cb.status == MTLCommandBufferStatusCompleted);
        CHECK(cb.error == nil);
        CHECK(p->seen_status == MTLCommandBufferStatusCompleted);
    } else {
        CHECK(cb.status == MTLCommandBufferStatusError);
        CHECK(cb.error != nil);
        CHECK(p->seen_status == MTLCommandBufferStatusError);
    }
}

static void check_stats_clean(item338_harness *h, item338_frontend_stats *fs,
                              item338_integration_stats *is, item338_resource_stats *rs)
{
    memset(fs, 0, sizeof *fs); memset(is, 0, sizeof *is); memset(rs, 0, sizeof *rs);
    CHECK_EQ(item338_harness_frontend_stats(h, fs), 0);
    CHECK_EQ(item338_harness_integration_stats(h, is), 0);
    CHECK_EQ(item338_harness_resource_stats(h, rs), 0);
    CHECK_EQ(fs->notifications_while_locked, 0u);
    CHECK_EQ(fs->notes_overflow, 0u);
    CHECK_EQ(fs->plan_destroy_errors, 0u);
    CHECK_EQ(fs->resource_release_errors, 0u);
    CHECK_EQ(is->fatal_errors, 0u);
    CHECK_EQ(is->three_e_max_depth, 1u);
    CHECK_EQ(is->three_e_reentry_rejections, 0u);
    CHECK_EQ(is->active_plans, 0u);
    CHECK_EQ(is->plan_objects_created, is->plan_objects_destroyed);
    CHECK_EQ(is->plan_ops_retain_calls, is->plan_ops_release_calls);
    CHECK_EQ(is->resource_ops_retain_calls, is->resource_ops_release_calls);
    CHECK_EQ(rs->active_resources, 0u);
    CHECK_EQ(rs->active_leases, 0u);
    CHECK_EQ(rs->active_usages, 0u);
    CHECK_EQ(rs->active_heaps, 0u);
    CHECK_EQ(rs->pins_ok, rs->unpins_ok);
    CHECK_EQ(rs->pins_failed, 0u);
    CHECK_EQ(rs->unpins_failed, 0u);
}

static void test_default_and_missing(item338_harness *h, id dev, id<MTLCommandQueue> q,
                                     id<MTLComputePipelineState> pso)
{
    @autoreleasepool {
        /* Default off: macro image still refuses exactly like the existing strict path. */
        unsetenv("NVMTL_NATIVE_FRONTEND");
        {
            id<MTLCommandBuffer> cb = encode_compute_cb(dev, q, pso, 0x11);
            commit_error_expect(cb, "GPU submission disabled in strict mode", "default off");
        }
        CHECK_EQ(item338_harness_probe_missing_backend(NULL, 0),
                 (int)NVMTL_NATIVE_FRONTEND_OK);

        /* Runtime opt-in on but no bound frontend backend: strict missing-backend rejection. */
        setenv("NVMTL_NATIVE_FRONTEND", "1", 1);
        {
            id<MTLCommandBuffer> cb = encode_compute_cb(dev, q, pso, 0x22);
            commit_error_expect(cb, "native frontend backend unavailable", "missing backend");
        }
        CHECK_EQ(item338_harness_set_terminal_listener_hook(h, 1), 0);
        check_no_forbidden_runtime("default/missing backend");
    }
}

static void test_compute(item338_harness *h, id dev, id<MTLCommandQueue> q,
                         id<MTLComputePipelineState> pso)
{
    @autoreleasepool {
        item338_harness_counters cnt0, cnt1;
        CHECK_EQ(item338_harness_counters_get(h, &cnt0), 0);
        id<MTLCommandBuffer> cb = encode_compute_cb(dev, q, pso, 0x33);
        CBProbe *p = probe_attach(cb);
        CHECK(commit_pending(cb, p, "compute commit"));
        uint64_t handle = fe_cb_handle(cb);
        CHECK(handle != 0u);
        item338_cmdbuf_info ci;
        CHECK_EQ(item338_harness_cmdbuf_info(h, handle, &ci), 0);
        CHECK_EQ(ci.pending, 1u);
        CHECK_EQ(ci.terminal, 0u);
        CHECK_EQ(ci.plan_destroyed, 0u);
        CHECK_EQ(ci.seq, 1u);
        CHECK_EQ(ci.pass_count, 1u);
        CHECK_EQ(ci.op_count, 1u);
        CHECK_EQ(ci.compute_passes, 1u);
        CHECK_EQ(ci.render_passes, 0u);
        CHECK_EQ(ci.resource_count, 1u);
        CHECK(ci.plan_digest != 0u);
        CHECK(ci.plan != 0u);
        CHECK_EQ(item338_harness_counters_get(h, &cnt1), 0);
        CHECK_EQ(cnt1.transport_calls, cnt0.transport_calls + 1);
        CHECK_EQ(cnt1.transport_accepts, cnt0.transport_accepts + 1);
        CHECK_EQ(cnt1.last_digest, ci.plan_digest);
        CHECK_EQ(cnt1.last_queue, ci.queue_id);
        CHECK_EQ(cnt1.last_seq, ci.seq);
        CHECK_EQ(cnt1.last_resource_count, 1u);
        char perr[128]; perr[0] = 0;
        CHECK_EQ(item338_harness_plan_validate(h, handle, perr, sizeof perr), 0);

        item338_fence_info fi;
        CHECK_EQ(item338_harness_fence_info(h, ci.queue_id, ci.seq, &fi), 0);
        CHECK_EQ(fi.state, 0); /* pending */
        CHECK_EQ(fi.submission_state, 1); /* in flight */
        CHECK_EQ(fi.backend_seqno, ci.backend_seqno);

        item338_resource_stats rs;
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 1u);
        CHECK_EQ(rs.active_leases, 1u);
        CHECK_EQ(rs.active_usages, 1u);
        CHECK_EQ(rs.pins_ok >= 1u, 1);

        CHECK_EQ(item338_harness_event_success(h, ci.queue_id, ci.seq, ci.backend_seqno), 0);
        finish_pending(cb, p, "compute completion", YES);

        CHECK_EQ(item338_harness_sync_count(h), 1);
        item338_sync_record sr;
        CHECK_EQ(item338_harness_sync_get(h, 0, &sr), 0);
        CHECK_EQ(sr.queue_id, ci.queue_id);
        CHECK_EQ(sr.seq, ci.seq);
        CHECK_EQ(sr.state, 3); /* success */
        CHECK_EQ(sr.reason, 0);
        CHECK_EQ(sr.timed_out_before_resolution, 0u);
        CHECK_EQ(sr.resource_count, 1u);

        CHECK_EQ(item338_harness_terminal_count(h), 1);
        item338_terminal_record tr;
        CHECK_EQ(item338_harness_terminal_get(h, 0, &tr), 0);
        CHECK_EQ(tr.cmdbuf, handle);
        CHECK_EQ(tr.queue_id, ci.queue_id);
        CHECK_EQ(tr.seq, ci.seq);
        CHECK_EQ(tr.plan_digest, ci.plan_digest);
        CHECK_EQ(tr.plan, ci.plan);
        CHECK_EQ(tr.status, 0);
        CHECK_EQ(tr.pass_count, 1u);
        CHECK_EQ(tr.op_count, 1u);
        CHECK_EQ(tr.compute_passes, 1u);
        CHECK_EQ(tr.resource_count, 1u);
        CHECK_EQ(tr.resources[0], ci.resources[0]);

        CHECK_EQ(item338_harness_qp_count(h), 1);
        item338_qp_record qp;
        CHECK_EQ(item338_harness_qp_get(h, 0, &qp), 0);
        CHECK_EQ(qp.queue_id, ci.queue_id);
        CHECK_EQ(qp.resolved_through_seq, ci.seq);
        CHECK_EQ(qp.all_success, 1u);

        CHECK_EQ(item338_harness_reclaim_count(h), 1);
        item338_reclaim_record rr;
        CHECK_EQ(item338_harness_reclaim_get(h, 0, &rr), 0);
        CHECK_EQ(rr.handle + 1u, ci.resources[0]);
        CHECK_EQ(rr.kind, 1); /* buffer */

        uint64_t plan1 = ci.plan;
        uint64_t res1 = ci.resources[0];
        memset(&ci, 0, sizeof ci);
        CHECK_EQ(item338_harness_cmdbuf_info(h, handle, &ci), 0);
        CHECK_EQ(ci.pending, 0u);
        CHECK_EQ(ci.terminal, 1u);
        CHECK_EQ(ci.plan_destroyed, 1u);
        CHECK_EQ(ci.state, 4); /* completed */
        CHECK_EQ(item338_harness_plan_validate(h, handle, perr, sizeof perr) != 0, 1);
        CHECK_EQ(item338_harness_fence_info(h, ci.queue_id, ci.seq, &fi), 0);
        CHECK_EQ(fi.state, 2); /* signaled */
        CHECK_EQ(fi.submission_state, 3); /* success */

        item338_frontend_stats fs;
        item338_integration_stats is;
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        check_stats_clean(h, &fs, &is, &rs);
        CHECK_EQ(fs.commits_accepted, 1u);
        CHECK_EQ(fs.plan_destroys, 1u);
        CHECK_EQ(fs.resources_created, 1u);
        CHECK_EQ(is.plan_objects_created, 1u);
        CHECK_EQ(is.plan_objects_destroyed, 1u);
        CHECK_EQ(is.sync_on_complete_calls, 1u);
        CHECK_EQ(is.sync_on_fence_calls, 1u);
        CHECK_EQ(is.d3_terminal_notifications, 1u);
        CHECK_EQ(is.d3_queue_complete_ok, 1u);
        CHECK_EQ(is.transport_accepts, 1u);
        CHECK_EQ(is.sync_duplicate_events, 0u);
        CHECK_EQ(rs.buffers_created, 1u);
        CHECK_EQ(rs.buffers_reclaimed, 1u);
        CHECK_EQ(rs.submissions_acquired, 1u);
        CHECK_EQ(rs.submission_bindings_retired, 1u);
        CHECK_EQ(rs.reclaim_notifications, 1u);
        CHECK(fs.observer_reentry_calls > 0u);
        item338_harness_counters cntq;
        CHECK_EQ(item338_harness_counters_get(h, &cntq), 0);
        CHECK(cntq.observer_query_attempts > 0);
        CHECK(cntq.observer_queries_ok > 0);

        CHECK_EQ(item338_harness_cmdbuf_destroy(h, handle), 0);
        CHECK_EQ(item338_harness_cmdbuf_destroy(h, handle), (int)NVMTL_NATIVE_FRONTEND_ERR_STALE);
        CHECK_EQ(item338_harness_cmdbuf_info(h, handle, &ci), (int)NVMTL_NATIVE_FRONTEND_ERR_STALE);

        /* Second identical compute capture: new plan/resource generations and seq 2. */
        id<MTLCommandBuffer> cb2 = encode_compute_cb(dev, q, pso, 0x44);
        CBProbe *p2 = probe_attach(cb2);
        CHECK(commit_pending(cb2, p2, "compute2 commit"));
        uint64_t handle2 = fe_cb_handle(cb2);
        item338_cmdbuf_info ci2;
        CHECK_EQ(item338_harness_cmdbuf_info(h, handle2, &ci2), 0);
        CHECK_EQ(ci2.seq, 2u);
        CHECK(ci2.plan != plan1);
        CHECK(ci2.resources[0] != res1);
        CHECK_EQ(item338_harness_event_success(h, ci2.queue_id, ci2.seq, ci2.backend_seqno), 0);
        finish_pending(cb2, p2, "compute2 completion", YES);
        CHECK_EQ(item338_harness_terminal_count(h), 2);
        CHECK_EQ(item338_harness_reclaim_count(h), 2);
        CHECK_EQ(item338_harness_cmdbuf_destroy(h, handle2), 0);
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 0u);
        CHECK_EQ(rs.active_leases, 0u);
        CHECK_EQ(rs.active_usages, 0u);
        CHECK_EQ(item338_harness_frontend_stats(h, &fs), 0);
        CHECK_EQ(fs.reuses_generation_bumps >= 1u, 1);
        check_no_forbidden_runtime("compute");
    }
}

static void test_draw(item338_harness *h, id dev, id<MTLCommandQueue> q,
                      id<MTLRenderPipelineState> pso)
{
    @autoreleasepool {
        const uint32_t TW = 64u, TH = 32u;
        const size_t pitch = 256u;
        uint8_t pattern[256 * 32];
        for (size_t i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)((i * 29u + 7u) & 0xFFu);
        uint8_t vbdata[48];
        float verts[3][4] = {
            { -0.75f, -0.5f, 0.25f, 1.0f },
            {  0.75f, -0.5f, 0.25f, 1.0f },
            {  0.0f,   0.75f, 0.25f, 1.0f },
        };
        memcpy(vbdata, verts, sizeof vbdata);
        id<MTLTexture> tex = [dev newTextureWithDescriptor:make_tex_desc(TW, TH, MTLPixelFormatBGRA8Unorm)];
        CHECK(tex != nil);
        [tex replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0
                 withBytes:pattern bytesPerRow:pitch];
        id<MTLBuffer> vb = [dev newBufferWithLength:sizeof vbdata
                                            options:MTLResourceStorageModeShared];
        CHECK(vb != nil);
        if (vb.contents) memcpy(vb.contents, vbdata, sizeof vbdata);
        id<MTLCommandBuffer> cb = encode_render_cb(q, pso, tex, vb, YES, YES);
        CBProbe *p = probe_attach(cb);
        CHECK(commit_pending(cb, p, "draw commit"));
        uint64_t handle = fe_cb_handle(cb);
        item338_cmdbuf_info ci;
        CHECK_EQ(item338_harness_cmdbuf_info(h, handle, &ci), 0);
        CHECK_EQ(ci.seq, 3u);
        CHECK_EQ(ci.pass_count, 1u);
        CHECK_EQ(ci.op_count, 1u);
        CHECK_EQ(ci.compute_passes, 0u);
        CHECK_EQ(ci.render_passes, 1u);
        CHECK_EQ(ci.resource_count, 2u);
        CHECK(ci.plan_digest != 0u);
        item338_harness_counters cnt;
        CHECK_EQ(item338_harness_counters_get(h, &cnt), 0);
        CHECK_EQ(cnt.last_resource_count, 2u);
        CHECK_EQ(cnt.last_seq, 3u);
        CHECK_EQ(item338_harness_event_success(h, ci.queue_id, ci.seq, ci.backend_seqno), 0);
        finish_pending(cb, p, "draw completion", YES);

        item338_terminal_record tr;
        CHECK_EQ(item338_harness_terminal_get(h, 2, &tr), 0);
        CHECK_EQ(tr.status, 0);
        CHECK_EQ(tr.render_passes, 1u);
        CHECK_EQ(tr.resource_count, 2u);
        item338_resource_stats rs;
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 0u);
        CHECK_EQ(rs.active_leases, 0u);
        CHECK_EQ(rs.active_usages, 0u);
        CHECK_EQ(rs.textures_created, 1u);
        CHECK_EQ(rs.textures_reclaimed, 1u);
        CHECK_EQ(rs.buffers_reclaimed, 3u); /* two compute buffers + vertex buffer */
        CHECK_EQ(item338_harness_reclaim_count(h), 4);
        uint8_t readback[256 * 32];
        memset(readback, 0, sizeof readback);
        [tex getBytes:readback bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0];
        CHECK(memcmp(readback, pattern, sizeof pattern) == 0);
        CHECK(vb.contents && memcmp(vb.contents, vbdata, sizeof vbdata) == 0);
        CHECK_EQ(item338_harness_cmdbuf_destroy(h, handle), 0);
        item338_fence_info fi;
        CHECK_EQ(item338_harness_fence_info(h, ci.queue_id, ci.seq, &fi), 0);
        CHECK_EQ(fi.state, 2);
        CHECK_EQ(fi.submission_state, 3);
        check_no_forbidden_runtime("draw");
    }
}

static void test_multipass(item338_harness *h, id dev, id<MTLCommandQueue> q,
                           id<MTLComputePipelineState> cpso,
                           id<MTLRenderPipelineState> rpso)
{
    @autoreleasepool {
        const uint32_t TW = 64u, TH = 32u;
        const size_t pitch = 256u;
        uint8_t pattern[256 * 32];
        for (size_t i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)((i * 17u + 3u) & 0xFFu);
        uint8_t vbdata[48];
        float verts[3][4] = {
            { -0.5f, -0.5f, 0.2f, 1.0f },
            {  0.5f, -0.5f, 0.2f, 1.0f },
            {  0.0f,  0.5f, 0.2f, 1.0f },
        };
        memcpy(vbdata, verts, sizeof vbdata);
        id<MTLTexture> tex = [dev newTextureWithDescriptor:make_tex_desc(TW, TH, MTLPixelFormatBGRA8Unorm)];
        [tex replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0
                 withBytes:pattern bytesPerRow:pitch];
        id<MTLBuffer> vb = [dev newBufferWithLength:sizeof vbdata
                                            options:MTLResourceStorageModeShared];
        if (vb.contents) memcpy(vb.contents, vbdata, sizeof vbdata);
        id<MTLCommandBuffer> ccb = encode_compute_cb(dev, q, cpso, 0x55);
        id<MTLCommandBuffer> rcb = encode_render_cb(q, rpso, tex, vb, YES, YES);
        CBProbe *pc = probe_attach(ccb);
        CBProbe *pr = probe_attach(rcb);
        NSError *berr = nil;
        BOOL ok = [(NVMTLCommandQueue *)q nvmtlNativeFrontendCommitBatch:@[ccb, rcb] error:&berr];
        CHECK(ok == YES);
        if (!ok)
            fprintf(stderr, "batch error: %s\n", berr.localizedDescription.UTF8String ?: "(nil)");
        CHECK(fe_cb_handle(ccb) != 0u);
        CHECK(fe_cb_handle(ccb) == fe_cb_handle(rcb));
        [ccb waitUntilScheduled];
        [rcb waitUntilScheduled];
        CHECK_EQ(atomic_load(&pc->completed), 0);
        CHECK_EQ(atomic_load(&pr->completed), 0);
        uint64_t handle = fe_cb_handle(ccb);
        item338_cmdbuf_info ci;
        CHECK_EQ(item338_harness_cmdbuf_info(h, handle, &ci), 0);
        CHECK_EQ(ci.seq, 4u);
        CHECK_EQ(ci.pass_count, 2u);
        CHECK_EQ(ci.op_count, 2u);
        CHECK_EQ(ci.compute_passes, 1u);
        CHECK_EQ(ci.render_passes, 1u);
        CHECK_EQ(ci.resource_count, 3u);
        CHECK(ci.plan_digest != 0u);
        int term_before = item338_harness_terminal_count(h);
        int reclaim_before = item338_harness_reclaim_count(h);
        CHECK_EQ(item338_harness_event_success(h, ci.queue_id, ci.seq, ci.backend_seqno), 0);
        finish_pending(ccb, pc, "multipass compute cb", YES);
        finish_pending(rcb, pr, "multipass render cb", YES);
        CHECK_EQ(item338_harness_terminal_count(h), term_before + 1);
        CHECK_EQ(item338_harness_reclaim_count(h), reclaim_before + 3);
        item338_terminal_record tr;
        CHECK_EQ(item338_harness_terminal_get(h, term_before, &tr), 0);
        CHECK_EQ(tr.cmdbuf, handle);
        CHECK_EQ(tr.status, 0);
        CHECK_EQ(tr.pass_count, 2u);
        CHECK_EQ(tr.op_count, 2u);
        CHECK_EQ(tr.compute_passes, 1u);
        CHECK_EQ(tr.render_passes, 1u);
        CHECK_EQ(tr.resource_count, 3u);
        uint8_t readback[256 * 32];
        memset(readback, 0, sizeof readback);
        [tex getBytes:readback bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0];
        CHECK(memcmp(readback, pattern, sizeof pattern) == 0);
        CHECK(vb.contents && memcmp(vb.contents, vbdata, sizeof vbdata) == 0);
        CHECK_EQ(item338_harness_cmdbuf_destroy(h, handle), 0);
        item338_resource_stats rs;
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 0u);
        CHECK_EQ(rs.active_leases, 0u);
        CHECK_EQ(rs.active_usages, 0u);
        check_no_forbidden_runtime("multipass");
    }
}

static void test_out_of_order_timeout(item338_harness *h, id dev, id<MTLCommandQueue> q,
                                      id<MTLComputePipelineState> pso)
{
    @autoreleasepool {
        id<MTLCommandBuffer> cbs[3];
        CBProbe *ps[3];
        item338_cmdbuf_info ci[3];
        for (int i = 0; i < 3; i++) {
            cbs[i] = encode_compute_cb(dev, q, pso, (uint8_t)(0x60 + i));
            ps[i] = probe_attach(cbs[i]);
            if (!commit_pending(cbs[i], ps[i], "ooo commit")) return;
            CHECK_EQ(item338_harness_cmdbuf_info(h, fe_cb_handle(cbs[i]), &ci[i]), 0);
            CHECK_EQ(ci[i].seq, (uint64_t)(5 + i));
        }
        CHECK_EQ(ci[0].queue_id, ci[1].queue_id);
        int sync0 = item338_harness_sync_count(h);
        int term0 = item338_harness_terminal_count(h);
        int qp0 = item338_harness_qp_count(h);
        int rec0 = item338_harness_reclaim_count(h);

        /* Resolve seq 3 then 2 out of order: 3G resolves each, 3D/ObjC stay pending. */
        CHECK_EQ(item338_harness_event_success(h, ci[2].queue_id, ci[2].seq, ci[2].backend_seqno), 0);
        CHECK_EQ(item338_harness_event_success(h, ci[1].queue_id, ci[1].seq, ci[1].backend_seqno), 0);
        CHECK_EQ(item338_harness_sync_count(h), sync0 + 2);
        CHECK_EQ(item338_harness_terminal_count(h), term0);
        CHECK_EQ(item338_harness_qp_count(h), qp0);
        CHECK_EQ(atomic_load(&ps[1]->completed), 0);
        CHECK_EQ(atomic_load(&ps[2]->completed), 0);
        item338_resource_stats rs;
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 3u);
        CHECK_EQ(rs.active_usages, 1u);
        item338_integration_stats is;
        CHECK_EQ(item338_harness_integration_stats(h, &is), 0);
        CHECK(is.sync_out_of_order_held >= 2u);

        CHECK_EQ(item338_harness_event_success(h, ci[0].queue_id, ci[0].seq, ci[0].backend_seqno), 0);
        finish_pending(cbs[0], ps[0], "ooo cb0", YES);
        finish_pending(cbs[1], ps[1], "ooo cb1", YES);
        finish_pending(cbs[2], ps[2], "ooo cb2", YES);
        CHECK_EQ(item338_harness_sync_count(h), sync0 + 3);
        CHECK_EQ(item338_harness_terminal_count(h), term0 + 3);
        CHECK_EQ(item338_harness_qp_count(h), qp0 + 1);
        CHECK_EQ(item338_harness_reclaim_count(h), rec0 + 3);
        item338_terminal_record tr[3];
        for (int i = 0; i < 3; i++) {
            CHECK_EQ(item338_harness_terminal_get(h, term0 + i, &tr[i]), 0);
            CHECK_EQ(tr[i].seq, (uint64_t)(5 + i)); /* strict FIFO delivery 1,2,3 */
            CHECK_EQ(tr[i].status, 0);
        }
        item338_qp_record qp;
        CHECK_EQ(item338_harness_qp_get(h, qp0, &qp), 0);
        CHECK_EQ(qp.resolved_through_seq, ci[2].seq);
        CHECK_EQ(qp.all_success, 1u);
        for (int i = 0; i < 3; i++) CHECK_EQ(item338_harness_cmdbuf_destroy(h, tr[i].cmdbuf), 0);

        /* Duplicates are ignored without callbacks/reclaims. */
        CHECK_EQ(item338_harness_event_success(h, ci[0].queue_id, ci[0].seq, ci[0].backend_seqno), 1);
        CHECK_EQ(item338_harness_event_failure(h, ci[1].queue_id, ci[1].seq, ci[1].backend_seqno, 3), 1);
        CHECK_EQ(item338_harness_sync_count(h), sync0 + 3);
        CHECK_EQ(item338_harness_terminal_count(h), term0 + 3);
        CHECK_EQ(item338_harness_reclaim_count(h), rec0 + 3);
        CHECK_EQ(item338_harness_integration_stats(h, &is), 0);
        CHECK_EQ(is.sync_duplicate_events, 2u);

        /* Timeout is non-terminal; duplicate/wrong backend seq rejected; late success resolves once. */
        id<MTLCommandBuffer> cb7 = encode_compute_cb(dev, q, pso, 0x77);
        CBProbe *p7 = probe_attach(cb7);
        CHECK(commit_pending(cb7, p7, "timeout commit"));
        uint64_t h7 = fe_cb_handle(cb7);
        item338_cmdbuf_info ci7;
        CHECK_EQ(item338_harness_cmdbuf_info(h, h7, &ci7), 0);
        CHECK_EQ(ci7.seq, 8u);
        int sync_t = item338_harness_sync_count(h);
        int term_t = item338_harness_terminal_count(h);
        CHECK_EQ(item338_harness_event_timeout(h, ci7.queue_id, ci7.seq), 0);
        CHECK_EQ(item338_harness_sync_count(h), sync_t);
        CHECK_EQ(item338_harness_terminal_count(h), term_t);
        CHECK_EQ(atomic_load(&p7->completed), 0);
        item338_submission_info si;
        CHECK_EQ(item338_harness_submission_info(h, ci7.queue_id, ci7.seq, &si), 0);
        CHECK_EQ(si.sync_state, 2); /* IN_FLIGHT_UNKNOWN */
        CHECK_EQ(si.sync_reason, 2); /* TIMEOUT */
        CHECK_EQ(si.timed_out_before_resolution, 1u);
        item338_fence_info fi;
        CHECK_EQ(item338_harness_fence_info(h, ci7.queue_id, ci7.seq, &fi), 0);
        CHECK_EQ(fi.state, 1); /* IN_FLIGHT_UNKNOWN */
        CHECK_EQ(fi.submission_state, 2);
        CHECK_EQ(fi.reason, 2);
        CHECK_EQ(item338_harness_event_timeout(h, ci7.queue_id, ci7.seq), 1);
        CHECK_EQ(item338_harness_event_success(h, ci7.queue_id, ci7.seq, 99u), -7); /* ERR_SEQ */
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 1u);
        CHECK_EQ(rs.active_usages, 1u);
        CHECK_EQ(item338_harness_event_success(h, ci7.queue_id, ci7.seq, ci7.backend_seqno), 0);
        finish_pending(cb7, p7, "late timeout success", YES);
        CHECK_EQ(item338_harness_sync_count(h), sync_t + 1);
        item338_sync_record sr;
        CHECK_EQ(item338_harness_sync_get(h, sync_t, &sr), 0);
        CHECK_EQ(sr.state, 3);
        CHECK_EQ(sr.timed_out_before_resolution, 1u);
        CHECK_EQ(item338_harness_terminal_count(h), term_t + 1);
        CHECK_EQ(item338_harness_fence_info(h, ci7.queue_id, ci7.seq, &fi), 0);
        CHECK_EQ(fi.state, 2); /* signaled */
        CHECK_EQ(fi.submission_state, 3);
        CHECK_EQ(item338_harness_event_success(h, ci7.queue_id, ci7.seq, ci7.backend_seqno), 1);
        CHECK_EQ(item338_harness_cmdbuf_destroy(h, h7), 0);
        CHECK_EQ(item338_harness_integration_stats(h, &is), 0);
        CHECK_EQ(is.sync_timeouts, 1u);
        CHECK_EQ(is.sync_timed_out_resolved, 1u);

        /* Timeout -> late GPU failure resolves once as Error/TRANSPORT. */
        id<MTLCommandBuffer> cb8 = encode_compute_cb(dev, q, pso, 0x88);
        CBProbe *p8 = probe_attach(cb8);
        CHECK(commit_pending(cb8, p8, "late failure commit"));
        uint64_t h8 = fe_cb_handle(cb8);
        item338_cmdbuf_info ci8;
        CHECK_EQ(item338_harness_cmdbuf_info(h, h8, &ci8), 0);
        CHECK_EQ(ci8.seq, 9u);
        CHECK_EQ(item338_harness_event_timeout(h, ci8.queue_id, ci8.seq), 0);
        CHECK_EQ(item338_harness_event_failure(h, ci8.queue_id, ci8.seq, ci8.backend_seqno, 3), 0);
        finish_pending(cb8, p8, "late timeout failure", NO);
        CHECK([cb8.error.localizedDescription containsString:@"native frontend"]);
        CHECK_EQ(item338_harness_fence_info(h, ci8.queue_id, ci8.seq, &fi), 0);
        CHECK_EQ(fi.state, 4); /* ERROR */
        CHECK_EQ(fi.submission_state, 5); /* TERMINATED */
        CHECK_EQ(fi.reason, 3); /* GPU_ERROR */
        CHECK_EQ(item338_harness_cmdbuf_destroy(h, h8), 0);
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 0u);
        CHECK_EQ(rs.active_leases, 0u);
        CHECK_EQ(rs.active_usages, 0u);
        check_no_forbidden_runtime("out-of-order/timeout");
    }
}

static void test_rejections(item338_harness *h, id dev, id<MTLCommandQueue> q,
                            id<MTLComputePipelineState> pso,
                            id<MTLRenderPipelineState> rpso)
{
    @autoreleasepool {
        item338_queue_info qi0, qi1;
        uint64_t qh = fe_q_handle(q);
        CHECK(qh != 0u);
        CHECK_EQ(item338_harness_queue_info(h, qh, &qi0), 0);
        item338_harness_counters cnt0, cnt1;
        CHECK_EQ(item338_harness_counters_get(h, &cnt0), 0);

        /* Open compute encoder: refused before any plan/resource/seq. */
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:b offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            /* no endEncoding */
            commit_error_expect(cb, "endEncoding is required before commit", "open compute encoder");
        }
        CHECK_EQ(item338_harness_counters_get(h, &cnt1), 0);
        CHECK_EQ(cnt1.transport_calls, cnt0.transport_calls);
        CHECK_EQ(cnt1.transport_refusals, cnt0.transport_refusals);
        CHECK_EQ(item338_harness_queue_info(h, qh, &qi1), 0);
        CHECK_EQ(qi1.last_submitted_seq, qi0.last_submitted_seq);

        /* Empty render capture (no draw) refused fail-closed. */
        {
            id<MTLTexture> tex = [dev newTextureWithDescriptor:make_tex_desc(64, 32, MTLPixelFormatBGRA8Unorm)];
            id<MTLBuffer> vb = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = encode_render_cb(q, rpso, tex, vb, NO, YES);
            commit_error_expect(cb, "native frontend refused", "empty render capture");
        }
        CHECK_EQ(item338_harness_counters_get(h, &cnt1), 0);
        CHECK_EQ(cnt1.transport_calls, cnt0.transport_calls);
        CHECK_EQ(item338_harness_queue_info(h, qh, &qi1), 0);
        CHECK_EQ(qi1.last_submitted_seq, qi0.last_submitted_seq);
        item338_resource_stats rs;
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 0u);
        CHECK_EQ(rs.active_leases, 0u);

        /* Transport refusal: sequence consumed, terminal error, resources retired once, no leak. */
        CHECK_EQ(item338_harness_set_refuse_next(h, 1), 0);
        int term0 = item338_harness_terminal_count(h);
        int rec0 = item338_harness_reclaim_count(h);
        {
            id<MTLCommandBuffer> cb = encode_compute_cb(dev, q, pso, 0x99);
            commit_error_expect(cb, "native frontend refused", "transport refusal");
            CHECK([cb.error.localizedDescription containsString:@"TRANSPORT"]);
        }
        CHECK_EQ(item338_harness_counters_get(h, &cnt1), 0);
        CHECK_EQ(cnt1.transport_calls, cnt0.transport_calls + 1);
        CHECK_EQ(cnt1.transport_refusals, cnt0.transport_refusals + 1);
        CHECK_EQ(item338_harness_terminal_count(h), term0 + 1);
        item338_terminal_record tr;
        CHECK_EQ(item338_harness_terminal_get(h, term0, &tr), 0);
        CHECK_EQ(tr.status, (int64_t)NVMTL_NATIVE_FRONTEND_ERR_TRANSPORT);
        CHECK_EQ(tr.seq, 10u);
        CHECK(tr.plan_digest != 0u);
        CHECK_EQ(item338_harness_reclaim_count(h), rec0 + 1);
        CHECK_EQ(item338_harness_queue_info(h, qh, &qi1), 0);
        CHECK_EQ(qi1.last_submitted_seq, 10u);
        CHECK_EQ(qi1.last_completed_seq, 10u);
        CHECK_EQ(qi1.failed_count, qi0.failed_count + 1u);
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 0u);
        CHECK_EQ(rs.active_leases, 0u);
        CHECK_EQ(rs.active_usages, 0u);

        /* Next submission continues at seq 11 in both layers. */
        {
            id<MTLCommandBuffer> cb = encode_compute_cb(dev, q, pso, 0xAA);
            CBProbe *p = probe_attach(cb);
            CHECK(commit_pending(cb, p, "post-refusal commit"));
            uint64_t hnd = fe_cb_handle(cb);
            item338_cmdbuf_info ci;
            CHECK_EQ(item338_harness_cmdbuf_info(h, hnd, &ci), 0);
            CHECK_EQ(ci.seq, 11u);
            CHECK_EQ(item338_harness_event_success(h, ci.queue_id, ci.seq, ci.backend_seqno), 0);
            finish_pending(cb, p, "post-refusal completion", YES);
            CHECK_EQ(item338_harness_cmdbuf_destroy(h, hnd), 0);
        }

        /* Stale queue handle / generation bump via the C ABI. */
        uint64_t qr1 = 0u, qr2 = 0u;
        CHECK_EQ(item338_harness_queue_register(h, 0x338338u, &qr1), 0);
        CHECK(qr1 != 0u);
        CHECK_EQ(item338_harness_queue_info(h, qr1, &qi1), 0);
        CHECK_EQ(item338_harness_queue_destroy(h, qr1), 0);
        CHECK_EQ(item338_harness_queue_destroy(h, qr1), (int)NVMTL_NATIVE_FRONTEND_ERR_STALE);
        CHECK_EQ(item338_harness_queue_info(h, qr1, &qi1), (int)NVMTL_NATIVE_FRONTEND_ERR_STALE);
        CHECK_EQ(item338_harness_queue_register(h, 0x338338u, &qr2), 0);
        CHECK(qr2 != 0u && qr2 != qr1);
        CHECK(nvmtl_native_frontend_handle_generation(qr2) !=
              nvmtl_native_frontend_handle_generation(qr1));
        CHECK_EQ(item338_harness_queue_destroy(h, qr2), 0);

        /* Adapter destroy while the real ObjC queue is live fails closed BUSY. */
        CHECK_EQ(item338_harness_adapter_destroy_expect_busy(h),
                 (int)NVMTL_NATIVE_FRONTEND_ERR_BUSY);
        check_no_forbidden_runtime("rejections");
    }
}

static void test_destroy_race(item338_harness *h, id dev, id<MTLComputePipelineState> pso)
{
    @autoreleasepool {
        id<MTLCommandQueue> qr = [dev newCommandQueue];
        CHECK(qr != nil);
        CHECK_EQ(item338_harness_set_terminal_listener_hook(h, 1), 0);

        /* Pending command buffer destroyed externally via C ABI: handle invalid
         * immediately, completion still reports original handle once. */
        {
            @autoreleasepool {
                id<MTLCommandBuffer> cb = encode_compute_cb(dev, qr, pso, 0xB1);
                CBProbe *p = probe_attach(cb);
                CHECK(commit_pending(cb, p, "destroy race C commit"));
                uint64_t hnd = fe_cb_handle(cb);
                item338_cmdbuf_info ci;
                CHECK_EQ(item338_harness_cmdbuf_info(h, hnd, &ci), 0);
                int term0 = item338_harness_terminal_count(h);
                int rec0 = item338_harness_reclaim_count(h);
                CHECK_EQ(item338_harness_cmdbuf_destroy(h, hnd), 0);
                CHECK_EQ(item338_harness_cmdbuf_destroy(h, hnd),
                         (int)NVMTL_NATIVE_FRONTEND_ERR_STALE);
                item338_resource_stats rs;
                CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
                CHECK_EQ(rs.active_resources, 1u);
                CHECK_EQ(rs.active_usages, 1u);
                CHECK_EQ(item338_harness_event_success(h, ci.queue_id, ci.seq, ci.backend_seqno), 0);
                finish_pending(cb, p, "destroy race C completion", YES);
                CHECK_EQ(item338_harness_terminal_count(h), term0 + 1);
                item338_terminal_record tr;
                CHECK_EQ(item338_harness_terminal_get(h, term0, &tr), 0);
                CHECK_EQ(tr.cmdbuf, hnd);
                CHECK_EQ(tr.status, 0);
                CHECK_EQ(item338_harness_reclaim_count(h), rec0 + 1);
                CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
                CHECK_EQ(rs.active_resources, 0u);
            }
        }
        /* Pending ObjC command buffer deallocated while in flight: associated
         * state invalidates the handle; completion arrives without crash; the
         * internal records still retire exactly once. */
        {
            uint64_t hnd = 0u, qid = 0u, seq = 0u, backend = 0u;
            int term0 = item338_harness_terminal_count(h);
            int rec0 = item338_harness_reclaim_count(h);
            __weak NVMTLCommandBuffer *weak_cb = nil;
            @autoreleasepool {
                id<MTLCommandBuffer> cb = encode_compute_cb(dev, qr, pso, 0xB2);
                CBProbe *p = probe_attach(cb);
                CHECK(commit_pending(cb, p, "destroy race objc commit"));
                hnd = fe_cb_handle(cb);
                item338_cmdbuf_info ci;
                CHECK_EQ(item338_harness_cmdbuf_info(h, hnd, &ci), 0);
                qid = ci.queue_id; seq = ci.seq; backend = ci.backend_seqno;
                weak_cb = (NVMTLCommandBuffer *)cb;
            }
            CHECK(weak_cb == nil); /* deallocated; associated state invalidated handle */
            item338_cmdbuf_info dead;
            CHECK_EQ(item338_harness_cmdbuf_info(h, hnd, &dead),
                     (int)NVMTL_NATIVE_FRONTEND_ERR_STALE);
            item338_resource_stats rs;
            CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
            CHECK_EQ(rs.active_resources, 1u);
            CHECK_EQ(rs.active_usages, 1u);
            CHECK_EQ(item338_harness_event_success(h, qid, seq, backend), 0);
            CHECK_EQ(item338_harness_terminal_count(h), term0 + 1);
            item338_terminal_record tr;
            CHECK_EQ(item338_harness_terminal_get(h, term0, &tr), 0);
            CHECK_EQ(tr.cmdbuf, hnd);
            CHECK_EQ(tr.status, 0);
            CHECK_EQ(item338_harness_reclaim_count(h), rec0 + 1);
            CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
            CHECK_EQ(rs.active_resources, 0u);
            CHECK_EQ(rs.active_leases, 0u);
            CHECK_EQ(rs.active_usages, 0u);
        }
        check_no_forbidden_runtime("destroy race");
    }
}

typedef struct fe_race_arg {
    item338_harness *h;
    uint64_t q, s, b;
    int rc;
} fe_race_arg;

static void *fe_race_worker(void *opaque)
{
    fe_race_arg *a = (fe_race_arg *)opaque;
    a->rc = item338_harness_event_success(a->h, a->q, a->s, a->b);
    return NULL;
}

static void test_queue_destroy_and_concurrent(item338_harness *h, id dev, id<MTLComputePipelineState> pso)
{
    @autoreleasepool {
        id<MTLCommandQueue> qr = [dev newCommandQueue];
        CHECK(qr != nil);
        CHECK_EQ(item338_harness_set_terminal_listener_hook(h, 1), 0);
        uint64_t qh = fe_q_handle(qr);
        CHECK(qh != 0u);

        /* Concurrent duplicate completion: exactly one OK and one DUPLICATE. */
        id<MTLCommandBuffer> cb = encode_compute_cb(dev, qr, pso, 0xC1);
        CBProbe *p = probe_attach(cb);
        CHECK(commit_pending(cb, p, "concurrent commit"));
        uint64_t hnd = fe_cb_handle(cb);
        item338_cmdbuf_info ci;
        CHECK_EQ(item338_harness_cmdbuf_info(h, hnd, &ci), 0);
        int term0 = item338_harness_terminal_count(h);
        int rec0 = item338_harness_reclaim_count(h);

        fe_race_arg ra[2];
        memset(ra, 0, sizeof ra);
        for (int i = 0; i < 2; i++) {
            ra[i].h = h; ra[i].q = ci.queue_id; ra[i].s = ci.seq; ra[i].b = ci.backend_seqno;
        }
        pthread_t th[2];
        CHECK_EQ(pthread_create(&th[0], NULL, fe_race_worker, &ra[0]), 0);
        CHECK_EQ(pthread_create(&th[1], NULL, fe_race_worker, &ra[1]), 0);
        CHECK_EQ(pthread_join(th[0], NULL), 0);
        CHECK_EQ(pthread_join(th[1], NULL), 0);
        int ok_count = (ra[0].rc == 0) + (ra[1].rc == 0);
        int dup_count = (ra[0].rc == 1) + (ra[1].rc == 1);
        CHECK_EQ(ok_count, 1);
        CHECK_EQ(dup_count, 1);
        finish_pending(cb, p, "concurrent completion", YES);
        CHECK_EQ(item338_harness_terminal_count(h), term0 + 1);
        CHECK_EQ(item338_harness_reclaim_count(h), rec0 + 1);
        CHECK_EQ(item338_harness_cmdbuf_destroy(h, hnd), 0);

        /* Queue destroy is BUSY while pending; a second submission completes. */
        id<MTLCommandBuffer> cb2 = encode_compute_cb(dev, qr, pso, 0xC2);
        CBProbe *p2 = probe_attach(cb2);
        CHECK(commit_pending(cb2, p2, "queue busy commit"));
        uint64_t h2 = fe_cb_handle(cb2);
        item338_cmdbuf_info ci2;
        CHECK_EQ(item338_harness_cmdbuf_info(h, h2, &ci2), 0);
        CHECK_EQ(item338_harness_queue_destroy(h, qh), (int)NVMTL_NATIVE_FRONTEND_ERR_BUSY);
        item338_queue_info qi;
        CHECK_EQ(item338_harness_queue_info(h, qh, &qi), 0);
        CHECK_EQ(qi.last_submitted_seq, ci2.seq);
        CHECK_EQ(item338_harness_event_success(h, ci2.queue_id, ci2.seq, ci2.backend_seqno), 0);
        finish_pending(cb2, p2, "queue busy completion", YES);
        CHECK_EQ(item338_harness_cmdbuf_destroy(h, h2), 0);
        CHECK_EQ(item338_harness_queue_destroy(h, qh), 0);
        CHECK_EQ(item338_harness_queue_destroy(h, qh), (int)NVMTL_NATIVE_FRONTEND_ERR_STALE);
        item338_resource_stats rs;
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 0u);
        CHECK_EQ(rs.active_leases, 0u);
        CHECK_EQ(rs.active_usages, 0u);
        check_no_forbidden_runtime("queue destroy/concurrent");
    }
}

static void test_device_loss(item338_harness *h, id dev, id<MTLCommandQueue> q,
                             id<MTLComputePipelineState> pso)
{
    @autoreleasepool {
        id<MTLCommandBuffer> cbs[3];
        CBProbe *ps[3];
        item338_cmdbuf_info ci[3];
        for (int i = 0; i < 3; i++) {
            cbs[i] = encode_compute_cb(dev, q, pso, (uint8_t)(0xD0 + i));
            ps[i] = probe_attach(cbs[i]);
            if (!commit_pending(cbs[i], ps[i], "loss commit")) return;
            CHECK_EQ(item338_harness_cmdbuf_info(h, fe_cb_handle(cbs[i]), &ci[i]), 0);
        }
        CHECK_EQ(item338_harness_event_timeout(h, ci[1].queue_id, ci[1].seq), 0);
        item338_integration_stats base;
        CHECK_EQ(item338_harness_integration_stats(h, &base), 0);
        int sync0 = item338_harness_sync_count(h);
        int term0 = item338_harness_terminal_count(h);
        int rec0 = item338_harness_reclaim_count(h);
        CHECK_EQ(item338_harness_event_device_lost(h), 0);
        for (int i = 0; i < 3; i++) finish_pending(cbs[i], ps[i], "loss completion", NO);
        CHECK_EQ(item338_harness_sync_count(h), sync0 + 3);
        CHECK_EQ(item338_harness_terminal_count(h), term0 + 3);
        CHECK_EQ(item338_harness_reclaim_count(h), rec0 + 3);
        item338_integration_stats is;
        CHECK_EQ(item338_harness_integration_stats(h, &is), 0);
        CHECK_EQ(is.sync_terminal_device_lost - base.sync_terminal_device_lost, 3u);
        CHECK_EQ(is.d3_device_latch_lost - base.d3_device_latch_lost, 1u);
        CHECK_EQ(is.d3_terminal_notifications - base.d3_terminal_notifications, 3u);
        CHECK_EQ(item338_harness_device_lost_status(h), (int)NVMTL_NATIVE_FRONTEND_ERR_DEVICE_LOST);
        for (int i = 0; i < 3; i++) {
            item338_terminal_record tr;
            CHECK_EQ(item338_harness_terminal_get(h, term0 + i, &tr), 0);
            CHECK_EQ(tr.status, (int64_t)NVMTL_NATIVE_FRONTEND_ERR_DEVICE_LOST);
            CHECK_EQ(tr.seq, ci[i].seq);
            CHECK_EQ(item338_harness_cmdbuf_destroy(h, tr.cmdbuf), 0);
            CHECK([cbs[i].error.localizedDescription containsString:@"native frontend"]);
        }
        item338_fence_info fi;
        CHECK_EQ(item338_harness_fence_info(h, ci[1].queue_id, ci[1].seq, &fi), 0);
        CHECK_EQ(fi.state, 4); /* ERROR */
        CHECK_EQ(fi.submission_state, 5); /* TERMINATED */
        CHECK_EQ(fi.reason, 4); /* DEVICE_LOST */
        CHECK_EQ(fi.timed_out_before_resolution, 1u);

        /* Repeated loss / late completion never re-notify. */
        CHECK_EQ(item338_harness_event_device_lost(h), 0);
        CHECK_EQ(item338_harness_event_success(h, ci[0].queue_id, ci[0].seq, ci[0].backend_seqno), 1);
        CHECK_EQ(item338_harness_event_timeout(h, ci[0].queue_id, ci[0].seq), 1);
        CHECK_EQ(item338_harness_terminal_count(h), term0 + 3);
        CHECK_EQ(item338_harness_sync_count(h), sync0 + 3);

        /* Post-loss work fails closed without partial submission or leak. */
        {
            item338_harness_counters cnt0, cnt1;
            CHECK_EQ(item338_harness_counters_get(h, &cnt0), 0);
            id<MTLCommandBuffer> cb = encode_compute_cb(dev, q, pso, 0xDD);
            commit_error_expect(cb, "native frontend refused", "post-loss commit");
            CHECK_EQ(item338_harness_counters_get(h, &cnt1), 0);
            CHECK_EQ(cnt1.transport_calls, cnt0.transport_calls);
        }
        item338_resource_stats rs;
        CHECK_EQ(item338_harness_resource_stats(h, &rs), 0);
        CHECK_EQ(rs.active_resources, 0u);
        CHECK_EQ(rs.active_leases, 0u);
        CHECK_EQ(rs.active_usages, 0u);
        check_no_forbidden_runtime("device loss");
    }
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s <libnullarc_air_nir.dylib> <real|double>\n", argv[0]);
        return 2;
    }
    const char *dylib = argv[1];
    const char *mode = argv[2];

    unsetenv("NVMTL_NATIVE_FRONTEND");
    setenv("NVMTL_AIR_STRICT", "1", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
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

    item338_harness *h = NULL;
    char herr[256];
    herr[0] = 0;
    CHECK_EQ(item338_harness_init(&h, herr, sizeof herr), 0);
    if (!h) {
        fprintf(stderr, "harness init failed: %s\n", herr);
        return 1;
    }

    Class devClass = NSClassFromString(@"NVMTLDevice");
    CHECK(devClass != Nil);
    if (!devClass) return 1;
    id dev = [devClass alloc];
    gNVMTLMainDevice = dev;

    item338_fixture_t fcompute, fvs, fps;
    memset(&fcompute, 0, sizeof fcompute);
    memset(&fvs, 0, sizeof fvs);
    memset(&fps, 0, sizeof fps);
    CHECK_EQ(item338_fixture_compute_add_one(&fcompute), 0);
    CHECK_EQ(item338_fixture_render_vbo_vs(&fvs), 0);
    CHECK_EQ(item338_fixture_render_ps_const(&fps), 0);

    NSError *err = nil;
    id<MTLLibrary> clib = load_fixture_library(dev, &fcompute, &err);
    CHECK(clib != nil && err == nil);
    id<MTLLibrary> vlib = load_fixture_library(dev, &fvs, &err);
    CHECK(vlib != nil && err == nil);
    id<MTLLibrary> plib = load_fixture_library(dev, &fps, &err);
    CHECK(plib != nil && err == nil);
    if (!clib || !vlib || !plib) {
        fprintf(stderr, "fixture library load failed: %s\n",
                err.localizedDescription.UTF8String ?: "(nil)");
        return 1;
    }
    id<MTLFunction> cfn = [clib newFunctionWithName:@"item319_add_one"];
    id<MTLFunction> vfn = [vlib newFunctionWithName:@"item326_vs_vbo"];
    id<MTLFunction> pfn = [plib newFunctionWithName:@"item326_ps_const"];
    CHECK(cfn && vfn && pfn);
    if (!cfn || !vfn || !pfn) return 1;
    err = nil;
    id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:cfn error:&err];
    CHECK(cpso != nil && err == nil);
    NSError *rerr = nil;
    id<MTLRenderPipelineState> rpso =
        [dev newRenderPipelineStateWithDescriptor:make_render_desc(vfn, pfn) error:&rerr];
    CHECK(rpso != nil && rerr == nil);
    if (!cpso || !rpso) {
        fprintf(stderr, "pipeline creation failed: %s\n",
                (rerr ?: err).localizedDescription.UTF8String ?: "(nil)");
        return 1;
    }

    item338_harness_set_terminal_listener_hook(h, 0);
    @autoreleasepool {
        id<MTLCommandQueue> q = [dev newCommandQueue];
        CHECK(q != nil);
        test_default_and_missing(h, dev, q, cpso);
        CHECK_EQ(item338_harness_set_reentry_probe(h, 1), 0);
        test_compute(h, dev, q, cpso);
        CHECK_EQ(item338_harness_set_reentry_probe(h, 0), 0);
        test_draw(h, dev, q, rpso);
        test_multipass(h, dev, q, cpso, rpso);
        test_out_of_order_timeout(h, dev, q, cpso);
        test_rejections(h, dev, q, cpso, rpso);
        test_destroy_race(h, dev, cpso);
        test_queue_destroy_and_concurrent(h, dev, cpso);
        test_device_loss(h, dev, q, cpso);

        /* Final cleanup: destroy the frontend queue handle, release ObjC objects,
         * unbind the bridge, then close the harness cleanly. */
        uint64_t qh = 0u;
        CHECK_EQ(item338_harness_queue_lookup(h, (uint64_t)(uintptr_t)(__bridge void *)q, &qh), 0);
        if (qh != 0u) {
            CHECK_EQ(item338_harness_queue_destroy(h, qh), 0);
            CHECK_EQ(item338_harness_queue_destroy(h, qh),
                     (int)NVMTL_NATIVE_FRONTEND_ERR_STALE);
        }
        q = nil;
        check_no_forbidden_runtime("end");
        CHECK_EQ(item338_harness_set_terminal_listener_hook(h, 0), 0);
    }
    item338_frontend_stats fs;
    item338_integration_stats is;
    item338_resource_stats rs;
    check_stats_clean(h, &fs, &is, &rs);

    item338_harness_counters cnt;
    item338_harness_counters_get(h, &cnt);
    printf("EVIDENCE_ITEM338 mode=%s checks=%d failures=%d accepted=%llu rejected=%llu "
           "terminals=%llu syncs=%llu reclaims=%llu qps=%llu transport=%d/%d/%d "
           "notifications_outside_lock=%llu observer_reentry=%llu max_cmdbufs=%llu "
           "dlopen_calls=%d\n",
           mode, g_checks, g_failures,
           (unsigned long long)fs.commits_accepted,
           (unsigned long long)fs.commits_rejected,
           (unsigned long long)fs.terminal_events,
           (unsigned long long)cnt.sync_events,
           (unsigned long long)cnt.reclaim_events,
           (unsigned long long)cnt.qp_events,
           cnt.transport_calls, cnt.transport_accepts, cnt.transport_refusals,
           (unsigned long long)fs.notifications_dispatched,
           (unsigned long long)fs.observer_reentry_calls,
           (unsigned long long)fs.max_cmdbuf_entries_used,
           atomic_load(&g_dlopen_calls));
    CHECK_EQ(item338_harness_close(h), 0);
    if (g_failures == 0)
        printf("test_item338_native_frontend: PASS (%d checks)\n", g_checks);
    else
        printf("test_item338_native_frontend: FAIL (%d checks, %d failures)\n",
               g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
