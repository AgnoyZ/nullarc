/*
 * test_item305_scenekit_wait_mock.m - CPU-only mock tests for the SceneKit probe bounded wait.
 *
 * SPDX-License-Identifier: MIT
 *
 * This test compiles the probe translation unit with its program main renamed and never calls
 * scnp_probe_program_main_disabled(), --live, MTLCreateSystemDefaultDevice(), SCNRenderer or any
 * GPU API. It exercises only the CPU-only timeout parser, bounded semaphore wait and the
 * bounded snapshot state machine with a mock renderer that returns images, hangs, throws or
 * reports empty TIFF data. The late-callback lifetime case verifies that a timed-out snapshot
 * drops its result, keeps the retained job/renderer alive until the worker returns, and releases
 * them afterwards (ASan/UBSan friendly). Every run reports gpu_calls=0 (mode=cpu-only).
 *
 * Build/run (compiled and executed by tests/test_item305_scenekit_bounded_wait.py):
 *   xcrun clang -fobjc-arc -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -framework Metal -framework SceneKit -framework AppKit -framework QuartzCore \
 *       -framework Foundation tests/test_item305_scenekit_wait_mock.m -o <out>
 */

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <SceneKit/SceneKit.h>

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define main scnp_probe_program_main_disabled
#include "../tools/metal_realapp_scenekit_probe.m"
#undef main

static _Atomic int g_mock_calls = 0;
static _Atomic int g_mock_dealloc = 0;
static _Atomic int g_mock_set_scene = 0;
static dispatch_semaphore_t g_mock_entered = NULL;
static dispatch_semaphore_t g_mock_release = NULL;
static dispatch_semaphore_t g_mock_exited = NULL;

@interface SCNOSMockImage : NSImage
@property (nonatomic, assign) BOOL provide_empty_tiff;
@end

@implementation SCNOSMockImage
- (NSData *)TIFFRepresentation
{
    if (self.provide_empty_tiff) return [NSData data];
    static const unsigned char kMockTiff[4] = { 'I', 'I', 42, 0 };
    return [NSData dataWithBytes:kMockTiff length:sizeof kMockTiff];
}
@end

/* behavior: 0 = success image, 1 = nil, 2 = hang until release, 3 = raise exception, 4 = empty TIFF */
@interface SCNOSMockRenderer : NSObject {
    id _scene;
}
@property (nonatomic, strong) id scene;
@property (nonatomic, assign) int behavior;
@end

@implementation SCNOSMockRenderer
- (id)scene { return _scene; }
- (void)setScene:(id)scene
{
    _scene = scene;
    atomic_fetch_add(&g_mock_set_scene, 1);
}
- (void)dealloc
{
    atomic_fetch_add(&g_mock_dealloc, 1);
}
- (NSImage *)snapshotAtTime:(NSTimeInterval)time withSize:(CGSize)size
           antialiasingMode:(SCNAntialiasingMode)mode
{
    (void)time;
    (void)size;
    (void)mode;
    atomic_fetch_add(&g_mock_calls, 1);
    if (g_mock_entered) dispatch_semaphore_signal(g_mock_entered);
    if (self.behavior == 2 && g_mock_release) {
        dispatch_semaphore_wait(g_mock_release,
                                dispatch_time(DISPATCH_TIME_NOW, (int64_t)5 * NSEC_PER_SEC));
    }
    if (g_mock_exited) dispatch_semaphore_signal(g_mock_exited);
    if (self.behavior == 1) return nil;
    if (self.behavior == 3) {
        @throw [NSException exceptionWithName:NSInternalInconsistencyException
                                       reason:@"mock snapshot exception"
                                     userInfo:nil];
    }
    SCNOSMockImage *img = [[SCNOSMockImage alloc] init];
    if (!img) return nil;
    img.provide_empty_tiff = (self.behavior == 4);
    return img;
}
@end

static int g_checks = 0;
static int g_fails = 0;
#define CHK(cond, msg) do {                                              \
    g_checks++;                                                          \
    if (!(cond)) {                                                       \
        g_fails++;                                                       \
        fprintf(stderr, "item305_scenekit_wait_mock FAIL: %s\n", (msg)); \
    }                                                                    \
} while (0)

static int call_bounded(SCNOSMockRenderer *mock, id scene, uint32_t timeout_ms,
                        int *pixels_non_empty, NSImage *__strong *snapshot_out,
                        double *elapsed_ms)
{
    return scn_snapshot_bounded((SCNRenderer *)(id)mock, (SCNScene *)(id)scene,
                                SCNAntialiasingModeNone, 0.0,
                                CGSizeMake((CGFloat)SCNP_DIM, (CGFloat)SCNP_DIM),
                                timeout_ms, pixels_non_empty, snapshot_out, elapsed_ms);
}

