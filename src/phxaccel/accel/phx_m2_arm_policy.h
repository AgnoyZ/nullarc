#ifndef PHX_M2_ARM_POLICY_H
#define PHX_M2_ARM_POLICY_H
#include <stdint.h>
namespace phx::m2 {
enum class State : uint8_t { Idle, Armed, HoldReleased, Suppressed, LatchedFailed };
enum class Action : uint8_t { NoOp, ArmM2, ReleaseHold };
struct Inputs { bool m2BootAllowed=true, bringupBooted=false, bringupClaimed=false, accelRegistered=false, framebufferReady=false, holdActive=false, faultObserved=false, manualOverride=false, armCompleted=false, armSucceeded=false; };
class ArmPolicy { public: explicit ArmPolicy(const char *bootArgs = nullptr); Action tick(const Inputs &inputs); State state() const { return state_; } bool suppressedByRescue() const { return suppressed_; } const char *status() const; private: bool suppressed_ = false; State state_ = State::Idle; };
}
#endif

