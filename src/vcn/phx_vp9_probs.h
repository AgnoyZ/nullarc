//
//  phx_vp9_probs.h — Mesa-exact VP9 hardware-context sizing and default probability table.
//
//  Mesa ac_vcn_dec.c: calc_ctx_size_vp9() and ac_vcn_vp9_fill_probs_table(). The probability
//  table is the whole hardware context for a VP9 session; the decoder writes it once at open()
//  into the memory after the 128 KiB session context, exactly like Mesa does.
//
#pragma once
#include <stdint.h>

namespace phx_vcn {

uint32_t vp9HwContextSize(uint32_t maxBitDepth);
void initVp9HwContext(void *hwContext);

} // namespace phx_vcn
