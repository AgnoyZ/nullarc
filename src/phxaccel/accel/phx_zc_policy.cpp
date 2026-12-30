#include "phx_zc_policy.h"
#include <stddef.h>

#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

namespace {
struct State {
    uint32_t rescue = 0;
    uint32_t manualOff = 0;
    uint32_t faults = 0;
    uint32_t effective = 0;
    uint32_t transitions[3] = {0, 0, 0};
    uint32_t ready = 0;
};
State gState;

bool hasArg(const char *args, const char *needle) {
    if (!args || !needle || !*needle) return false;
    for (const char *p = args; *p;) {
        while (*p == ' ' || *p == '\t') ++p;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') ++p;
        const size_t length = static_cast<size_t>(p - start);
        size_t wanted = 0;
        while (needle[wanted]) ++wanted;
        if (length == wanted) {
            size_t i = 0;
            while (i < wanted && start[i] == needle[i]) ++i;
            if (i == wanted) return true;
        }
    }
    return false;
}

void setEffective(uint32_t mask) {
    const uint32_t changed = gState.effective ^ mask;
    if (changed & PHX_ZC_LAYER2) ++gState.transitions[0];
    if (changed & PHX_ZC_LAYER3) ++gState.transitions[1];
    if (changed & PHX_ZC_CURSOR) ++gState.transitions[2];
    gState.effective = mask;
}

void update() {
    uint32_t mask = 0;
    if (!(gState.rescue & PHX_ZC_LAYER2) && !(gState.manualOff & PHX_ZC_LAYER2) && !(gState.faults & (PHX_ZC_FAULT_ZEROCOPY | PHX_ZC_FAULT_RING)) &&
        (gState.ready & 1u)) mask |= PHX_ZC_LAYER2;
    if ((mask & PHX_ZC_LAYER2) && !(gState.rescue & PHX_ZC_LAYER3) && !(gState.manualOff & PHX_ZC_LAYER3) &&
        !(gState.faults & (PHX_ZC_FAULT_ASYNC | PHX_ZC_FAULT_SDMA | PHX_ZC_FAULT_RING)) &&
        (gState.ready & 2u)) mask |= PHX_ZC_LAYER3;
    if (!(gState.rescue & PHX_ZC_CURSOR) && !(gState.manualOff & PHX_ZC_CURSOR) && !(gState.faults & PHX_ZC_FAULT_CURSOR) &&
        (gState.ready & 4u)) mask |= PHX_ZC_CURSOR;
    setEffective(mask);
}
}

extern "C" void phxAccelZcPolicyInit(const char *bootArgs) {
    gState = State{};
    if (hasArg(bootArgs, "-phxoff")) gState.rescue = PHX_ZC_LAYER2 | PHX_ZC_LAYER3 | PHX_ZC_CURSOR;
    else {
        if (hasArg(bootArgs, "-phxzc_off")) gState.rescue |= PHX_ZC_LAYER2 | PHX_ZC_LAYER3;
        else if (hasArg(bootArgs, "-phxzc_async_off")) gState.rescue |= PHX_ZC_LAYER3;
        if (hasArg(bootArgs, "-phxcursor_off")) gState.rescue |= PHX_ZC_CURSOR;
    }
}

extern "C" uint32_t phxAccelZcUpdateInputs(const PhxAccelZcInputs *inputs) {
    if (!inputs) return gState.effective;
    gState.ready = 0;
    if (inputs->surface_share_ready && inputs->m2_active && inputs->display_ready) gState.ready |= 1u;
    if (inputs->async_ready) gState.ready |= 2u;
    if (inputs->cursor_ready && inputs->display_ready) gState.ready |= 4u;
    if (inputs->ring_fault_count >= 2u) gState.faults |= PHX_ZC_FAULT_RING;
    if (inputs->sdma_fault_count >= 2u) gState.faults |= PHX_ZC_FAULT_SDMA;
    update();
    return gState.effective;
}
extern "C" void phxAccelZcNoteAsyncFault(void) { gState.faults |= PHX_ZC_FAULT_ASYNC; update(); }
extern "C" void phxAccelZcNoteZeroCopyFault(void) { gState.faults |= PHX_ZC_FAULT_ZEROCOPY; update(); }
extern "C" void phxAccelZcNoteCursorFault(void) { gState.faults |= PHX_ZC_FAULT_CURSOR; update(); }
extern "C" void phxAccelZcGetSnapshot(PhxAccelZcSnapshot *snapshot) {
    if (!snapshot) return;
    snapshot->rescue_mask = gState.rescue; snapshot->fault_mask = gState.faults;
    snapshot->effective_mask = gState.effective;
    snapshot->transitions_layer2 = gState.transitions[0];
    snapshot->transitions_layer3 = gState.transitions[1];
    snapshot->transitions_cursor = gState.transitions[2];
}
extern "C" int phxAccelZcManualSet(uint32_t layer, int value) {
    if ((layer != PHX_ZC_LAYER2 && layer != PHX_ZC_LAYER3 && layer != PHX_ZC_CURSOR) || (value != 0 && value != 1)) return EINVAL;
    if (value && ((gState.rescue & layer) || (layer == PHX_ZC_LAYER2 && (gState.faults & (PHX_ZC_FAULT_ZEROCOPY | PHX_ZC_FAULT_RING))) ||
        (layer == PHX_ZC_LAYER3 && (gState.faults & (PHX_ZC_FAULT_ASYNC | PHX_ZC_FAULT_SDMA | PHX_ZC_FAULT_RING))) ||
        (layer == PHX_ZC_CURSOR && (gState.faults & PHX_ZC_FAULT_CURSOR)))) return EBUSY;
    if (layer == PHX_ZC_LAYER3 && value && !(gState.effective & PHX_ZC_LAYER2)) return EBUSY;
    if (value && layer == PHX_ZC_LAYER2) gState.faults &= ~(static_cast<uint32_t>(PHX_ZC_FAULT_ZEROCOPY) | static_cast<uint32_t>(PHX_ZC_FAULT_RING));
    if (value && layer == PHX_ZC_LAYER3) gState.faults &= ~(static_cast<uint32_t>(PHX_ZC_FAULT_ASYNC) | static_cast<uint32_t>(PHX_ZC_FAULT_SDMA));
    if (value && layer == PHX_ZC_CURSOR) gState.faults &= ~static_cast<uint32_t>(PHX_ZC_FAULT_CURSOR);
    if (value) gState.manualOff &= ~layer;
    else gState.manualOff |= layer;
    uint32_t next = value ? (gState.effective | layer) : (gState.effective & ~layer);
    if (layer == PHX_ZC_LAYER2 && !value) next &= ~static_cast<uint32_t>(PHX_ZC_LAYER3);
    setEffective(next);
    return 0;
}
