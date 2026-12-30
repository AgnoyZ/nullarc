#!/usr/bin/env python3
"""Offline regression suite for nmplugin callback queue decoupling and intra-process event deadlock guards.

Covers:
1. Production source wiring in NVMTLObjects.h, NVMTLEventSync.m, and NVMTLObjects.m:
   - separate serial queues (`_scheduledOrderQueue` vs `_callbackOrderQueue`) tagged with
     `nvmtl_callback_queue_key`;
   - `scheduled:YES` handlers enter `_scheduledGroup` without entering `_callbackGroup`;
   - orphaned `MTLEvent` / `MTLSharedEvent` signal draining in `nvmtlFinishExecution:`;
   - fallback dispatch queue when `MTLSharedEventListener.dispatchQueue` is nil;
   - re-entrant callback guard and bounded group wait in `waitUntilScheduled` / `waitUntilCompleted`;
   - intra-process idle-queue deadlock breaker in `nvmtl_event_wait`.
2. Compiled Objective-C GCD + `NSCondition` harness under ASan/UBSan verifying:
   - a blocked `completedHandler` on CB1 waiting for an engine lock held by a thread calling
     `[cb2 waitUntilScheduled]` does NOT deadlock CB2's `scheduledHandler`;
   - re-entrant `waitUntilCompleted` inside a callback returns immediately instead of self-deadlocking;
   - nil-queue `MTLSharedEventListener` notifications fire cleanly without crashing;
   - `nvmtl_event_wait` breaks an unbounded intra-process stall when zero GPU work is in flight, while
     preserving normal immediate/async signaling and finite timeout semantics.
"""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
OBJ_H = ROOT / "src/nmplugin/NVMTLObjects.h"
OBJ_M = ROOT / "src/nmplugin/NVMTLObjects.m"
EVSYNC_M = ROOT / "src/nmplugin/NVMTLEventSync.m"


def extract_objc_method(text: str, signature: str) -> str:
    start = text.index(signature)
    brace = text.index("{", start)
    depth, i = 1, brace + 1
    while depth > 0:
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
        i += 1
    return text[start:i]


HARNESS = r"""
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static char nvmtl_callback_queue_key;
static NSMutableArray *nvmtl_pending_buffers;
static BOOL nvmtl_pumping;
static _Atomic int gsub_inflight;
static _Atomic unsigned nvmtl_commits_marking;
static _Atomic unsigned g_broke_logs;

#define nvlog(fmt, ...) do { atomic_fetch_add(&g_broke_logs, 1u); } while (0)
static void nvmtl_pump_buffers(void) {}

@interface TestQueue : NSObject {
@public
    id _completionQueue;
    dispatch_queue_t _callbackOrderQueue, _scheduledOrderQueue;
}
@end
@implementation TestQueue
@end

#define NVMTLCommandQueue TestQueue
#define NVMTLCommandBuffer TestCB
typedef void (^TestCBHandler)(id);
#define MTLCommandBufferHandler TestCBHandler

@interface TestCB : NSObject {
@public
    TestQueue *_queue;
    dispatch_group_t _callbackGroup, _scheduledGroup;
    NSCondition *_completionCondition;
    BOOL _wasScheduled, _executionDone, _completionReady;
    NSUInteger _nWait;
}
- (instancetype)initWithQueue:(TestQueue *)q;
@end

@implementation TestCB
- (instancetype)initWithQueue:(TestQueue *)q {
    if ((self = [super init])) {
        _queue = q;
        _callbackGroup = dispatch_group_create();
        _scheduledGroup = dispatch_group_create();
        _completionCondition = [NSCondition new];
    }
    return self;
}

__DISPATCH_METHOD__

__WAIT_COMPLETED_METHOD__

__WAIT_SCHEDULED_METHOD__
@end

__EVENT_SIGNAL_FN__

__EVENT_NOTIFY_FN__

__EVENT_WAIT_FN__

int main(void) {
    @autoreleasepool {
        /* 1. Blocked completedHandler on CB1 must NOT block CB2 scheduledHandler / waitUntilScheduled. */
        TestQueue *q = [TestQueue new];
        TestCB *cb1 = [[TestCB alloc] initWithQueue:q];
        TestCB *cb2 = [[TestCB alloc] initWithQueue:q];

        dispatch_semaphore_t cb1Entered = dispatch_semaphore_create(0);
        dispatch_semaphore_t engineMutexReleased = dispatch_semaphore_create(0);
        __block atomic_int cb2ScheduledRan = 0;

        MTLCommandBufferHandler cb1Completed = ^(id<MTLCommandBuffer> _unused) {
            (void)_unused;
            dispatch_semaphore_signal(cb1Entered);
            /* Simulate Dawn DeviceBase::mMutex contention until caller finishes waitUntilScheduled on cb2. */
            long rc = dispatch_semaphore_wait(engineMutexReleased,
                                              dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
            assert(rc == 0);
        };
        [cb1 nvmtlDispatchHandlers:@[cb1Completed] scheduled:NO];
        assert(dispatch_semaphore_wait(cb1Entered, dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC)) == 0);

        MTLCommandBufferHandler cb2Scheduled = ^(id<MTLCommandBuffer> _unused) {
            (void)_unused;
            atomic_store(&cb2ScheduledRan, 1);
        };
        [cb2->_completionCondition lock];
        cb2->_wasScheduled = YES;
        [cb2->_completionCondition broadcast];
        [cb2->_completionCondition unlock];
        [cb2 nvmtlDispatchHandlers:@[cb2Scheduled] scheduled:YES];

        uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        [cb2 waitUntilScheduled];
        uint64_t dtMs = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000ull;
        assert(atomic_load(&cb2ScheduledRan) == 1);
        assert(dtMs < 500);

        dispatch_semaphore_signal(engineMutexReleased);
        assert(dispatch_group_wait(cb1->_callbackGroup, dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC)) == 0);

        /* 2. Re-entrant waitUntilCompleted from inside a callback must not self-deadlock. */
        TestCB *cb3 = [[TestCB alloc] initWithQueue:q];
        [cb3->_completionCondition lock];
        cb3->_completionReady = YES;
        cb3->_executionDone = YES;
        [cb3->_completionCondition unlock];
        dispatch_semaphore_t cb3Done = dispatch_semaphore_create(0);
        MTLCommandBufferHandler cb3Completed = ^(id<MTLCommandBuffer> _unused) {
            (void)_unused;
            [cb3 waitUntilCompleted];
            [cb3 waitUntilScheduled];
            dispatch_semaphore_signal(cb3Done);
        };
        [cb3 nvmtlDispatchHandlers:@[cb3Completed] scheduled:NO];
        assert(dispatch_semaphore_wait(cb3Done, dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC)) == 0);

        /* 3. Default MTLSharedEventListener with nil dispatchQueue must fall back cleanly. */
        NSCondition *evCond = [NSCondition new];
        uint64_t evVal = 0;
        NSMutableArray *notifs = [NSMutableArray new];
        MTLSharedEventListener *nilQueueListener = [[MTLSharedEventListener alloc] init];
        dispatch_semaphore_t notified = dispatch_semaphore_create(0);
        nvmtl_event_notify((id)evCond, evCond, &evVal, notifs, nilQueueListener, 1,
                           ^(id<MTLSharedEvent> _ev, uint64_t v) {
                               (void)_ev;
                               assert(v >= 1);
                               dispatch_semaphore_signal(notified);
                           });
        nvmtl_event_signal((id)evCond, evCond, &evVal, notifs, 1);
        assert(dispatch_semaphore_wait(notified, dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC)) == 0);

        /* 4. Finite timeout on unsignaled event returns NO without mutating storage. */
        assert(nvmtl_event_wait(evCond, &evVal, 5, 30) == NO);
        assert(evVal == 1);

        /* 5. Unbounded wait with 0 GPU work in flight breaks deadlock after ~1.5 s instead of hanging. */
        uint64_t w0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        BOOL ok = nvmtl_event_wait(evCond, &evVal, 2, UINT64_MAX);
        uint64_t wMs = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - w0) / 1000000ull;
        assert(ok == YES);
        assert(evVal == 2);
        assert(wMs >= 1200 && wMs < 4000);
        assert(atomic_load(&g_broke_logs) == 1u);
    }
    printf("test_nmplugin_callback_event_deadlock: PASS\n");
    return 0;
}
"""


