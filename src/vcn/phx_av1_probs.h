//
//  phx_av1_probs.h — Mesa-exact AV1 hardware-context sizing, default CDF tables and film-grain
//  initialization for VCN 4.0.2.
//
//  Mesa ac_vcn_dec.c: ac_vcn_dec_calc_ctx_size_av1(), ac_vcn_av1_init_probs() and
//  ac_vcn_av1_init_film_grain_buffer(). VCN 4.0.2 uses RDECODE_AV1_VER_1 (the vcn4 frame context
//  layout, 19552 bytes aligned up to 20480).
//
#pragma once
#include <stdint.h>

#include "../amd/phx_vcn_msg.h"

namespace phx_vcn {

uint32_t av1FrameContextSize(uint32_t av1Version);
uint32_t av1HwContextSize(uint32_t av1Version);
void initAv1HwContext(uint32_t av1Version, void *hwContext);
void initAv1FilmGrainBuffer(uint32_t av1Version, const phx_vcn_msg::FilmGrainParams &fg,
                            phx_vcn_msg::Av1FgInitBuf &dest);

} // namespace phx_vcn
