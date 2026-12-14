//
//  phx_av1_vcn.h — maps parsed AV1 sequence/frame headers onto Mesa/VCN 4.0.2 MessageAv1
//  and Av1SegmentFg (ac_vcn_dec.c build_av1_msg).  Pure CPU.
//
#pragma once

#include <stdint.h>

#include "../amd/phx_vcn_msg.h"
#include "phx_av1_parser.h"

namespace phx_vcn {

enum class Av1OutputFormat : uint32_t { Nv12, P010 };

// Builds MessageAv1 + Av1SegmentFg for one displayed picture.
//   refFrameMap[8] maps each AV1 reference slot 0..7 to a DPB slot index or 0x7f (unused)
//   currPicIdx     DPB slot receiving this picture (pSetupReferenceSlot)
// A show_existing frame is not submitted to hardware by the decoder.
bool buildAv1Message(const Av1SequenceHeader &seq, const Av1FrameHeader &h,
                     uint8_t currPicIdx, const uint8_t refFrameMap[phx_vcn_msg::kAv1NumRefFrames],
                     Av1OutputFormat outputFormat, uint32_t av1Version,
                     phx_vcn_msg::MessageAv1 &msg, phx_vcn_msg::Av1SegmentFg &segFg);

} // namespace phx_vcn
