// Host drills for the pure HOME-evidence, explicit-disable-ordering and
// head-0 copy-accounting seams used by src/phxaccel/accel/phxfb.cpp and
// nvrm-accel.cpp.  No IOKit, MMIO or live state: every observation is the
// exact struct the kernel classifies.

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

static HomeInputs explicitArmed(int64_t epoch) {
    HomeInputs in = armedInputs(steadyReadback());
    in.epoch = epoch;
    in.reason = kHomeReasonDisable;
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
    assert(s.terminal == 0);        // shared-only: never a latch/copy-present claim
    assert(s.homeObserved == 0);
    assert(s.provenLatch == 0);
    assert(s.flags & kHomeFlagNeverArmed);
    assert(s.flags & kHomeFlagReadbackValid);
    assert(!(s.flags & kHomeFlagAddressMatched));

    in.gateOff = false;
    s = evaluateHome(in);
    assert(s.outcome == kHomeUnarmed);
    assert(s.terminal == 0);

    // An unarmed readback that is unusable is a reset/MMIO failure, not the
    // shared-only case.
    in.gateOff = true;
    in.readback.flip = UINT32_MAX;
    s = evaluateHome(in);
    assert(s.outcome == kHomeInvalid);
    assert(s.terminal == 0);
    assert(!(s.flags & kHomeFlagReadbackValid));
}

