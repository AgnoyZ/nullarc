#pragma once

#include <stdint.h>

namespace phx::boot {

enum class SelfStartState : uint8_t { Idle, WaitingReady, Running, Succeeded, LatchedFailed, Suppressed };
enum class SelectorReplay : uint8_t { Run, Success, Busy, Failed, Suppressed };

struct SelfStartInputs {
    bool phxOff = false;
    bool bringupOff = false;
    bool selfStartOff = false;
    bool zeroCopyOff = false;
    bool barsMapped = false;
    bool geometryValid = false;
    bool powerAwake = false;
    bool firmwareReady = false;
    bool embeddedBootFwAvailable = false;
};

class SelfStartPolicy {
public:
    static SelfStartPolicy fromBootArgs(const char *args);
    bool suppressed() const { return suppressed_; }
    bool ready(const SelfStartInputs &inputs) const;
    bool begin(const SelfStartInputs &inputs);
    bool beginAutonomous(const SelfStartInputs &inputs);
    bool beginAutonomous(const SelfStartInputs &inputs, uint32_t bootState, bool failedLatch);
    void completeAutonomous(bool succeeded);
    bool autonomousExternalBusy() const { return state_ == SelfStartState::Running; }
    bool autonomousEnabled(const SelfStartInputs &inputs, uint32_t bootState, bool failedLatch) const;
    void complete(bool succeeded);
    void recordExternalComplete(bool succeeded);
    SelfStartState state() const { return state_; }
    SelectorReplay selectorReplay() const;
    bool surfaceShareMayEnable(bool explicitRuntimeDisable) const;

private:
    bool suppressed_ = false;
    bool selfStartOff_ = false;
    bool zeroCopyOff_ = false;
    bool bringupDisabled_ = false;
    SelfStartState state_ = SelfStartState::Idle;
};

} // namespace phx::boot