static int run_hanging_call(int *out_px, NSImage *__strong *out_snap, double *out_elapsed)
{
    SCNOSMockRenderer *mock = [[SCNOSMockRenderer alloc] init];
    mock.behavior = 2;
    NSObject *scene = [[NSObject alloc] init];
    return call_bounded(mock, scene, 1u, out_px, out_snap, out_elapsed);
}

static int mock_dealloc_reached_one(void)
{
    for (int waited = 0; waited < 200; waited += 10) {
        if (atomic_load(&g_mock_dealloc) == 1) return 1;
        usleep(10000);
    }
    return atomic_load(&g_mock_dealloc) == 1 ? 1 : 0;
}

int main(void)
{
    @autoreleasepool {
        /* Strict --timeout-ms parser boundaries. */
        uint32_t v = 0u;
        CHK(scn_parse_timeout_ms("1", &v) == 1 && v == 1u, "parser accepts 1");
        CHK(scn_parse_timeout_ms("2000", &v) == 1 && v == 2000u, "parser accepts 2000");
        CHK(scn_parse_timeout_ms("10000", &v) == 1 && v == 10000u, "parser accepts 10000");
        CHK(scn_parse_timeout_ms("0", &v) == 0, "parser rejects 0");
        CHK(scn_parse_timeout_ms("10001", &v) == 0, "parser rejects 10001");
        CHK(scn_parse_timeout_ms("-1", &v) == 0, "parser rejects sign");
        CHK(scn_parse_timeout_ms("+1", &v) == 0, "parser rejects plus");
        CHK(scn_parse_timeout_ms("1x", &v) == 0, "parser rejects suffix");
        CHK(scn_parse_timeout_ms(" 1", &v) == 0, "parser rejects space");
        CHK(scn_parse_timeout_ms("", &v) == 0, "parser rejects empty");
        CHK(scn_parse_timeout_ms(NULL, &v) == 0, "parser rejects NULL");
        CHK(scn_parse_timeout_ms("999999999999999999999999", &v) == 0, "parser rejects overflow");
        CHK(SCNP_DEFAULT_WAIT_TIMEOUT_MS == 2000u && SCNP_MAX_WAIT_TIMEOUT_MS == 10000u &&
            SCNP_EXIT_TIMEOUT == 5, "timeout defaults/max/exit preserved");

        /* Bounded semaphore wait: signaled, timeout, invalid. */
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        CHK(dispatch_semaphore_signal(sem) == 0 && scn_wait_semaphore_bounded(sem, 100u) == 1,
            "bounded wait accepts signaled semaphore");
        dispatch_semaphore_t sem_to = dispatch_semaphore_create(0);
        const double wt0 = scn_now_ms();
        const int wait_rc = scn_wait_semaphore_bounded(sem_to, 1u);
        const double wait_ms = scn_now_ms() - wt0;
        CHK(wait_rc == 0 && wait_ms >= 0.0 && wait_ms < 500.0,
            "bounded wait returns timeout without hanging");
        CHK(scn_wait_semaphore_bounded(sem_to, 0u) == 0, "bounded wait rejects zero bound");
        CHK(scn_wait_semaphore_bounded(sem_to, SCNP_MAX_WAIT_TIMEOUT_MS + 1u) == 0,
            "bounded wait rejects oversized bound");
        CHK(scn_wait_semaphore_bounded(NULL, 1u) == 0, "bounded wait rejects NULL semaphore");

        SCNOSMockRenderer *mock = [[SCNOSMockRenderer alloc] init];
        NSObject *scene = [[NSObject alloc] init];

        /* Invalid timeout fails closed before any worker submission. */
        atomic_store(&g_mock_calls, 0);
        int px = 7;
        NSImage *snap = nil;
        double elapsed = -1.0;
        int rc = call_bounded(mock, scene, 0u, &px, &snap, &elapsed);
        CHK(rc == SCNP_SNAPSHOT_TIMEOUT && px == 0 && snap == nil && elapsed == 0.0 &&
            atomic_load(&g_mock_calls) == 0,
            "zero timeout fails closed without submitting a snapshot");
        px = 7;
        snap = nil;
        elapsed = -1.0;
        rc = call_bounded(mock, scene, SCNP_MAX_WAIT_TIMEOUT_MS + 1u, &px, &snap, &elapsed);
        CHK(rc == SCNP_SNAPSHOT_TIMEOUT && px == 0 && snap == nil &&
            atomic_load(&g_mock_calls) == 0,
            "oversized timeout fails closed without submitting a snapshot");

        /* Normal success path. */
        mock.behavior = 0;
        atomic_store(&g_mock_calls, 0);
        atomic_store(&g_mock_set_scene, 0);
        px = 0;
        snap = nil;
        elapsed = -1.0;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed);
        CHK(rc == SCNP_SNAPSHOT_OK && px == 1 && snap != nil && elapsed >= 0.0 &&
            atomic_load(&g_mock_calls) == 1 && atomic_load(&g_mock_set_scene) == 1,
            "completed snapshot returns non-empty image through bounded wait");
        snap = nil;

        /* Nil image and empty TIFF representation fail closed as non-timeout failures. */
        mock.behavior = 1;
        atomic_store(&g_mock_calls, 0);
        px = 9;
        snap = nil;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed);
        CHK(rc == SCNP_SNAPSHOT_FAIL && px == 0 && snap == nil &&
            atomic_load(&g_mock_calls) == 1,
            "nil snapshot image fails without exposing pixels");
        mock.behavior = 4;
        atomic_store(&g_mock_calls, 0);
        px = 9;
        snap = nil;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed);
        CHK(rc == SCNP_SNAPSHOT_FAIL && px == 0 && snap == nil &&
            atomic_load(&g_mock_calls) == 1,
            "empty TIFF representation fails without exposing pixels");

        /* A mock SceneKit exception is contained on the worker and reported as failure. */
        mock.behavior = 3;
        atomic_store(&g_mock_calls, 0);
        px = 9;
        snap = nil;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed);
        CHK(rc == SCNP_SNAPSHOT_FAIL && px == 0 && snap == nil &&
            atomic_load(&g_mock_calls) == 1,
            "worker exception is contained and reported as snapshot failure");

        /* Hang + late callback lifetime: timeout returns promptly, caller outputs stay empty,
         * the job keeps the renderer/scene alive after the caller scope ends, and the late
         * worker result is dropped before the retained objects are released. */
        mock.behavior = 1;
        atomic_store(&g_mock_calls, 0);
        atomic_store(&g_mock_dealloc, 0);
        g_mock_entered = dispatch_semaphore_create(0);
        g_mock_release = dispatch_semaphore_create(0);
        g_mock_exited = dispatch_semaphore_create(0);
        int hpx = 123;
        NSImage *hsnap = nil;
        double hel = -1.0;
        const double ht0 = scn_now_ms();
        const int hrc = run_hanging_call(&hpx, &hsnap, &hel);
        const double hwall = scn_now_ms() - ht0;
        CHK(hrc == SCNP_SNAPSHOT_TIMEOUT, "hanging snapshot times out fail-closed");
        CHK(hpx == 0 && hsnap == nil, "timeout exposes no pixels or snapshot image");
        CHK(hwall >= 0.0 && hwall < 500.0, "timeout returns within bounded wall time");
        CHK(hel >= 0.0 && hel < 500.0, "timeout reports bounded elapsed time");
        if (g_mock_entered) {
            dispatch_semaphore_wait(g_mock_entered,
                                    dispatch_time(DISPATCH_TIME_NOW, (int64_t)2 * NSEC_PER_SEC));
        }
        CHK(atomic_load(&g_mock_calls) == 1, "hang worker reached mock snapshot once");
        CHK(atomic_load(&g_mock_dealloc) == 0,
            "job retains renderer after caller scope exit while worker is hung");
        dispatch_semaphore_signal(g_mock_release);
        if (g_mock_exited) {
            dispatch_semaphore_wait(g_mock_exited,
                                    dispatch_time(DISPATCH_TIME_NOW, (int64_t)2 * NSEC_PER_SEC));
        }
        CHK(mock_dealloc_reached_one() == 1, "late callback releases retained job objects");
        usleep(50000);
        CHK(hpx == 0 && hsnap == nil, "late callback cannot write caller outputs after timeout");

        /* A fresh snapshot still works after a timed-out one. */
        mock.behavior = 0;
        atomic_store(&g_mock_calls, 0);
        px = 0;
        snap = nil;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed);
        CHK(rc == SCNP_SNAPSHOT_OK && px == 1 && snap != nil &&
            atomic_load(&g_mock_calls) == 1,
            "successful bounded snapshot works after timeout");
        snap = nil;

        CHK(g_gpu_calls == 0u, "mock test performs no GPU/Metal device call");
        CHK(SCNP_DIM == 128u, "probe dimension unchanged");
    }
    printf("item305_scenekit_wait_mock: %s checks=%d failed=%d mode=cpu-only gpu_calls=%u\n",
           g_fails ? "FAIL" : "PASS", g_checks, g_fails, g_gpu_calls);
    return g_fails == 0 ? 0 : 1;
}
