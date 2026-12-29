#include "../../src/phxbringup/core/boot/phx_selfstart_policy.h"
#include <cassert>
#include <initializer_list>

int main() {
    using namespace phx::boot;
    SelfStartInputs ready{}; ready.barsMapped = ready.geometryValid = ready.powerAwake = ready.firmwareReady = true;
    SelfStartPolicy policy = SelfStartPolicy::fromBootArgs("");
    assert(policy.ready(ready)); assert(policy.begin(ready));
    assert(policy.selectorReplay() == SelectorReplay::Busy); policy.complete(true);
    assert(policy.selectorReplay() == SelectorReplay::Success);
    assert(policy.surfaceShareMayEnable(false));
    assert(!policy.surfaceShareMayEnable(true));
    for (const char *flag : {"-phxoff", "-phxbringupoff", "-phxselfstart_off"})
        assert(!SelfStartPolicy::fromBootArgs(flag).begin(ready));
    SelfStartInputs embedded = ready; embedded.embeddedBootFwAvailable = true;
    assert(policy.autonomousEnabled(embedded, 0, false));
    assert(!policy.autonomousEnabled(ready, 0, false));
    assert(!policy.autonomousEnabled(embedded, 2, false));
    assert(!policy.autonomousEnabled(embedded, 0, true));
    assert(!SelfStartPolicy::fromBootArgs("-phxselfstart_off").autonomousEnabled(embedded, 0, false));
    SelfStartPolicy autonomous = SelfStartPolicy::fromBootArgs("");
    assert(autonomous.beginAutonomous(embedded, 0u, false));
    assert(autonomous.autonomousExternalBusy());
    assert(!autonomous.beginAutonomous(embedded, 0u, false));
    autonomous.completeAutonomous(true);
    assert(!autonomous.autonomousExternalBusy());
    assert(autonomous.selectorReplay() == SelectorReplay::Success);
    assert(!autonomous.beginAutonomous(embedded, 2u, false));
    SelfStartPolicy autonomousFailure = SelfStartPolicy::fromBootArgs("");
    assert(autonomousFailure.beginAutonomous(embedded, 0u, false));
    assert(autonomousFailure.autonomousExternalBusy());
    autonomousFailure.completeAutonomous(false);
    assert(!autonomousFailure.autonomousExternalBusy());
    assert(autonomousFailure.selectorReplay() == SelectorReplay::Failed);
    assert(!autonomousFailure.beginAutonomous(embedded));
    SelfStartPolicy latchedAutonomous = SelfStartPolicy::fromBootArgs("");
    assert(!latchedAutonomous.beginAutonomous(embedded, 0u, true));
    SelfStartPolicy noService = SelfStartPolicy::fromBootArgs("-phxoff");
    assert(noService.suppressed());
    SelfStartPolicy legacy = SelfStartPolicy::fromBootArgs("-phxselfstart_off");
    legacy.recordExternalComplete(true); assert(legacy.selectorReplay() == SelectorReplay::Success);
    assert(legacy.surfaceShareMayEnable(false));
    assert(!legacy.surfaceShareMayEnable(true));
    SelfStartPolicy zcOff = SelfStartPolicy::fromBootArgs("-phxzc_off");
    assert(zcOff.begin(ready)); zcOff.complete(true);
    assert(!zcOff.surfaceShareMayEnable(false));
    SelfStartPolicy externalZcOff = SelfStartPolicy::fromBootArgs("-phxselfstart_off -phxzc_off");
    externalZcOff.recordExternalComplete(true);
    assert(!externalZcOff.surfaceShareMayEnable(false));
    assert(!externalZcOff.surfaceShareMayEnable(true));
    SelfStartPolicy externalBringupOff = SelfStartPolicy::fromBootArgs("-phxbringupoff");
    externalBringupOff.recordExternalComplete(true);
    assert(!externalBringupOff.surfaceShareMayEnable(false));
    SelfStartPolicy failure = SelfStartPolicy::fromBootArgs("");
    ready.firmwareReady = false;
    assert(!failure.begin(ready));
    ready.firmwareReady = true;
    assert(failure.begin(ready)); failure.complete(false);
    assert(failure.selectorReplay() == SelectorReplay::Failed); assert(!failure.begin(ready));
    return 0;
}
