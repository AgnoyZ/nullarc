// Host drills for the pure HOME-evidence and head-0 copy-accounting seams used
// by src/phxaccel/accel/phxfb.cpp and nvrm-accel.cpp.  No IOKit, MMIO or live
// state: every observation is the exact struct the kernel classifies.

#include "../src/phxaccel/accel/phx_dcn_home.h"
#include "../src/phxaccel/accel/phx_iop_copy.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace phx::dcnzc;

static HomeReadback steadyReadback() {
    HomeReadback r{};
    r.flip = 0;
    r.vmid = 0;
    r.programmed = 0x12345000ull;
    r.earliest = 0x12345000ull;
    r.surfaceConfig = kDcnFormatArgb8888;
    r.expectedAddress = 0x12345000ull;
    r.expectedFormat = kDcnFormatArgb8888;
    return r;
}

static HomeInputs armedInputs(const HomeReadback &r) {
    HomeInputs in{};
    in.epoch = 1;
    in.reason = kHomeReasonDisable;
    in.armedOnEntry = true;
    in.teardownRequested = true;
    in.gateOff = true;
    in.readback = r;
    in.contextsCleared = true;
    in.apertureRestored = true;
    return in;
}

static void testUnarmedSemantics() {
    HomeInputs in{};
    in.epoch = 4;
    in.reason = kHomeReasonDisable;
    in.armedOnEntry = false;
    in.teardownRequested = true;
    in.gateOff = true;
    in.readback = HomeReadback{};   // no expected HOME address exists while unarmed
    HomeSnapshot s = evaluateHome(in);
    assert(s.outcome == kHomeUnarmed);
    assert(s.terminal == 1);        // shared-only rollback: direct scan never started
    assert(s.homeObserved == 0);
    assert(s.provenLatch == 0);
    assert(!(s.flags & kHomeFlagAddressMatched));

    in.gateOff = false;
    s = evaluateHome(in);
    assert(s.outcome == kHomeUnarmed);
    assert(s.terminal == 0);        // gate still on: a frame could arm again
}

static void testInvalidAndTimeoutAreNotSuccess() {
    HomeInputs in = armedInputs(steadyReadback());
    in.readback.flip = UINT32_MAX;
    HomeSnapshot s = evaluateHome(in);
    assert(s.outcome == kHomeInvalid);
    assert(s.homeObserved == 0);
    assert(s.provenLatch == 0);
    assert(s.terminal == 0);
    assert(s.vmid == UINT32_MAX);

    in = armedInputs(steadyReadback());
    in.readback.programmed = 0x12346000ull;   // a different slot is still on the pipe
    s = evaluateHome(in);
    assert(s.outcome == kHomeTimeout);
    assert(!(s.flags & kHomeFlagAddressMatched));
    assert(s.homeObserved == 0);
    assert(s.terminal == 0);

    in = armedInputs(steadyReadback());
    in.readback.flip = kFlipPending;
    s = evaluateHome(in);
    assert(s.outcome == kHomeTimeout);
    assert(!(s.flags & kHomeFlagPendingClear));

    in = armedInputs(steadyReadback());
    in.readback.flip = kFlipUpdateLocked;
    s = evaluateHome(in);
    assert(s.outcome == kHomeTimeout);
    assert(!(s.flags & kHomeFlagUpdateUnlocked));

    in = armedInputs(steadyReadback());
    in.readback.earliest = 0x12346000ull;
    s = evaluateHome(in);
    assert(s.outcome == kHomeTimeout);
    assert(!(s.flags & kHomeFlagEarliestMatched));

    in = armedInputs(steadyReadback());
    in.readback.vmid = 3;                       // a nonzero VMID is not HOME
    s = evaluateHome(in);
    assert(s.outcome == kHomeTimeout);
    assert(!(s.flags & kHomeFlagVmidZero));
    assert(s.vmid == 3);

    in = armedInputs(steadyReadback());
    in.readback.surfaceConfig = kDcnFormatArgb2101010;
    s = evaluateHome(in);
    assert(s.outcome == kHomeTimeout);
    assert(!(s.flags & kHomeFlagFormatMatched));

    in = armedInputs(steadyReadback());
    in.readback.earliest = UINT64_MAX;          // MMIO readback went away
    s = evaluateHome(in);
    assert(s.outcome == kHomeInvalid);
}

