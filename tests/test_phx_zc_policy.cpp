#include "../src/phxaccel/accel/phx_zc_policy.h"
#include <cassert>
#include <cerrno>

int main() {
    PhxAccelZcInputs in{1, 1, 0, 0, 1, 1, 1};
    PhxAccelZcSnapshot state{};
    phxAccelZcPolicyInit("");
    assert(phxAccelZcUpdateInputs(&in) == 7);
    phxAccelZcGetSnapshot(&state);
    assert(state.transitions_layer2 == 1 && state.transitions_layer3 == 1 && state.transitions_cursor == 1);
    assert(phxAccelZcManualSet(PHX_ZC_LAYER2, 2) == EINVAL);
    phxAccelZcPolicyInit("-phxzc_async_off");
    assert(phxAccelZcUpdateInputs(&in) == (PHX_ZC_LAYER2 | PHX_ZC_CURSOR));
    phxAccelZcPolicyInit("");
    in.async_ready = 0;
    assert(phxAccelZcUpdateInputs(&in) == (PHX_ZC_LAYER2 | PHX_ZC_CURSOR));
    in.async_ready = 1;
    assert(phxAccelZcUpdateInputs(&in) == (PHX_ZC_LAYER2 | PHX_ZC_LAYER3 | PHX_ZC_CURSOR));
    assert(phxAccelZcManualSet(PHX_ZC_LAYER3, 0) == 0);
    assert(phxAccelZcUpdateInputs(&in) == (PHX_ZC_LAYER2 | PHX_ZC_CURSOR));
    phxAccelZcPolicyInit("-phxcursor_off");
    assert(phxAccelZcUpdateInputs(&in) == (PHX_ZC_LAYER2 | PHX_ZC_LAYER3));
    phxAccelZcPolicyInit("-phxzc_off");
    assert(phxAccelZcUpdateInputs(&in) == PHX_ZC_CURSOR);
    assert(phxAccelZcManualSet(PHX_ZC_LAYER2, 1) == EBUSY);
    phxAccelZcPolicyInit("-phxoff");
    assert(phxAccelZcUpdateInputs(&in) == 0);
    assert(phxAccelZcManualSet(PHX_ZC_CURSOR, 1) == EBUSY);
    phxAccelZcPolicyInit("");
    in.surface_share_ready = 0; assert(phxAccelZcUpdateInputs(&in) == PHX_ZC_CURSOR);
    in.surface_share_ready = 1; in.sdma_fault_count = 2; assert(phxAccelZcUpdateInputs(&in) == (PHX_ZC_LAYER2 | PHX_ZC_CURSOR));
    phxAccelZcPolicyInit(""); in.sdma_fault_count = 0; (void)phxAccelZcUpdateInputs(&in);
    phxAccelZcNoteAsyncFault(); phxAccelZcUpdateInputs(&in); phxAccelZcUpdateInputs(&in);
    phxAccelZcGetSnapshot(&state);
    assert((state.fault_mask & PHX_ZC_FAULT_ASYNC) != 0);
    assert(state.transitions_layer3 == 2);
    phxAccelZcPolicyInit("");
    in.sdma_fault_count = 0;
    (void)phxAccelZcUpdateInputs(&in);
    assert(phxAccelZcManualSet(PHX_ZC_LAYER3, 1) == 0);
    assert((phxAccelZcUpdateInputs(&in) & PHX_ZC_LAYER3) != 0);
    assert(phxAccelZcManualSet(PHX_ZC_LAYER3, 0) == 0);
    assert((phxAccelZcUpdateInputs(&in) & PHX_ZC_LAYER3) == 0);
    assert(phxAccelZcManualSet(PHX_ZC_LAYER3, 1) == 0);
    phxAccelZcPolicyInit(""); in.sdma_fault_count = 0; (void)phxAccelZcUpdateInputs(&in);
    phxAccelZcNoteCursorFault(); phxAccelZcGetSnapshot(&state);
    assert(state.effective_mask == (PHX_ZC_LAYER2 | PHX_ZC_LAYER3));
    phxAccelZcPolicyInit(""); in.ring_fault_count = 2; assert(phxAccelZcUpdateInputs(&in) == PHX_ZC_CURSOR);
}
