#include "phx_selfstart_policy.h"

#include <string.h>

namespace phx::boot {
namespace {
bool hasArg(const char *args, const char *flag) {
    if (!args || !flag) return false;
    const size_t length = strlen(flag);
    const size_t argsLength = strlen(args);
    for (size_t offset = 0; offset + length <= argsLength; ++offset) {
        const char *at = args + offset;
        size_t i = 0;
        while (i < length && at[i] == flag[i]) ++i;
        if (i == length && (offset == 0 || at[-1] == ' ') &&
            (offset + length == argsLength || at[length] == ' ')) return true;
    }
    return false;
}
}

SelfStartPolicy SelfStartPolicy::fromBootArgs(const char *args) {
    SelfStartPolicy result;
    result.suppressed_ = hasArg(args, "-phxoff") || hasArg(args, "-phxbringupoff") ||
                         hasArg(args, "-phxselfstart_off");
    result.selfStartOff_ = hasArg(args, "-phxselfstart_off");
    result.bringupDisabled_ = hasArg(args, "-phxoff") || hasArg(args, "-phxbringupoff");
    result.zeroCopyOff_ = hasArg(args, "-phxzc_off");
    if (result.suppressed_) result.state_ = SelfStartState::Suppressed;
    return result;
}

bool SelfStartPolicy::ready(const SelfStartInputs &inputs) const {
    return !suppressed_ && inputs.barsMapped && inputs.geometryValid && inputs.powerAwake && inputs.firmwareReady;
}

bool SelfStartPolicy::autonomousEnabled(const SelfStartInputs &inputs, uint32_t bootState, bool failedLatch) const {
    return inputs.embeddedBootFwAvailable && !inputs.phxOff && !inputs.bringupOff && !inputs.selfStartOff &&
           !selfStartOff_ && !failedLatch && bootState != 2u && inputs.barsMapped && inputs.geometryValid &&
           inputs.powerAwake && inputs.firmwareReady;
}

bool SelfStartPolicy::begin(const SelfStartInputs &inputs) {
    if (!ready(inputs) || state_ != SelfStartState::Idle) return false;
    state_ = SelfStartState::Running;
    return true;
}

bool SelfStartPolicy::beginAutonomous(const SelfStartInputs &inputs) {
    return beginAutonomous(inputs, 0u, false);
}

bool SelfStartPolicy::beginAutonomous(const SelfStartInputs &inputs, uint32_t bootState, bool failedLatch) {
    if (!autonomousEnabled(inputs, bootState, failedLatch) || !ready(inputs)) return false;
    return begin(inputs);
}

void SelfStartPolicy::completeAutonomous(bool succeeded) {
    complete(succeeded);
}

void SelfStartPolicy::complete(bool succeeded) {
    if (state_ == SelfStartState::Running) state_ = succeeded ? SelfStartState::Succeeded : SelfStartState::LatchedFailed;
}

void SelfStartPolicy::recordExternalComplete(bool succeeded) {
    if (state_ != SelfStartState::Running) state_ = succeeded ? SelfStartState::Succeeded : SelfStartState::LatchedFailed;
}

SelectorReplay SelfStartPolicy::selectorReplay() const {
    switch (state_) {
    case SelfStartState::Running: return SelectorReplay::Busy;
    case SelfStartState::Succeeded: return SelectorReplay::Success;
    case SelfStartState::LatchedFailed: return SelectorReplay::Failed;
    case SelfStartState::Suppressed: return SelectorReplay::Suppressed;
    case SelfStartState::Idle:
    case SelfStartState::WaitingReady: return SelectorReplay::Run;
    }
    return SelectorReplay::Failed;
}

bool SelfStartPolicy::surfaceShareMayEnable(bool explicitRuntimeDisable) const {
    return state_ == SelfStartState::Succeeded && !bringupDisabled_ && !zeroCopyOff_ && !explicitRuntimeDisable;
}

} // namespace phx::boot