static void testSteadyOutcomesAndFlags() {
    HomeInputs in = armedInputs(steadyReadback());
    in.teardownRequested = false;
    in.flipIssued = false;
    HomeSnapshot s = evaluateHome(in);
    assert(s.outcome == kHomeAlreadyHome);
    assert(s.homeObserved == 1);
    assert(s.provenLatch == 1);
    assert(s.terminal == 0);
    assert(s.flags & kHomeFlagArmedOnEntry);
    assert(s.flags & kHomeFlagExpectedAddress);
    assert(s.flags & kHomeFlagAddressMatched);
    assert(s.flags & kHomeFlagEarliestMatched);
    assert(s.flags & kHomeFlagPendingClear);
    assert(s.flags & kHomeFlagUpdateUnlocked);
    assert(s.flags & kHomeFlagVmidZero);
    assert(s.flags & kHomeFlagFormatMatched);
    assert(s.flags & kHomeFlagHomeObserved);

    in.flipIssued = true;
    s = evaluateHome(in);
    assert(s.outcome == kHomeLatched);
    assert(s.homeObserved == 1);
    assert(s.terminal == 0);
    assert(s.flags & kHomeFlagFlipIssued);

    // A proven latch with unfinished context/aperture teardown is explicitly
    // not terminal: the operator must not read it as copy-present safety.
    in = armedInputs(steadyReadback());
    in.contextsCleared = false;
    s = evaluateHome(in);
    assert(s.outcome == kHomeTeardownIncomplete);
    assert(s.homeObserved == 1);
    assert(s.provenLatch == 1);
    assert(s.terminal == 0);
    assert(!(s.flags & kHomeFlagContextsCleared));
    assert(s.flags & kHomeFlagApertureRestored);

    in = armedInputs(steadyReadback());
    in.apertureRestored = false;
    s = evaluateHome(in);
    assert(s.outcome == kHomeTeardownIncomplete);
    assert(s.terminal == 0);

    // Teardown completed while the gate is still on (e.g. display sleep) is a
    // proof of HOME, not a disable success.
    in = armedInputs(steadyReadback());
    in.gateOff = false;
    s = evaluateHome(in);
    assert(s.outcome == kHomeTeardownComplete);
    assert(s.homeObserved == 1);
    assert(s.terminal == 0);

    in = armedInputs(steadyReadback());
    s = evaluateHome(in);
    assert(s.outcome == kHomeDisableComplete);
    assert(s.homeObserved == 1);
    assert(s.provenLatch == 1);
    assert(s.terminal == 1);
    assert(s.flags & kHomeFlagGateOff);
    assert(s.flags & kHomeFlagContextsCleared);
    assert(s.flags & kHomeFlagApertureRestored);
    assert(s.flags & kHomeFlagTeardownRequested);
}

static void testEpochRejectsPriorEvidence() {
    HomeAttemptTracker tracker;
    HomeSnapshot s = tracker.begin(kHomeReasonSleep);
    assert(s.epoch == 1 && s.outcome == kHomeNone);

    HomeInputs sleepIn = armedInputs(steadyReadback());
    sleepIn.epoch = 1;
    sleepIn.reason = kHomeReasonSleep;
    sleepIn.teardownRequested = false;
    sleepIn.flipIssued = true;
    assert(tracker.publish(sleepIn));
    assert(tracker.snapshot().outcome == kHomeLatched);
    assert(tracker.snapshot().terminal == 0);

    // A new disable attempt starts a new epoch.  The prior sleep HOME must not
    // answer it, and a second publish for the same attempt is refused.
    s = tracker.begin(kHomeReasonDisable);
    assert(s.epoch == 2 && s.outcome == kHomeNone);
    assert(!tracker.publish(sleepIn));            // stale epoch
    assert(tracker.snapshot().outcome == kHomeNone);
    assert(tracker.snapshot().terminal == 0);

    HomeInputs bad = armedInputs(steadyReadback());
    bad.epoch = 2;
    bad.readback.flip = UINT32_MAX;
    assert(tracker.publish(bad));
    assert(tracker.snapshot().outcome == kHomeInvalid);
    assert(tracker.snapshot().terminal == 0);
    assert(!tracker.publish(bad));                // one observation per attempt

    // Repeated request: a third epoch with a fresh steady observation can
    // succeed, and its epoch is larger than both earlier attempts.
    s = tracker.begin(kHomeReasonDisable);
    assert(s.epoch == 3);
    HomeInputs good = armedInputs(steadyReadback());
    good.epoch = 3;
    assert(tracker.publish(good));
    assert(tracker.snapshot().outcome == kHomeDisableComplete);
    assert(tracker.snapshot().terminal == 1);
}

static void testCopyAccountingBranch() {
    int64_t frames = 0, usSum = 0;
    const auto add = [](int64_t *p, int64_t v) { *p += v; };

    phx::iopcopy::noteCompletedCopy(1, 250, &frames, &usSum, add);
    assert(frames == 0 && usSum == 0);            // another head never counts
    phx::iopcopy::noteCompletedCopy(0, 250, &frames, &usSum, add);
    assert(frames == 1 && usSum == 250);
    phx::iopcopy::noteCompletedCopy(0, 0, &frames, &usSum, add);
    assert(frames == 2 && usSum == 250);          // a completed zero-microsecond copy still counts
    phx::iopcopy::noteCompletedCopy(0, -1, &frames, &usSum, add);
    assert(frames == 2 && usSum == 250);          // invalid timing never counts
}

int main() {
    testUnarmedSemantics();
    testInvalidAndTimeoutAreNotSuccess();
    testSteadyOutcomesAndFlags();
    testEpochRejectsPriorEvidence();
    testCopyAccountingBranch();
    std::printf("phx_dcn_home: unarmed/invalid/timeout/success/repeat/epoch and head-0 copy branch PASS\n");
    return 0;
}