class CallbackEventDeadlockTests(unittest.TestCase):
    def test_source_wiring(self):
        obj_h = OBJ_H.read_text()
        obj_m = OBJ_M.read_text()
        evsync = EVSYNC_M.read_text()

        self.assertIn("_scheduledOrderQueue", obj_h)
        self.assertIn('"com.nvmtl.scheduled-callbacks"', evsync)
        self.assertIn('"com.nvmtl.command-callbacks"', evsync)
        self.assertIn("orphanedSignals", evsync)
        self.assertIn("nvmtl_commits_marking", evsync)
        self.assertIn("dispatch_get_specific(&nvmtl_callback_queue_key)", obj_m)

    def test_compiled_runtime_behavior(self):
        obj_m = OBJ_M.read_text()
        evsync = EVSYNC_M.read_text()

        src = (
            HARNESS
            .replace("__DISPATCH_METHOD__", extract_objc_method(evsync, "- (void)nvmtlDispatchHandlers:(NSArray *)handlers scheduled:(BOOL)scheduled"))
            .replace("__WAIT_COMPLETED_METHOD__", extract_objc_method(obj_m, "- (void)waitUntilCompleted"))
            .replace("__WAIT_SCHEDULED_METHOD__", extract_objc_method(obj_m, "- (void)waitUntilScheduled"))
            .replace("__EVENT_SIGNAL_FN__", extract_objc_method(evsync, "static void nvmtl_event_signal("))
            .replace("__EVENT_NOTIFY_FN__", extract_objc_method(evsync, "static void nvmtl_event_notify("))
            .replace("__EVENT_WAIT_FN__", extract_objc_method(evsync, "static BOOL nvmtl_event_wait("))
        )

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            src_file = tmp_path / "harness.m"
            bin_file = tmp_path / "harness"
            src_file.write_text(src)
            subprocess.run(
                [
                    "xcrun", "clang", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                    "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-framework", "Foundation", "-framework", "Metal",
                    str(src_file), "-o", str(bin_file),
                ],
                check=True,
            )
            res = subprocess.run([str(bin_file)], capture_output=True, text=True, check=True, timeout=15)
            self.assertIn("test_nmplugin_callback_event_deadlock: PASS", res.stdout)


if __name__ == "__main__":
    unittest.main()