static void testRetainedAlreadyHome() {
    // A repeated explicit disable verifies the retained HOME address with a
    // fresh readback; the earlier teardown in this gate-off generation is
    // credited explicitly, not inferred from a prior presentation.
    HomeInputs in = armedInputs(steadyReadback());
    in.armedOnEntry = false;
    in.teardownRequested = true;
    in.teardownAlreadyComplete = true;
    in.gateOff = true;
    HomeSnapshot s = evaluateHome(in);
    assert(s.outcome == kHomeAlreadyHome);
    assert(s.homeObserved == 1);
    assert(s.provenLatch == 1);
    assert(s.terminal == 1);
    assert(s.teardown == 3);
    assert(s.flags & kHomeFlagNeverArmed);
    assert(s.flags & kHomeFlagRetainedHome);
    assert(s.flags & kHomeFlagTeardownAlready);
    assert(s.flags & kHomeFlagAddressMatched);

    // Without the teardown credit it is a latch observation, not a terminal
    // copy-present proof.
    in.teardownAlreadyComplete = false;
    s = evaluateHome(in);
    assert(s.outcome == kHomeAlreadyHome);
    assert(s.homeObserved == 1);
    assert(s.terminal == 0);

    // A retained address that did not read back steady is a timeout, and an
    // unusable readback is invalid: neither can look like success.
    in.teardownAlreadyComplete = true;
    in.readback.programmed = 0x12346000ull;
    s = evaluateHome(in);
    assert(s.outcome == kHomeTimeout);
    assert(s.terminal == 0);
    assert(s.homeObserved == 0);

    in.readback.flip = UINT32_MAX;
    s = evaluateHome(in);
    assert(s.outcome == kHomeInvalid);
    assert(s.terminal == 0);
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
    assert(s.flags & kHomeFlagReadbackValid);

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

// The production defect: closing the gate is followed by an ordinary IO
// surface copy whose platform HOME advances the sole tracker.  The explicit
// request proof must survive that unrelated attempt.
static void testDisableSurvivesOrdinaryCopyHome() {
    HomeCoordinator c;
    const int64_t request = c.beginDisableRequest(false);
    HomeInputs disable = explicitArmed(c.beginAttempt(kHomeReasonDisable).epoch);
    assert(c.publish(disable, request));

    HomeRequestSnapshot proof = c.request();
    assert(proof.request == request);
    assert(proof.generation == 1);
    assert(proof.state == kHomeRequestComplete);
    assert(proof.source == kHomeProofDirect);
    assert(proof.snapshot.reason == kHomeReasonDisable);
    assert(proof.snapshot.outcome == kHomeDisableComplete);
    assert(proof.snapshot.homeObserved == 1);
    assert(proof.snapshot.terminal == 1);

    // Next ordinary copy: gate already reads 0, nvAccelIopHome issues
    // PHX_FB_FN_ZEROCOPY_HOME with reason platform.  It is unrelated evidence
    // (explicitRequest == 0) and must not overwrite the disable proof.
    HomeInputs platform{};
    platform.epoch = c.beginAttempt(kHomeReasonPlatform).epoch;
    platform.reason = kHomeReasonPlatform;
    platform.armedOnEntry = false;
    platform.teardownRequested = true;
    platform.gateOff = true;
    platform.readback = HomeReadback{};
    assert(c.publish(platform, 0));

    proof = c.request();
    assert(proof.request == request);
    assert(proof.state == kHomeRequestComplete);
    assert(proof.snapshot.outcome == kHomeDisableComplete);
    assert(proof.snapshot.homeObserved == 1);
    assert(proof.snapshot.terminal == 1);
    assert(c.lastAttempt().reason == kHomeReasonPlatform);
    assert(c.lastAttempt().outcome == kHomeUnarmed);
    assert(c.lastAttempt().terminal == 0);

    // A queued retry carrying this request id after the proof is complete is
    // also ignored, so it cannot replace a terminal observation.
    HomeInputs queued = explicitArmed(c.beginAttempt(kHomeReasonDisable).epoch);
    assert(c.publish(queued, request));
    assert(c.request().state == kHomeRequestComplete);
    assert(c.request().snapshot.outcome == kHomeDisableComplete);
}

// A normal retry can observe the gate off and return HOME before the explicit
// call publishes.  The unrelated observation must leave the request pending;
// the explicit call then reports unarmed (no retained address) rather than
// mistaking the retry for its own success.
static void testOrdinaryHomeRacingTheGate() {
    HomeCoordinator c;
    const int64_t request = c.beginDisableRequest(false);
    HomeInputs ordinary = explicitArmed(c.beginAttempt(kHomeReasonPlatform).epoch);
    ordinary.reason = kHomeReasonPlatform;
    assert(c.publish(ordinary, 0));
    assert(c.request().state == kHomeRequestPending);
    assert(c.request().snapshot.terminal == 0);

    HomeInputs late{};
    late.epoch = c.beginAttempt(kHomeReasonDisable).epoch;
    late.reason = kHomeReasonDisable;
    late.armedOnEntry = false;
    late.teardownRequested = true;
    late.gateOff = true;
    late.readback = HomeReadback{};   // no retained HOME address in this model
    assert(c.publish(late, request));
    assert(c.request().state == kHomeRequestUnarmed);
    assert(c.request().snapshot.terminal == 0);
    assert(c.request().snapshot.homeObserved == 0);
}

// A repeated write of 0 while the gate is already off re-reads the retained
// HOME and is complete for the NEW request id; it never borrows the old
// request's snapshot wholesale.
static void testRepeatedDisable() {
    HomeCoordinator c;
    const int64_t first = c.beginDisableRequest(false);
    assert(c.publish(explicitArmed(c.beginAttempt(kHomeReasonDisable).epoch), first));
    assert(c.request().state == kHomeRequestComplete);

    const int64_t second = c.beginDisableRequest(true);   // gate already off
    assert(second > first);
    HomeInputs again = armedInputs(steadyReadback());
    again.epoch = c.beginAttempt(kHomeReasonDisable).epoch;
    again.armedOnEntry = false;
    again.teardownRequested = true;
    again.teardownAlreadyComplete = true;
    again.gateOff = true;
    assert(c.publish(again, second));
    assert(c.request().request == second);
    assert(c.request().state == kHomeRequestComplete);
    assert(c.request().source == kHomeProofReverified);
    assert(c.request().snapshot.outcome == kHomeAlreadyHome);
    assert(c.request().snapshot.homeObserved == 1);
    assert(c.request().snapshot.terminal == 1);
}

static void testInvalidationAndStaleResults() {
    HomeCoordinator c;
    const int64_t request = c.beginDisableRequest(false);
    assert(c.publish(explicitArmed(c.beginAttempt(kHomeReasonDisable).epoch), request));
    assert(c.request().state == kHomeRequestComplete);

    // Re-enable/reset/power invalidation drops the old terminal value and
    // advances the generation so an old queued call can never complete it.
    const int64_t oldGeneration = c.request().generation;
    c.invalidate();
    assert(c.request().state == kHomeRequestNone);
    assert(c.request().snapshot.terminal == 0);
    assert(c.request().generation > oldGeneration);

    const int64_t next = c.beginDisableRequest(true);
    HomeInputs stale = explicitArmed(0);              // epoch 0 never began
    assert(!c.publish(stale, next));
    assert(c.request().state == kHomeRequestPending);
    assert(c.request().snapshot.terminal == 0);

    HomeInputs unarmed{};
    unarmed.epoch = c.beginAttempt(kHomeReasonDisable).epoch;
    unarmed.reason = kHomeReasonDisable;
    unarmed.armedOnEntry = false;
    unarmed.teardownRequested = true;
    unarmed.gateOff = true;
    unarmed.readback = HomeReadback{};
    assert(c.publish(unarmed, next));
    assert(c.request().state == kHomeRequestUnarmed);
    assert(c.request().snapshot.terminal == 0);
}

static void testFailedRoutineIsNotSuccess() {
    HomeCoordinator c;
    const int64_t request = c.beginDisableRequest(false);
    const int64_t epoch = c.beginAttempt(kHomeReasonDisable).epoch;
    HomeInputs bad = explicitArmed(epoch);
    bad.readback.flip = UINT32_MAX;                   // failed wait sample
    assert(c.publish(bad, request));
    assert(c.request().state == kHomeRequestFailed);
    assert(c.request().snapshot.terminal == 0);
    assert(c.request().snapshot.homeObserved == 0);

    // The same attempt cannot be re-published from a later, luckier read.
    HomeInputs lucky = explicitArmed(epoch);
    assert(!c.publish(lucky, request));
    assert(c.request().state == kHomeRequestFailed);
    assert(c.request().snapshot.terminal == 0);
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
    testRetainedAlreadyHome();
    testInvalidAndTimeoutAreNotSuccess();
    testSteadyOutcomesAndFlags();
    testEpochRejectsPriorEvidence();
    testDisableSurvivesOrdinaryCopyHome();
    testOrdinaryHomeRacingTheGate();
    testRepeatedDisable();
    testInvalidationAndStaleResults();
    testFailedRoutineIsNotSuccess();
    testCopyAccountingBranch();
    std::printf("phx_dcn_home: unarmed/retained/timeout/success/repeat/invalidate/"
                "ordinary-copy/racing/epoch and head-0 copy branch PASS\n");
    return 0;
}
