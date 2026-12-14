//
//  phx_vp9_vcn.h — maps parsed VP9 frame headers onto Mesa/VCN 4.0.2 MessageVp9 and the
//  Vp9ProbsSegment table (ac_vcn_dec.c build_vp9_msg).  Pure CPU.
//
#pragma once

#include <stdint.h>

#include "../amd/phx_vcn_msg.h"
#include "phx_vp9_parser.h"

namespace phx_vcn {

enum class Vp9OutputFormat : uint32_t { Nv12, P010 };

// Builds MessageVp9 + Vp9ProbsSegment for one picture.
//   refFrameMap[8]  maps each of the 8 VP9 reference slots to a DPB slot index or 0x7f (unused)
//   frameRefs[3]    maps LAST/GOLDEN/ALTREF to the selected DPB slot index or 0x7f
//   currPicIdx      DPB slot receiving this picture
// Returns false on unsupported depth/profile or malformed values.
bool buildVp9Message(const Vp9FrameHeader &h, uint8_t currPicIdx,
                     const uint8_t refFrameMap[phx_vcn_msg::kVp9NumRefFrames],
                     const uint8_t frameRefs[phx_vcn_msg::kVp9TotalRefsPerFrame],
                     Vp9OutputFormat outputFormat, phx_vcn_msg::MessageVp9 &msg,
                     phx_vcn_msg::Vp9ProbsSegment &probs);

} // namespace phx_vcn
