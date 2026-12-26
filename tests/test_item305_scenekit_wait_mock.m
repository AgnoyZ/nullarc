/*
 * test_item305_scenekit_wait_mock.m - CPU-only gated mock tests for the SceneKit probe bounded wait.
 *
 * SPDX-License-Identifier: MIT
 *
 * This test compiles the probe translation unit with its program main renamed and never calls
 * scnp_probe_program_main_disabled(), --live, MTLCreateSystemDefaultDevice(), SCNRenderer or any
 * GPU API. It shares production logic (stage admission, absolute monotonic deadline, synchronized
 * cancellation, worker stages, publication/take-result and the on-queue waiter) with a mock
 * renderer/image and an injectable deterministic clock for:
 *   - delayed start (suspended serial queue gate and expired fake deadline): zero scene/snapshot/TIFF;
 *   - late return (mock snapshot advances fake clock past deadline): zero TIFF readback, zero publish;
 *   - deadline boundaries (exact deadline admission denial, absolute-deadline waiter);
 *   - normal success (gated mock returns a non-empty image through all admitted stages);
 *   - hung in-flight snapshot (uncancellable classification, zero TIFF, late result dropped and
 *     retained job/renderer released afterwards) under ASan/UBSan.
 * Every run reports gpu_calls=0 (mode=cpu-only).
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
static _Atomic int g_mock_tiff_calls = 0;
static _Atomic uint64_t g_fake_now_ns = 0;
static dispatch_semaphore_t g_mock_entered = NULL;
static dispatch_semaphore_t g_mock_release = NULL;
static dispatch_semaphore_t g_mock_exited = NULL;

static uint64_t mock_clock_ns(void)
{
    return atomic_load(&g_fake_now_ns);
}

static void reset_mock_counters(void)
{
    atomic_store(&g_mock_calls, 0);
    atomic_store(&g_mock_dealloc, 0);
    atomic_store(&g_mock_set_scene, 0);
    atomic_store(&g_mock_tiff_calls, 0);
}

@interface SCNOSMockImage : NSImage
@property (nonatomic, assign) BOOL provide_empty_tiff;
@end

@implementation SCNOSMockImage
- (NSData *)TIFFRepresentation
{
    atomic_fetch_add(&g_mock_tiff_calls, 1);
    if (self.provide_empty_tiff) return [NSData data];
    static const unsigned char kMockTiff[4] = { 'I', 'I', 42, 0 };
    return [NSData dataWithBytes:kMockTiff length:sizeof kMockTiff];
}
@end

/* behavior: 0 = success image, 1 = nil, 2 = hang until release, 3 = raise exception, 4 = empty TIFF.
 * advance_clock_on_snapshot_ns!=0 moves the fake clock forward inside the snapshot call to model a
 * late in-flight return that crosses the absolute deadline before TIFF readback admission. */
