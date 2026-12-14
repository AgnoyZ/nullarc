#include "phx_vp9_probs.h"

#include <string.h>

#include "phx_vcn_msg.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-const-variable"
#include "../amd/ac_vcn_vp9_default.h"
#pragma clang diagnostic pop

namespace phx_vcn {
using namespace phx_vcn_msg;

uint32_t vp9HwContextSize(uint32_t maxBitDepth) {
    // ac_vcn_dec.c calc_ctx_size_vp9 (vcn_version >= VCN_2_0_0, which VCN 4.0.2 is).
    uint32_t ctxSize = 2304u * 5u;              // default probability + probability data
    ctxSize += 32u * 2u * 128u * 68u;           // SRE collocated context data
    ctxSize += 9u * 64u * 2u * 128u * 68u;      // SMP collocated context data
    ctxSize += 8u * 2u * 2u * 8192u;            // SDB left tile pixel
    if (maxBitDepth == 10)
        ctxSize += 8u * 2u * 4096u;
    return ctxSize;
}

void initVp9HwContext(void *ptr) {
    if (!ptr)
        return;
    Vp9Probs *probs = static_cast<Vp9Probs *>(ptr);
    // ac_vcn_vp9_fill_probs_table() field for field. The destination is zeroed by the transport's
    // zero-initialized allocation; the trailing bytes of the 2304-byte data area stay zero.
    memcpy(&probs->coefProbs[0], default_coef_probs_4x4, sizeof(default_coef_probs_4x4));
    memcpy(&probs->coefProbs[1], default_coef_probs_8x8, sizeof(default_coef_probs_8x8));
    memcpy(&probs->coefProbs[2], default_coef_probs_16x16, sizeof(default_coef_probs_16x16));
    memcpy(&probs->coefProbs[3], default_coef_probs_32x32, sizeof(default_coef_probs_32x32));
    memcpy(probs->yModeProb, default_if_y_probs, sizeof(default_if_y_probs));
    memcpy(probs->uvModeProb, default_if_uv_probs, sizeof(default_if_uv_probs));
    memcpy(probs->singleRefProb, default_single_ref_p, sizeof(default_single_ref_p));
    memcpy(probs->switchableInterpProb, default_switchable_interp_prob,
           sizeof(default_switchable_interp_prob));
    memcpy(probs->partitionProb, default_partition_probs, sizeof(default_partition_probs));
    memcpy(probs->interModeProbs, default_inter_mode_probs, sizeof(default_inter_mode_probs));
    memcpy(probs->mbskipProbs, default_skip_probs, sizeof(default_skip_probs));
    memcpy(probs->intraInterProb, default_intra_inter_p, sizeof(default_intra_inter_p));
    memcpy(probs->compInterProb, default_comp_inter_p, sizeof(default_comp_inter_p));
    memcpy(probs->compRefProb, default_comp_ref_p, sizeof(default_comp_ref_p));
    memcpy(probs->txProbs32x32, default_tx_probs_32x32, sizeof(default_tx_probs_32x32));
    memcpy(probs->txProbs16x16, default_tx_probs_16x16, sizeof(default_tx_probs_16x16));
    memcpy(probs->txProbs8x8, default_tx_probs_8x8, sizeof(default_tx_probs_8x8));
    memcpy(probs->mvJoints, default_nmv_joints, sizeof(default_nmv_joints));
    memcpy(&probs->mvComps[0], default_nmv_components, sizeof(default_nmv_components));
    memset(&probs->nmvcMask, 0, sizeof(Vp9NmvCtxMask));
}

} // namespace phx_vcn
