#include "../src/phxaccel/accel/phx_m2_boot_policy.h"
#include "../src/phxaccel/accel/phx_zc_policy.h"

#include <cassert>
#include <initializer_list>

int main() {
    using namespace phx::fb;
    auto policy = resolveM2BootPolicy("");
    assert(policy.startFramebuffer && !policy.consumeNvramArming && policy.mode == M2BootMode::M2Default);
    for (const char *flag : {"-phxoff", "-phxfboff", "-phxfb_m1"}) {
        policy = resolveM2BootPolicy(flag);
        assert(!policy.startFramebuffer && !policy.consumeNvramArming && policy.mode == M2BootMode::M1Rescue);
    }
    policy = resolveM2BootPolicy("-phxfb_nvram_arm");
    assert(policy.startFramebuffer && policy.consumeNvramArming && policy.mode == M2BootMode::LegacyNvramArm);
    policy = resolveM2BootPolicy("-phxfboff -phxfb_nvram_arm");
    assert(!policy.startFramebuffer && !policy.consumeNvramArming);
    PhxAccelZcInputs inputs{1, 1, 0, 0, 1, 1, 1};
    phxAccelZcPolicyInit("");
    assert(phxAccelZcUpdateInputs(&inputs) == (PHX_ZC_LAYER2 | PHX_ZC_LAYER3 | PHX_ZC_CURSOR));
    assert(phxAccelZcManualSet(PHX_ZC_LAYER2, 0) == 0);
    assert((phxAccelZcUpdateInputs(&inputs) & (PHX_ZC_LAYER2 | PHX_ZC_LAYER3)) == 0);
    assert(phxAccelZcManualSet(PHX_ZC_LAYER2, 1) == 0);
    assert((phxAccelZcUpdateInputs(&inputs) & PHX_ZC_LAYER2) != 0);
    inputs.sdma_fault_count = 2;
    assert(phxAccelZcUpdateInputs(&inputs) == (PHX_ZC_LAYER2 | PHX_ZC_CURSOR));
    inputs.sdma_fault_count = 0;
    phxAccelZcPolicyInit("");
    inputs.ring_fault_count = 2;
    assert(phxAccelZcUpdateInputs(&inputs) == PHX_ZC_CURSOR);
}
