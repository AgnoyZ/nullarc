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
    for (const char *flag : {"-phxoff", "-phxbringupoff", "-phxselfstart_off"})
        assert(!SelfStartPolicy::fromBootArgs(flag).begin(ready));
    SelfStartInputs embedded = ready; embedded.embeddedBootFwAvailable = true;
    assert(policy.autonomousEnabled(embedded, 0, false));
    assert(!policy.autonomousEnabled(ready, 0, false));
    assert(!policy.autonomousEnabled(embedded, 2, false));
    assert(!policy.autonomousEnabled(embedded, 0, true));
    assert(!SelfStartPolicy::fromBootArgs("-phxselfstart_off").autonomousEnabled(embedded, 0, false));
    SelfStartPolicy noService = SelfStartPolicy::fromBootArgs("-phxoff");
    assert(noService.suppressed());
    SelfStartPolicy legacy = SelfStartPolicy::fromBootArgs("-phxselfstart_off");
    legacy.recordExternalComplete(true); assert(legacy.selectorReplay() == SelectorReplay::Success);
    SelfStartPolicy failure = SelfStartPolicy::fromBootArgs("");
    assert(failure.begin(ready)); failure.complete(false);
    assert(failure.selectorReplay() == SelectorReplay::Failed); assert(!failure.begin(ready));
    return 0;
}
