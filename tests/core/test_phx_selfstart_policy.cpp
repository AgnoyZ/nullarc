#include "../../src/phxbringup/core/boot/phx_selfstart_policy.h"

#include <cassert>
#include <initializer_list>

int main() {
    using namespace phx::boot;
    SelfStartInputs ready{false, false, false, false, true, true, true, true};
    SelfStartPolicy policy = SelfStartPolicy::fromBootArgs("");
    assert(policy.ready(ready));
    assert(policy.begin(ready));
    assert(policy.selectorReplay() == SelectorReplay::Busy);
    policy.complete(true);
    assert(policy.selectorReplay() == SelectorReplay::Success);
    assert(policy.surfaceShareMayEnable(false));
    assert(!policy.surfaceShareMayEnable(true));
    for (const char *flag : {"-phxoff", "-phxbringupoff", "-phxselfstart_off"}) {
        SelfStartPolicy suppressed = SelfStartPolicy::fromBootArgs(flag);
        assert(!suppressed.begin(ready));
        assert(suppressed.selectorReplay() == SelectorReplay::Suppressed);
    }
    SelfStartPolicy zcOff = SelfStartPolicy::fromBootArgs("-phxzc_off");
    assert(zcOff.begin(ready));
    zcOff.complete(true);
    assert(!zcOff.surfaceShareMayEnable(false));
    SelfStartPolicy external = SelfStartPolicy::fromBootArgs("-phxselfstart_off");
    external.recordExternalComplete(true);
    assert(external.selectorReplay() == SelectorReplay::Success);
    assert(external.surfaceShareMayEnable(false));
    assert(!external.surfaceShareMayEnable(true));
    SelfStartPolicy externalZcOff = SelfStartPolicy::fromBootArgs("-phxselfstart_off -phxzc_off");
    externalZcOff.recordExternalComplete(true);
    assert(!externalZcOff.surfaceShareMayEnable(false));
    SelfStartPolicy externalBringupOff = SelfStartPolicy::fromBootArgs("-phxbringupoff");
    externalBringupOff.recordExternalComplete(true);
    assert(!externalBringupOff.surfaceShareMayEnable(false));
    SelfStartPolicy failed = SelfStartPolicy::fromBootArgs("");
    ready.firmwareReady = false;
    assert(!failed.begin(ready));
    ready.firmwareReady = true;
    assert(failed.begin(ready));
    failed.complete(false);
    assert(failed.selectorReplay() == SelectorReplay::Failed);
    assert(!failed.begin(ready));
}
