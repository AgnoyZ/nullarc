#ifndef PHX_ZC_POLICY_H
#define PHX_ZC_POLICY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PHX_ZC_LAYER2 = 1u, PHX_ZC_LAYER3 = 2u, PHX_ZC_CURSOR = 4u };
enum { PHX_ZC_FAULT_ASYNC = 1u, PHX_ZC_FAULT_ZEROCOPY = 2u, PHX_ZC_FAULT_CURSOR = 4u,
       PHX_ZC_FAULT_RING = 8u, PHX_ZC_FAULT_SDMA = 16u };
typedef struct PhxAccelZcInputs {
    uint32_t surface_share_ready;
    uint32_t m2_active;
    uint32_t ring_fault_count;
    uint32_t sdma_fault_count;
    uint32_t display_ready;
    uint32_t cursor_ready;
    uint32_t async_ready;
} PhxAccelZcInputs;
typedef struct PhxAccelZcSnapshot {
    uint32_t rescue_mask;
    uint32_t fault_mask;
    uint32_t effective_mask;
    uint32_t transitions_layer2;
    uint32_t transitions_layer3;
    uint32_t transitions_cursor;
} PhxAccelZcSnapshot;

void phxAccelZcPolicyInit(const char *boot_args);
uint32_t phxAccelZcUpdateInputs(const PhxAccelZcInputs *inputs);
void phxAccelZcNoteAsyncFault(void);
void phxAccelZcNoteZeroCopyFault(void);
void phxAccelZcNoteCursorFault(void);
void phxAccelZcGetSnapshot(PhxAccelZcSnapshot *snapshot);
int phxAccelZcManualSet(uint32_t layer, int value);

#ifdef __cplusplus
}
#endif
#endif