@interface SCNOSMockRenderer : NSObject {
    id _scene;
}
@property (nonatomic, strong) id scene;
@property (nonatomic, assign) int behavior;
@property (nonatomic, assign) uint64_t advance_clock_on_snapshot_ns;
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
    if (self.advance_clock_on_snapshot_ns != 0u) {
        atomic_store(&g_fake_now_ns, self.advance_clock_on_snapshot_ns);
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

static int stage_admitted(const SCNPSnapshotJob *job, scn_snapshot_stage stage)
{
    return (job->admitted_mask & (1u << (unsigned)stage)) != 0u;
}

static int call_bounded(SCNOSMockRenderer *mock, id scene, uint32_t timeout_ms,
                        int *pixels_non_empty, NSImage *__strong *snapshot_out,
                        double *elapsed_ms, int *in_flight_stage)
{
    return scn_snapshot_bounded((SCNRenderer *)(id)mock, (SCNScene *)(id)scene,
                                SCNAntialiasingModeNone, 0.0,
                                CGSizeMake((CGFloat)SCNP_DIM, (CGFloat)SCNP_DIM),
                                timeout_ms, pixels_non_empty, snapshot_out,
                                elapsed_ms, in_flight_stage);
}

static int call_bounded_on_queue(SCNOSMockRenderer *mock, id scene, uint32_t timeout_ms,
                                 dispatch_queue_t worker_queue, int *pixels_non_empty,
                                 NSImage *__strong *snapshot_out, double *elapsed_ms,
                                 int *in_flight_stage)
{
    return scn_snapshot_bounded_on_queue((SCNRenderer *)(id)mock, (SCNScene *)(id)scene,
                                         SCNAntialiasingModeNone, 0.0,
                                         CGSizeMake((CGFloat)SCNP_DIM, (CGFloat)SCNP_DIM),
                                         timeout_ms, worker_queue, pixels_non_empty,
                                         snapshot_out, elapsed_ms, in_flight_stage);
}

static SCNPSnapshotJob *make_job(SCNOSMockRenderer *mock, id scene, uint64_t deadline_ns)
{
    SCNPSnapshotJob *job = [[SCNPSnapshotJob alloc] init];
    job->renderer = (SCNRenderer *)(id)mock;
    job->scene = (SCNScene *)(id)scene;
    job->mode = SCNAntialiasingModeNone;
    job->time = 0.0;
    job->size = CGSizeMake((CGFloat)SCNP_DIM, (CGFloat)SCNP_DIM);
    job->deadline_ns = deadline_ns;
    return job;
}

static void run_worker_with_fake_clock(SCNPSnapshotJob *job)
{
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    scn_snapshot_worker_run(job, sem, mock_clock_ns);
    dispatch_semaphore_wait(sem,
                            dispatch_time(DISPATCH_TIME_NOW, (int64_t)1 * NSEC_PER_SEC));
}

static int run_hanging_call(int *out_px, NSImage *__strong *out_snap, double *out_elapsed,
                            int *out_in_flight)
{
    SCNOSMockRenderer *mock = [[SCNOSMockRenderer alloc] init];
    mock.behavior = 2;
    NSObject *scene = [[NSObject alloc] init];
    return call_bounded(mock, scene, 200u, out_px, out_snap, out_elapsed, out_in_flight);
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

        /* Bounded semaphore wait and absolute deadline boundaries. */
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
        const uint64_t abs_now = scn_now_ns();
        CHK(abs_now > 0u &&
            scn_deadline_ns_after_ms(abs_now, 2000u) == abs_now + 2000000000ull,
            "absolute monotonic deadline is now + timeout_ms");
        dispatch_semaphore_t sem_future = dispatch_semaphore_create(0);
        dispatch_semaphore_signal(sem_future);
        CHK(scn_wait_semaphore_until(sem_future,
                                     scn_deadline_ns_after_ms(scn_now_ns(), 1000u)) == 1,
            "signaled semaphore succeeds before the absolute deadline");
        dispatch_semaphore_t sem_past = dispatch_semaphore_create(0);
        dispatch_semaphore_signal(sem_past);
        const uint64_t past_deadline = scn_now_ns() >= 1000u ? scn_now_ns() - 1000u : 0u;
        CHK(scn_wait_semaphore_until(sem_past, past_deadline) == 0,
            "deadline wins even if semaphore is already signaled");
        CHK(scn_wait_semaphore_until(NULL, scn_deadline_ns_after_ms(scn_now_ns(), 1000u)) == 0,
            "absolute deadline wait rejects NULL semaphore");

        /* Deterministic deadline stage-admission boundaries (no wall-clock reliance). */
        SCNOSMockRenderer *dmock = [[SCNOSMockRenderer alloc] init];
        NSObject *dscene = [[NSObject alloc] init];
        SCNPSnapshotJob *djob = make_job(dmock, dscene, 1000ull);
        CHK(scn_snapshot_job_admit(djob, SCNP_STAGE_SNAPSHOT, 999ull) == 1 &&
            djob->in_flight_stage == (int)SCNP_STAGE_SNAPSHOT,
            "stage admitted before absolute deadline is marked in-flight");
        scn_snapshot_job_complete_stage(djob, SCNP_STAGE_SNAPSHOT);
        CHK(djob->in_flight_stage == (int)SCNP_STAGE_NONE,
            "completed stage clears in-flight marker");
        CHK(scn_snapshot_job_admit(djob, SCNP_STAGE_TIFF_READBACK, 1000ull) == 0 &&
            djob->canceled == 1 && djob->denied_stage == (int)SCNP_STAGE_TIFF_READBACK,
            "stage admission at exact absolute deadline fails closed");
        CHK(scn_snapshot_job_admit(djob, SCNP_STAGE_PUBLISH, 1ull) == 0,
            "canceled job refuses later stage admission");

        SCNOSMockRenderer *mock = [[SCNOSMockRenderer alloc] init];
        NSObject *scene = [[NSObject alloc] init];

        /* Invalid timeout fails closed before any worker submission. */
        reset_mock_counters();
        int px = 7;
        NSImage *snap = nil;
        double elapsed = -1.0;
        int in_flight = 7;
        int rc = call_bounded(mock, scene, 0u, &px, &snap, &elapsed, &in_flight);
        CHK(rc == SCNP_SNAPSHOT_TIMEOUT && px == 0 && snap == nil && elapsed == 0.0 &&
            in_flight == (int)SCNP_STAGE_NONE && atomic_load(&g_mock_calls) == 0,
            "zero timeout fails closed without submitting a snapshot");
        px = 7;
        snap = nil;
        elapsed = -1.0;
        in_flight = 7;
        rc = call_bounded(mock, scene, SCNP_MAX_WAIT_TIMEOUT_MS + 1u, &px, &snap, &elapsed,
                          &in_flight);
        CHK(rc == SCNP_SNAPSHOT_TIMEOUT && px == 0 && snap == nil &&
            in_flight == (int)SCNP_STAGE_NONE && atomic_load(&g_mock_calls) == 0,
            "oversized timeout fails closed without submitting a snapshot");

        /* Normal success path through the production on-queue core. */
        mock.behavior = 0;
        reset_mock_counters();
        px = 0;
        snap = nil;
        elapsed = -1.0;
        in_flight = 7;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed, &in_flight);
        CHK(rc == SCNP_SNAPSHOT_OK && px == 1 && snap != nil && elapsed >= 0.0 &&
            in_flight == (int)SCNP_STAGE_NONE && atomic_load(&g_mock_calls) == 1 &&
            atomic_load(&g_mock_set_scene) == 1 && atomic_load(&g_mock_tiff_calls) == 1,
            "completed snapshot returns non-empty image through bounded wait");
        snap = nil;

        /* Nil image and empty TIFF representation fail closed as non-timeout failures. */
        mock.behavior = 1;
        reset_mock_counters();
        px = 9;
        snap = nil;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed, &in_flight);
        CHK(rc == SCNP_SNAPSHOT_FAIL && px == 0 && snap == nil &&
            atomic_load(&g_mock_calls) == 1 && atomic_load(&g_mock_tiff_calls) == 0,
            "nil snapshot image fails without exposing pixels or TIFF readback");
        mock.behavior = 4;
        reset_mock_counters();
        px = 9;
        snap = nil;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed, &in_flight);
        CHK(rc == SCNP_SNAPSHOT_FAIL && px == 0 && snap == nil &&
            atomic_load(&g_mock_calls) == 1 && atomic_load(&g_mock_tiff_calls) == 1,
            "empty TIFF representation fails without exposing pixels");

        /* A mock SceneKit exception is contained on the worker and reported as failure. */
        mock.behavior = 3;
        reset_mock_counters();
        px = 9;
        snap = nil;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed, &in_flight);
        CHK(rc == SCNP_SNAPSHOT_FAIL && px == 0 && snap == nil &&
            atomic_load(&g_mock_calls) == 1 && atomic_load(&g_mock_tiff_calls) == 0,
            "worker exception is contained and reported as snapshot failure");

        /* Deterministic gated worker tests sharing production stage/clock logic. */
        {
            /* Delayed start with expired fake deadline: admission before scene assignment denies
             * all stages, so zero scene assignment, zero snapshot and zero TIFF readback. */
            SCNOSMockRenderer *wmock = [[SCNOSMockRenderer alloc] init];
            NSObject *wscene = [[NSObject alloc] init];
            wmock.behavior = 0;
            reset_mock_counters();
            atomic_store(&g_fake_now_ns, 1000ull);
            SCNPSnapshotJob *wjob = make_job(wmock, wscene, 1000ull);
            run_worker_with_fake_clock(wjob);
            int wpx = 9;
            NSImage *wsnap = nil;
            const int wrc = scn_snapshot_job_take_result(wjob, &wpx, &wsnap);
            CHK(atomic_load(&g_mock_set_scene) == 0 && atomic_load(&g_mock_calls) == 0 &&
                atomic_load(&g_mock_tiff_calls) == 0,
                "delayed worker past deadline does zero scene assignment, snapshot and TIFF");
            CHK(wjob->canceled == 1 && wjob->denied_stage == (int)SCNP_STAGE_SCENE_ASSIGN &&
                wjob->admitted_mask == 0u && wjob->published == 0 &&
                wjob->in_flight_stage == (int)SCNP_STAGE_NONE && wjob->callback_runs == 1,
                "delayed worker records scene-assign denial and publishes nothing");
            CHK(wrc == SCNP_SNAPSHOT_TIMEOUT && wpx == 0 && wsnap == nil,
                "delayed worker result is timeout with no exposed output");

            /* Late snapshot return crossing the deadline: scene assignment and snapshot are
             * admitted, the mock snapshot advances the fake clock to the deadline, and the TIFF
             * admission check rejects readback (zero TIFF) and publication. */
            SCNOSMockRenderer *lmock = [[SCNOSMockRenderer alloc] init];
            NSObject *lscene = [[NSObject alloc] init];
            lmock.behavior = 0;
            lmock.advance_clock_on_snapshot_ns = 1000ull;
            reset_mock_counters();
            atomic_store(&g_fake_now_ns, 100ull);
            SCNPSnapshotJob *ljob = make_job(lmock, lscene, 1000ull);
            run_worker_with_fake_clock(ljob);
            int lpx = 9;
            NSImage *lsnap = nil;
            const int lrc = scn_snapshot_job_take_result(ljob, &lpx, &lsnap);
            CHK(atomic_load(&g_mock_set_scene) == 1 && atomic_load(&g_mock_calls) == 1 &&
                atomic_load(&g_mock_tiff_calls) == 0,
                "late snapshot return performs zero TIFF readback after deadline");
            CHK(ljob->canceled == 1 && ljob->denied_stage == (int)SCNP_STAGE_TIFF_READBACK &&
                stage_admitted(ljob, SCNP_STAGE_SCENE_ASSIGN) &&
                stage_admitted(ljob, SCNP_STAGE_SNAPSHOT) &&
                !stage_admitted(ljob, SCNP_STAGE_TIFF_READBACK) &&
                !stage_admitted(ljob, SCNP_STAGE_PUBLISH) &&
                ljob->published == 0 && ljob->image == nil &&
                ljob->in_flight_stage == (int)SCNP_STAGE_NONE && ljob->callback_runs == 1,
                "late snapshot result is dropped before TIFF/publish stages");
            CHK(lrc == SCNP_SNAPSHOT_TIMEOUT && lpx == 0 && lsnap == nil,
                "late snapshot result is timeout with no exposed output");

            /* Normal success with a deterministic fake clock through every production stage. */
            SCNOSMockRenderer *smock = [[SCNOSMockRenderer alloc] init];
            NSObject *sscene = [[NSObject alloc] init];
            smock.behavior = 0;
            reset_mock_counters();
            atomic_store(&g_fake_now_ns, 100ull);
            SCNPSnapshotJob *sjob = make_job(smock, sscene, 1000ull);
            run_worker_with_fake_clock(sjob);
            px = 0;
            snap = nil;
            rc = scn_snapshot_job_take_result(sjob, &px, &snap);
            CHK(atomic_load(&g_mock_set_scene) == 1 && atomic_load(&g_mock_calls) == 1 &&
                atomic_load(&g_mock_tiff_calls) == 1,
                "normal gated mock runs scene assignment, snapshot and TIFF once");
            CHK(sjob->canceled == 0 && sjob->published == 1 && sjob->ok == 1 &&
                sjob->pixels_non_empty == 1 && sjob->denied_stage == (int)SCNP_STAGE_NONE &&
                stage_admitted(sjob, SCNP_STAGE_SCENE_ASSIGN) &&
                stage_admitted(sjob, SCNP_STAGE_SNAPSHOT) &&
                stage_admitted(sjob, SCNP_STAGE_TIFF_READBACK) &&
                stage_admitted(sjob, SCNP_STAGE_PUBLISH) &&
                sjob->in_flight_stage == (int)SCNP_STAGE_NONE && sjob->callback_runs == 1,
                "normal gated mock admits all stages and publishes success");
            CHK(rc == SCNP_SNAPSHOT_OK && px == 1 && snap != nil,
                "normal gated mock result is OK with image");
            snap = nil;
        }

        /* Gated delayed worker start through the production on-queue core: the serial queue is
         * suspended before enqueue, so the timeout fires while the worker is still queued; when
         * resumed, the worker must admit nothing (zero scene assignment, snapshot and TIFF). */
        {
            dispatch_queue_t gate_q =
                dispatch_queue_create("org.nullarc.item305.gate", DISPATCH_QUEUE_SERIAL);
            dispatch_semaphore_t gate_done = dispatch_semaphore_create(0);
            mock.behavior = 0;
            reset_mock_counters();
            dispatch_suspend(gate_q);
            int gpx = 7;
            NSImage *gsnap = nil;
            double gelapsed = -1.0;
            int gin_flight = 7;
            const int grc = call_bounded_on_queue(mock, scene, 20u, gate_q, &gpx, &gsnap,
                                                  &gelapsed, &gin_flight);
            CHK(grc == SCNP_SNAPSHOT_TIMEOUT && gin_flight == (int)SCNP_STAGE_NONE &&
                strcmp(scn_snapshot_cancel_scope_name(gin_flight), "none_in_flight") == 0,
                "queued delayed worker timeout reports none_in_flight scope");
            dispatch_async(gate_q, ^{
                dispatch_semaphore_signal(gate_done);
            });
            dispatch_resume(gate_q);
            const int gate_rc = dispatch_semaphore_wait(
                gate_done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)2 * NSEC_PER_SEC));
            CHK(gate_rc == 0 && atomic_load(&g_mock_set_scene) == 0 &&
                atomic_load(&g_mock_calls) == 0 && atomic_load(&g_mock_tiff_calls) == 0 &&
                gpx == 0 && gsnap == nil,
                "delayed queued worker does zero scene/snapshot/TIFF after timeout");
        }

        /* Hung in-flight snapshot + late callback lifetime: timeout reports the already in-flight
         * uncancellable snapshot call, caller outputs stay empty, the job keeps renderer/scene
         * alive after the caller scope ends, and the late snapshot result causes zero TIFF/publish
         * before retained objects are released. */
        mock.behavior = 1;
        reset_mock_counters();
        g_mock_entered = dispatch_semaphore_create(0);
        g_mock_release = dispatch_semaphore_create(0);
        g_mock_exited = dispatch_semaphore_create(0);
        int hpx = 123;
        NSImage *hsnap = nil;
        double hel = -1.0;
        int hin_flight = 7;
        const double ht0 = scn_now_ms();
        const int hrc = run_hanging_call(&hpx, &hsnap, &hel, &hin_flight);
        const double hwall = scn_now_ms() - ht0;
        CHK(hrc == SCNP_SNAPSHOT_TIMEOUT, "hanging snapshot times out fail-closed");
        CHK(hpx == 0 && hsnap == nil, "timeout exposes no pixels or snapshot image");
        CHK(hwall >= 0.0 && hwall < 500.0, "timeout returns within bounded wall time");
        CHK(hel >= 0.0 && hel < 500.0, "timeout reports bounded elapsed time");
        CHK(hin_flight == (int)SCNP_STAGE_SNAPSHOT &&
            strcmp(scn_snapshot_stage_name(hin_flight), "snapshot") == 0 &&
            strcmp(scn_snapshot_cancel_scope_name(hin_flight), "in_flight_uncancellable") == 0,
            "timeout distinguishes the already in-flight uncancellable snapshot call");
        const int entered_rc = g_mock_entered ? dispatch_semaphore_wait(
            g_mock_entered, dispatch_time(DISPATCH_TIME_NOW, (int64_t)2 * NSEC_PER_SEC)) : -1;
        CHK(entered_rc == 0 && atomic_load(&g_mock_calls) == 1,
            "hang worker reached mock snapshot once before timeout");
        CHK(atomic_load(&g_mock_dealloc) == 0,
            "job retains renderer after caller scope exit while worker is hung");
        dispatch_semaphore_signal(g_mock_release);
        const int exited_rc = g_mock_exited ? dispatch_semaphore_wait(
            g_mock_exited, dispatch_time(DISPATCH_TIME_NOW, (int64_t)2 * NSEC_PER_SEC)) : -1;
        CHK(exited_rc == 0, "late mock snapshot returns after timeout");
        CHK(mock_dealloc_reached_one() == 1, "late callback releases retained job objects");
        usleep(50000);
        CHK(hpx == 0 && hsnap == nil && atomic_load(&g_mock_tiff_calls) == 0,
            "late in-flight snapshot result performs zero TIFF readback or output publication");
        g_mock_entered = NULL;
        g_mock_release = NULL;
        g_mock_exited = NULL;

        /* A fresh snapshot still works after a timed-out one. */
        mock.behavior = 0;
        reset_mock_counters();
        px = 0;
        snap = nil;
        rc = call_bounded(mock, scene, 1000u, &px, &snap, &elapsed, &in_flight);
        CHK(rc == SCNP_SNAPSHOT_OK && px == 1 && snap != nil &&
            atomic_load(&g_mock_calls) == 1 && atomic_load(&g_mock_tiff_calls) == 1,
            "successful bounded snapshot works after timeout");
        snap = nil;

        CHK(g_gpu_calls == 0u, "mock test performs no GPU/Metal device call");
        CHK(SCNP_DIM == 128u, "probe dimension unchanged");
    }
    printf("item305_scenekit_wait_mock: %s checks=%d failed=%d mode=cpu-only gpu_calls=%u\n",
           g_fails ? "FAIL" : "PASS", g_checks, g_fails, g_gpu_calls);
    return g_fails == 0 ? 0 : 1;
}
