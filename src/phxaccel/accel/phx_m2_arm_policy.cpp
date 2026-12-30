#include "phx_m2_arm_policy.h"
#include <stddef.h>
#include <string.h>
namespace phx::m2 {
namespace {
bool hasArg(const char *args, const char *needle) { if (!args || !needle || !*needle) return false; const size_t wanted=strlen(needle); const char *at=args; while(*at){ while(*at==' '||*at=='\t'||*at=='\n') ++at; if(!*at) break; const char *end=at; while(*end&&*end!=' '&&*end!='\t'&&*end!='\n') ++end; if(static_cast<size_t>(end-at)==wanted&&strncmp(at,needle,wanted)==0)return true; at=end;} return false; }
bool rescueArg(const char *a){ return hasArg(a,"-phxoff")||hasArg(a,"-phxfboff")||hasArg(a,"-phxfb_m1")||hasArg(a,"-phxfb_nvram_arm")||hasArg(a,"-phxselfstart_off"); }
}
ArmPolicy::ArmPolicy(const char *a):suppressed_(rescueArg(a)){if(suppressed_)state_=State::Suppressed;}
Action ArmPolicy::tick(const Inputs&i){if(state_==State::HoldReleased||state_==State::Suppressed||state_==State::LatchedFailed)return Action::NoOp; if(suppressed_||!i.m2BootAllowed||i.manualOverride){suppressed_=true;state_=State::Suppressed;return Action::NoOp;} if(i.faultObserved){state_=State::LatchedFailed;return Action::NoOp;} if(state_==State::Idle){if(!i.bringupBooted||!i.bringupClaimed||!i.accelRegistered||!i.framebufferReady||!i.holdActive)return Action::NoOp;state_=State::Armed;return Action::ArmM2;} if(!i.armCompleted)return Action::NoOp; if(!i.armSucceeded){state_=State::LatchedFailed;return Action::NoOp;} if(!i.bringupBooted||!i.bringupClaimed||!i.accelRegistered||!i.framebufferReady||!i.holdActive)return Action::NoOp;state_=State::HoldReleased;return Action::ReleaseHold;}
const char *ArmPolicy::status()const{switch(state_){case State::Idle:return "waiting";case State::Armed:return "armed";case State::HoldReleased:return "hold-released";case State::Suppressed:return "suppressed";case State::LatchedFailed:return "failed";}return "failed";}
}

