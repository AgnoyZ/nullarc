#include "../src/phxaccel/accel/phx_m2_arm_policy.h"
#include <cassert>
#include <cstring>
using phx::m2::Action; using phx::m2::ArmPolicy; using phx::m2::Inputs; using phx::m2::State;
static Inputs ready(){
    Inputs i;
    i.bringupBooted=true; i.bringupClaimed=true; i.accelRegistered=true;
    i.framebufferReady=true; i.holdActive=true;
    return i;
}
static void positive(){ArmPolicy p("");Inputs i=ready();i.accelRegistered=false;assert(p.tick(i)==Action::NoOp);i.accelRegistered=true;i.bringupBooted=false;assert(p.tick(i)==Action::NoOp);i.bringupBooted=true;assert(p.tick(i)==Action::ArmM2);assert(p.tick(i)==Action::NoOp);i.armCompleted=true;i.armSucceeded=true;assert(p.tick(i)==Action::ReleaseHold);assert(p.state()==State::HoldReleased);i.armCompleted=false;i.holdActive=false;assert(p.tick(i)==Action::NoOp);}
static void rescue(){const char*f[]={"-phxselfstart_off","-phxoff","-phxfboff","-phxfb_m1","-phxfb_nvram_arm"};for(const char*x:f){ArmPolicy p(x);assert(p.tick(ready())==Action::NoOp);assert(p.state()==State::Suppressed);assert(std::strcmp(p.status(),"suppressed")==0);}}
static void readiness(){
    ArmPolicy disallowed("");
    Inputs i=ready(); i.m2BootAllowed=false;
    assert(disallowed.tick(i)==Action::NoOp);
    assert(disallowed.state()==State::Suppressed);
    ArmPolicy released(""); i=ready(); i.holdActive=false;
    assert(released.tick(i)==Action::NoOp);
    assert(released.state()==State::Idle);
}
static void fault(){ArmPolicy p("");Inputs i=ready();i.faultObserved=true;assert(p.tick(i)==Action::NoOp);assert(p.state()==State::LatchedFailed);i.faultObserved=false;i.armCompleted=true;i.armSucceeded=true;assert(p.tick(i)==Action::NoOp);ArmPolicy m("");i=ready();i.manualOverride=true;assert(m.tick(i)==Action::NoOp);assert(m.state()==State::Suppressed);}
static void failure(){ArmPolicy p("");Inputs i=ready();assert(p.tick(i)==Action::ArmM2);i.armCompleted=true;assert(p.tick(i)==Action::NoOp);assert(p.state()==State::LatchedFailed);i.armSucceeded=true;assert(p.tick(i)==Action::NoOp);}
int main(){positive();rescue();readiness();fault();failure();return 0;}

