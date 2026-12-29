//
//  phx_vcn_enc_session.cpp — VCN 4.0.2 unified-queue H.264 / HEVC hardware encoder.
//
//  Builds Mesa-verified VCN 4.0 RENCODE IBs (radv_video_enc.c / ac_vcn_enc.c, MIT licensed) over
//  phx_vcn::Transport. Supports NV12/BGRA32 (8-bit) and P010 (10-bit HEVC Main10), H.264
//  Baseline/Main/High and HEVC Main/Main10 IPPP encoding, CBR / VBR / ConstantQP rate control,
//  dynamic bitrate reconfiguration, and clean close.
//
#include "vcn/phx_vcn_enc_session.h"

#include <errno.h>
#include <string.h>

#include <algorithm>
#include <limits>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace phx_vcn {

using namespace phx_vcn_enc;

namespace {

constexpr uint32_t kMaxEncodeWidth = 4096u;
constexpr uint32_t kMaxEncodeHeight = 2304u;
constexpr uint32_t kMinEncodeDim = 16u;

inline uint32_t alignUp(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

inline uint32_t perFrameInt(uint32_t bitrate, uint32_t fpsDen, uint32_t fpsNum) {
    return static_cast<uint32_t>((static_cast<uint64_t>(bitrate) * fpsDen) / fpsNum);
}

inline uint32_t perFrameFrac(uint32_t bitrate, uint32_t fpsDen, uint32_t fpsNum) {
    const uint64_t rem = (static_cast<uint64_t>(bitrate) * fpsDen) % fpsNum;
    return static_cast<uint32_t>((rem << 32) / fpsNum);
}

inline uint32_t rateControlMethodFor(RateControlMode mode) {
    switch (mode) {
    case RateControlMode::Cbr:
        return kRcMethodCbr;
    case RateControlMode::Vbr:
        return kRcMethodPeakVbr;
    case RateControlMode::ConstantQp:
    default:
        return kRcMethodNone;
    }
}

inline bool bufValid(const Transport::Buffer &b) {
    return b.cpu != nullptr && b.va != 0 && b.size != 0;
}

inline uint8_t clampU8(int32_t v) {
    if (v < 0)
        return 0;
    if (v > 255)
        return 255;
    return static_cast<uint8_t>(v);
}

// Mesa-identical VCN 4.0 RENCODE IB builder.
class EncIbBuilder {
public:
    EncIbBuilder() { buf_.reserve(320); }

    void beginSq() {
        buf_.clear();
        totalTaskSize_ = 0;
        taskSizeIdx_ = 0;
        buf_.push_back(kEngineInfoSize);
        buf_.push_back(kEngineInfo);
        buf_.push_back(kEngineTypeEncode);
        sqSizeIdx_ = buf_.size();
        buf_.push_back(0u);
    }

    void endSq() {
        const uint32_t sizeInDw = static_cast<uint32_t>(buf_.size() - sqSizeIdx_ + 3u);
        buf_[sqSizeIdx_] = sizeInDw * 4u;
    }

    size_t beginPkg(uint32_t cmd) {
        const size_t start = buf_.size();
        buf_.push_back(0u);
        buf_.push_back(cmd);
        return start;
    }

    void push(uint32_t v) { buf_.push_back(v); }

    void endPkg(size_t start) {
        const uint32_t bytes = static_cast<uint32_t>(buf_.size() - start) * 4u;
        buf_[start] = bytes;
        totalTaskSize_ += bytes;
    }

    void emitSessionInfo(uint64_t sessionCtxVa) {
        const size_t s = beginPkg(kCmdSessionInfo);
        push(kVcn4InterfaceVersion);
        push(static_cast<uint32_t>(sessionCtxVa >> 32));
        push(static_cast<uint32_t>(sessionCtxVa & 0xFFFFFFFFu));
        push(0u);  // VCN >= 3 writes 0 here (radv_enc_session_info)
        endPkg(s);
    }

    void beginTaskInfo(uint32_t taskId, bool hasFeedback) {
        totalTaskSize_ = 0;
        const size_t s = beginPkg(kCmdTaskInfo);
        taskSizeIdx_ = buf_.size();
        push(0u);  // patched by finishTask()
        push(taskId);
        push(hasFeedback ? 1u : 0u);
        endPkg(s);
    }

    void finishTask() { buf_[taskSizeIdx_] = totalTaskSize_; }

    void emitOp(uint32_t op) {
        const size_t s = beginPkg(op);
        endPkg(s);
    }

    void emitSessionInit(uint32_t standard, uint32_t alignedW, uint32_t alignedH, uint32_t padW,
                         uint32_t padH) {
        const size_t s = beginPkg(kCmdSessionInit);
        push(standard);
        push(alignedW);
        push(alignedH);
        push(padW);
        push(padH);
        push(0u);  // pre_encode_mode
        push(0u);  // pre_encode_chroma_enabled
        push(0u);  // slice_output_enabled (VCN >= 3)
        push(0u);  // display_remote
        push(0u);  // WA_flags (VCN 4)
        push(0u);  // VCN >= 4 trailing reserved
        endPkg(s);
    }

    void emitQualityParams() {
        const size_t s = beginPkg(kCmdQualityParams);
        push(0u);  // vbaq_mode
        push(0u);  // scene_change_sensitivity
        push(0u);  // scene_change_min_idr_interval
        push(0u);  // two_pass_search_center_map_mode
        push(0u);  // vbaq_strength (VCN >= 2)
        endPkg(s);
    }

    void emitLatency(bool lowLatency) {
        const size_t s = beginPkg(kCmdEncLatency);
        push(lowLatency ? 1000u : 0u);
        endPkg(s);
    }

    void emitLayerControl(uint32_t numLayers) {
        const size_t s = beginPkg(kCmdLayerControl);
        push(numLayers);
        push(numLayers);
        endPkg(s);
    }

    void emitLayerSelect(uint32_t layerIdx) {
        const size_t s = beginPkg(kCmdLayerSelect);
        push(layerIdx);
        endPkg(s);
    }

    void emitRcSessionInit(uint32_t rcMethod, uint32_t vbvBufferLevel) {
        const size_t s = beginPkg(kCmdRcSessionInit);
        push(rcMethod);
        push(vbvBufferLevel);
        endPkg(s);
    }

    void emitRcLayerInit(uint32_t targetBps, uint32_t peakBps, uint32_t fpsNum, uint32_t fpsDen,
                         uint32_t vbvBits) {
        const size_t s = beginPkg(kCmdRcLayerInit);
        push(targetBps);
        push(peakBps);
        push(fpsNum);
        push(fpsDen);
        push(vbvBits);
        push(perFrameInt(targetBps, fpsDen, fpsNum));
        push(perFrameInt(peakBps, fpsDen, fpsNum));
        push(perFrameFrac(peakBps, fpsDen, fpsNum));
        endPkg(s);
    }

    void emitRcPerPicEx(uint32_t qp, bool cbr) {
        const size_t s = beginPkg(kCmdRcPerPicEx);
        push(qp);            // qp_i
        push(qp);            // qp_p
        push(qp);            // qp_b
        push(10u);           // min_qp_i
        push(51u);           // max_qp_i
        push(10u);           // min_qp_p
        push(51u);           // max_qp_p
        push(10u);           // min_qp_b
        push(51u);           // max_qp_b
        push(0u);            // max_au_size_i
        push(0u);            // max_au_size_p
        push(0u);            // max_au_size_b
        push(cbr ? 1u : 0u); // enabled_filler_data
        push(0u);            // skip_frame_enable
        push(cbr ? 1u : 0u); // enforce_hrd
        push(0xFFFFFFFFu);   // qvbr_quality_level (VCN >= 3)
        endPkg(s);
    }

    void emitH264SliceControl(uint32_t alignedW, uint32_t alignedH) {
        const uint32_t numMbs = (alignedW / 16u) * (alignedH / 16u);
        const size_t s = beginPkg(kCmdH264SliceControl);
        push(kH264SliceModeFixedMbs);
        push(numMbs);
        endPkg(s);
    }

    void emitH264SpecMisc(uint32_t profileIdc, uint32_t levelIdc, bool cabac) {
        const size_t s = beginPkg(kCmdH264SpecMisc);
        push(0u);                 // constrained_intra_pred_flag
        push(cabac ? 1u : 0u);    // cabac_enable
        push(0u);                 // cabac_init_idc
        // Note: transform_8x8_mode is VCN >= 5 only (radv_enc_spec_misc_h264 line 675).
        push(1u);                 // half_pel_enabled
        push(1u);                 // quarter_pel_enabled
        push(profileIdc);         // profile_idc
        push(levelIdc);           // level_idc
        push(0u);                 // b_picture_enabled (IPPP)
        push(0u);                 // weighted_bipred_idc
        endPkg(s);
    }

    void emitH264Deblocking() {
        const size_t s = beginPkg(kCmdH264Deblocking);
        push(0u);  // disable_deblocking_filter_idc = 0 (enabled)
        push(0u);  // alpha_c0_offset_div2
        push(0u);  // beta_offset_div2
        push(0u);  // cb_qp_offset
        push(0u);  // cr_qp_offset
        endPkg(s);
    }

    void emitH264SliceHeader(bool isIdr, uint32_t frameNum, uint32_t idrPicId, uint32_t poc,
                             bool cabac) {
        SliceTemplatePacker p;
        p.reset();
        p.setEmulationPrevention(false);

        uint32_t inst[kSliceHeaderMaxInstructions] = {};
        uint32_t nbits[kSliceHeaderMaxInstructions] = {};
        uint32_t idx = 0;
        uint32_t copied = 0;

        // 1-byte NAL header (VCN prepends 00 00 00 01 start code).
        p.codeFixedBits(isIdr ? 0x65u : 0x41u, 8u);
        p.flushHeaders();
        inst[idx] = kHdrInstCopy;
        nbits[idx] = p.bitsOutput - copied;
        copied = p.bitsOutput;
        idx++;

        inst[idx++] = kH264HdrInstFirstMb;

        // slice_type: 7 = I (all slices in picture I), 5 = P (all slices P)
        p.codeUe(isIdr ? 7u : 5u);
        p.codeUe(0u);                     // pic_parameter_set_id
        p.codeFixedBits(frameNum & 0xFFu, 8u);  // log2_max_frame_num_minus4 = 4 -> 8 bits
        if (isIdr)
            p.codeUe(idrPicId);
        p.codeFixedBits(poc & 0xFFu, 8u);       // log2_max_pic_order_cnt_lsb_minus4 = 4 -> 8 bits

        if (!isIdr) {
            p.codeFixedBits(0u, 1u);  // num_ref_idx_active_override_flag = 0 (PPS default = 1 ref)
            p.codeFixedBits(0u, 1u);  // ref_pic_list_modification_flag_l0 = 0
        }

        // dec_ref_pic_marking()
        if (isIdr) {
            p.codeFixedBits(0u, 1u);  // no_output_of_prior_pics_flag
            p.codeFixedBits(0u, 1u);  // long_term_reference_flag
        } else {
            p.codeFixedBits(0u, 1u);  // adaptive_ref_pic_marking_mode_flag = 0 (sliding window)
        }

        if (!isIdr && cabac)
            p.codeUe(0u);             // cabac_init_idc = 0

        p.flushHeaders();
        inst[idx] = kHdrInstCopy;
        nbits[idx] = p.bitsOutput - copied;
        copied = p.bitsOutput;
        idx++;

        inst[idx++] = kH264HdrInstSliceQpDelta;

        // PPS has deblocking_filter_control_present_flag = 1
        p.codeUe(0u);  // disable_deblocking_filter_idc = 0
        p.codeSe(0);   // slice_alpha_c0_offset_div2 = 0
        p.codeSe(0);   // slice_beta_offset_div2 = 0
        p.flushHeaders();
        inst[idx] = kHdrInstCopy;
        nbits[idx] = p.bitsOutput - copied;
        idx++;

        inst[idx] = kHdrInstEnd;

        const size_t s = beginPkg(kCmdSliceHeader);
        for (uint32_t i = 0; i < kSliceHeaderMaxDwords; ++i)
            push(p.words[i]);
        for (uint32_t j = 0; j < kSliceHeaderMaxInstructions; ++j) {
            push(inst[j]);
            push(nbits[j]);
        }
        endPkg(s);
    }

    void emitHevcSliceControl(uint32_t alignedW, uint32_t alignedH) {
        const uint32_t ctbsW = (alignedW + 63u) / 64u;
        const uint32_t ctbsH = (alignedH + 63u) / 64u;
        const uint32_t totalCtbs = ctbsW * ctbsH;
        const size_t s = beginPkg(kCmdHevcSliceControl);
        push(kHevcSliceModeFixedCtbs);
        push(totalCtbs);
        push(totalCtbs);
        endPkg(s);
    }

    void emitHevcSpecMisc() {
        const size_t s = beginPkg(kCmdHevcSpecMisc);
        push(0u);  // log2_min_luma_coding_block_size_minus3 = 0 (8x8)
        push(1u);  // amp_disabled = 1
        push(1u);  // strong_intra_smoothing_enabled = 1
        push(0u);  // constrained_intra_pred_flag = 0
        push(0u);  // cabac_init_flag = 0
        push(1u);  // half_pel_enabled = 1
        push(1u);  // quarter_pel_enabled = 1
        push(1u);  // transform_skip_disabled = 1 (VCN >= 3)
        push(1u);  // cu_qp_delta_enabled_flag = 1 (VCN >= 2; matches PPS!)
        endPkg(s);
    }

    void emitHevcDeblocking() {
        const size_t s = beginPkg(kCmdHevcDeblocking);
        push(1u);  // loop_filter_across_slices_enabled = 1
        push(0u);  // deblocking_filter_disabled = 0
        push(0u);  // beta_offset_div2 = 0
        push(0u);  // tc_offset_div2 = 0
        push(0u);  // cb_qp_offset = 0
        push(0u);  // cr_qp_offset = 0
        push(1u);  // disable_sao = 1 (matches SPS!)
        endPkg(s);
    }

    void emitHevcSliceHeader(bool isIdr, uint32_t poc) {
        SliceTemplatePacker p;
        p.reset();
        p.setEmulationPrevention(false);

        uint32_t inst[kSliceHeaderMaxInstructions] = {};
        uint32_t nbits[kSliceHeaderMaxInstructions] = {};
        uint32_t idx = 0;
        uint32_t copied = 0;

        const uint32_t nalType = isIdr ? 19u : 1u;  // IDR_W_RADL (19) or TRAIL_R (1)
        p.codeFixedBits(0u, 1u);       // forbidden_zero_bit
        p.codeFixedBits(nalType, 6u);  // nal_unit_type
        p.codeFixedBits(0u, 6u);       // nuh_layer_id
        p.codeFixedBits(1u, 3u);       // nuh_temporal_id_plus1
        p.flushHeaders();
        inst[idx] = kHdrInstCopy;
        nbits[idx] = p.bitsOutput - copied;
        copied = p.bitsOutput;
        idx++;

        inst[idx++] = kHevcHdrInstFirstSlice;

        if (isIdr)
            p.codeFixedBits(0u, 1u);   // no_output_of_prior_pics_flag
        p.codeUe(0u);                  // slice_pic_parameter_set_id
        p.flushHeaders();
        inst[idx] = kHdrInstCopy;
        nbits[idx] = p.bitsOutput - copied;
        copied = p.bitsOutput;
        idx++;

        inst[idx++] = kHevcHdrInstSliceSegment;
        inst[idx++] = kHevcHdrInstDependentSliceEnd;

        p.codeUe(isIdr ? 2u : 1u);     // slice_type: 2=I, 1=P
        if (!isIdr) {
            p.codeFixedBits(poc & 0xFFu, 8u);  // slice_pic_order_cnt_lsb (8 bits)
            p.codeFixedBits(0u, 1u);           // short_term_ref_pic_set_sps_flag = 0 (inline)
            // Inline short_term_ref_pic_set (index == 0 -> no inter_ref_pic_set_prediction_flag)
            p.codeUe(1u);                      // num_negative_pics = 1
            p.codeUe(0u);                      // num_positive_pics = 0
            p.codeUe(0u);                      // delta_poc_s0_minus1[0] = 0 -> delta = -1
            p.codeFixedBits(1u, 1u);           // used_by_curr_pic_s0_flag[0] = 1
            // P-slice fields:
            p.codeFixedBits(0u, 1u);           // num_ref_idx_active_override_flag = 0
            p.codeUe(0u);                      // five_minus_max_num_merge_cand = 0 (max 5)
        }
        p.flushHeaders();
        inst[idx] = kHdrInstCopy;
        nbits[idx] = p.bitsOutput - copied;
        copied = p.bitsOutput;
        idx++;

        inst[idx++] = kHevcHdrInstSliceQpDelta;

        // PPS has pps_loop_filter_across_slices_enabled_flag = 1, deblocking enabled, SAO off:
        p.codeFixedBits(1u, 1u);  // slice_loop_filter_across_slices_enabled_flag = 1
        p.flushHeaders();
        inst[idx] = kHdrInstCopy;
        nbits[idx] = p.bitsOutput - copied;
        idx++;

        inst[idx] = kHdrInstEnd;

        const size_t s = beginPkg(kCmdSliceHeader);
        for (uint32_t i = 0; i < kSliceHeaderMaxDwords; ++i)
            push(p.words[i]);
        for (uint32_t j = 0; j < kSliceHeaderMaxInstructions; ++j) {
            push(inst[j]);
            push(nbits[j]);
        }
        endPkg(s);
    }

    void emitEncParams(uint32_t picType, uint32_t maxBsSize, uint64_t lumaVa, uint64_t chromaVa,
                       uint32_t pitch, uint32_t refIdx, uint32_t recIdx) {
        const size_t s = beginPkg(kCmdEncParams);
        push(picType);
        push(maxBsSize);
        push(static_cast<uint32_t>(lumaVa >> 32));
        push(static_cast<uint32_t>(lumaVa & 0xFFFFFFFFu));
        push(static_cast<uint32_t>(chromaVa >> 32));
        push(static_cast<uint32_t>(chromaVa & 0xFFFFFFFFu));
        // VCN input pitches count plane elements, not bytes. NV12 and P010
        // have one interleaved UV pair per two Y samples at the same byte stride.
        push(pitch);
        push(pitch / 2u);
        push(kInputSwizzleLinear);
        push(refIdx);
        push(recIdx);
        endPkg(s);
    }

    void emitH264EncParamsV4(uint32_t curPoc, bool hasRef, uint32_t refPicType, uint32_t refPoc) {
        const size_t s = beginPkg(kCmdH264EncParams);
        push(0u);  // input_picture_structure = FRAME
        push(curPoc);
        push(0u);  // interlaced_mode = PROGRESSIVE
        if (hasRef) {
            push(refPicType);
            push(0u);  // is_long_term = 0
            push(0u);  // picture_structure = FRAME
            push(refPoc);
        } else {
            push(0u);
            push(0u);
            push(0u);
            push(0u);
        }
        push(0xFFFFFFFFu);  // l0_reference_picture1_index
        push(0u); push(0u); push(0u); push(0u);
        push(0xFFFFFFFFu);  // l1_reference_picture0_index
        push(0u); push(0u); push(0u); push(0u);
        push(1u);           // is_reference = 1 (IPPP)
        endPkg(s);
    }

    void emitCtxV4(uint64_t dpbVa, const EncodeMemoryPlan &plan, bool isH264, bool tenBit) {
        const size_t s = beginPkg(kCmdCtx);
        push(static_cast<uint32_t>(dpbVa >> 32));
        push(static_cast<uint32_t>(dpbVa & 0xFFFFFFFFu));
        // Mesa radv_enc_ctx: VCN4 Main10 reconstruction uses the 10-bit thin 8x8 1D swizzle.
        push(tenBit ? kRecSwizzle10BitVcn4 : kRecSwizzle256BD);
        push(plan.dpbPitch);
        push(plan.dpbPitch);
        push(plan.dpbSlots);

        uint32_t off = plan.dpbSlot0Offset;
        for (uint32_t i = 0; i < plan.dpbSlots; ++i) {
            push(off);
            off += plan.dpbLumaSize;
            push(off);
            off += plan.dpbChromaSize;
            push(0u);  // VCN 4 unused offset 1
            push(0u);  // VCN 4 unused offset 2
        }
        for (uint32_t i = plan.dpbSlots; i < kMaxReconstructedPictures; ++i) {
            push(0u); push(0u); push(0u); push(0u);
        }

        push(0u);  // pre_encode_picture_luma_pitch
        push(0u);  // pre_encode_picture_chroma_pitch
        for (uint32_t i = 0; i < kMaxReconstructedPictures; ++i) {
            push(0u); push(0u); push(0u); push(0u);
        }
        push(0u);  // red
        push(0u);  // green
        push(0u);  // blue
        push(0u);  // two_pass_search_center_map_offset
        push(isH264 ? 0u : 0u);  // colloc_buffer_offset (0 at start of DPB)
        endPkg(s);
    }

    void emitBitstream(uint64_t bsVa, uint32_t bsSize) {
        const size_t s = beginPkg(kCmdBitstream);
        push(kBitstreamModeLinear);
        push(static_cast<uint32_t>(bsVa >> 32));
        push(static_cast<uint32_t>(bsVa & 0xFFFFFFFFu));
        push(bsSize);
        push(0u);  // data_offset
        endPkg(s);
    }

    void emitFeedback(uint64_t fbVa) {
        const size_t s = beginPkg(kCmdFeedback);
        push(kFeedbackModeLinear);
        push(static_cast<uint32_t>(fbVa >> 32));
        push(static_cast<uint32_t>(fbVa & 0xFFFFFFFFu));
        push(16u);
        push(kFeedbackPartitionBytes);
        endPkg(s);
    }

    void emitIntraRefreshOff() {
        const size_t s = beginPkg(kCmdIntraRefresh);
        push(0u);
        push(0u);
        push(0u);
        endPkg(s);
    }

    void emitQpMapOff() {
        const size_t s = beginPkg(kCmdQpMap);
        push(0u);
        push(0u);
        push(0u);
        push(0u);
        endPkg(s);
    }

    void emitInputFormat(bool tenBit) {
        const size_t s = beginPkg(kCmdInputFormat);
        push(kColorVolumeBt709);
        push(kColorSpaceYuv);
        push(0u);  // input color range (ignored by VCN)
        push(kChromaSubsampling420);
        push(kChromaLocationInterstitial);
        push(tenBit ? kColorBitDepth10 : kColorBitDepth8);
        push(tenBit ? kColorPackingP010 : kColorPackingNv12);
        endPkg(s);
    }

    void emitOutputFormatV4(bool fullRange, bool tenBit) {
        const size_t s = beginPkg(kCmdOutputFormat);
        push(kColorVolumeBt709);
        push(fullRange ? kColorRangeFull : kColorRangeStudio);
        push(kChromaLocationInterstitial);
        push(tenBit ? kColorBitDepth10 : kColorBitDepth8);
        endPkg(s);
    }

    const std::vector<uint32_t> &dwords() const { return buf_; }

private:
    std::vector<uint32_t> buf_;
    size_t sqSizeIdx_ = 0;
    size_t taskSizeIdx_ = 0;
    uint32_t totalTaskSize_ = 0;
};

}  // namespace

bool planEncodeMemory(const EncodeConfig &cfg, EncodeMemoryPlan &plan) {
    if (cfg.codec != Codec::H264 && cfg.codec != Codec::Hevc)
        return false;
    if (cfg.bitDepth != 8u && cfg.bitDepth != 10u)
        return false;
    if (cfg.bitDepth == 10u && cfg.codec != Codec::Hevc)
        return false;  // VCN 4.0.2 hardware encode is 10-bit only for HEVC Main10
    if (cfg.width < kMinEncodeDim || cfg.height < kMinEncodeDim ||
        cfg.width > kMaxEncodeWidth || cfg.height > kMaxEncodeHeight ||
        (cfg.width & 1u) != 0 || (cfg.height & 1u) != 0)
        return false;

    const bool isHevc = (cfg.codec == Codec::Hevc);
    const bool tenBit = (cfg.bitDepth == 10u);
    plan = {};
    const uint32_t slotCount = std::min<uint32_t>(std::max<uint32_t>(cfg.pipelineDepth, 1u), 2u);
    plan.slotCount = slotCount;
    plan.alignedWidth = alignUp(cfg.width, isHevc ? 64u : 16u);
    plan.alignedHeight = alignUp(cfg.height, 16u);
    // VCN encode pitch is an element/sample pitch (Mesa radv_video_enc passes surf_pitch);
    // P010 rows carry 16-bit samples so the byte stride is twice the element pitch.
    plan.inputPitch = alignUp(plan.alignedWidth, kEncAlignment);
    plan.inputRowBytes = plan.inputPitch * (tenBit ? 2u : 1u);
    plan.inputLumaSize = alignUp(plan.inputRowBytes * plan.alignedHeight, kEncAlignment);
    plan.inputChromaSize = alignUp(plan.inputRowBytes * (plan.alignedHeight / 2u), kEncAlignment);

    // Match radv_video_enc.c dpb_image_sizes() verbatim, including the 10-bit x2 scaling.
    const uint32_t dpbAlignedW = alignUp(cfg.width, 64u);
    const uint32_t dpbAlignedH = alignUp(cfg.height, 64u);
    const uint32_t dpbH = std::max(256u, dpbAlignedH);
    plan.dpbPitch = alignUp(dpbAlignedW, kEncAlignment);
    plan.dpbLumaSize = alignUp(plan.dpbPitch * dpbH, kEncAlignment);
    plan.dpbChromaSize = alignUp(plan.dpbLumaSize / 2u, kEncAlignment);
    if (tenBit) {
        plan.dpbLumaSize *= 2u;
        plan.dpbChromaSize *= 2u;
    }
    plan.collocBytes = isHevc ? 0u : ((alignUp(dpbAlignedW / 16u, 64u) / 2u) * (dpbAlignedH / 16u));
    plan.dpbSlot0Offset = alignUp(plan.collocBytes, kEncAlignment);
    plan.dpbSlots = 2u;
    plan.dpbTotalBytes =
        plan.dpbSlot0Offset + plan.dpbSlots * (plan.dpbLumaSize + plan.dpbChromaSize);

    // Proportional bitstream buffer so low resolutions fit cleanly inside kernel ctxArenaBytes
    // (capped at PHXN_VCN_MAX_DPB=16 frames) while 1080p gets 4 MiB and 4K gets 8 MiB.
    const uint64_t lumaPixels = static_cast<uint64_t>(cfg.width) * cfg.height;
    if (lumaPixels > 1920ull * 1088ull)
        plan.bitstreamBytes = 8u << 20;
    else if (lumaPixels > 1280ull * 720ull)
        plan.bitstreamBytes = 4u << 20;
    else if (lumaPixels > 640ull * 480ull)
        plan.bitstreamBytes = 1u << 20;
    else
        plan.bitstreamBytes = 256u << 10;
    plan.sessionCtxBytes = kSessionContextSize;
    plan.feedbackBytes = 4096u;
    plan.totalBytes = static_cast<uint64_t>(plan.sessionCtxBytes) + plan.dpbTotalBytes +
                      static_cast<uint64_t>(slotCount) *
                          (plan.inputLumaSize + plan.inputChromaSize + plan.bitstreamBytes +
                           plan.feedbackBytes);
    return true;
}

void convertBgraToNv12WithMatrix(const uint8_t *bgra, uint32_t bgraStride, uint32_t width,
                                 uint32_t height, uint32_t alignedWidth, uint32_t alignedHeight,
                                 bool fullRange, uint32_t matrixCoeffs, uint8_t *dstY,
                                 uint32_t dstYStride, uint8_t *dstUV, uint32_t dstUVStride) {
    // Destination row strides may exceed the aligned coded width (VCN input pitch is 256B-aligned,
    // e.g. 1728 -> 1792 and 1920 -> 2048). Every byte of each destination row must be initialized
    // by edge replication; otherwise VCN border prediction can read poisoned/uninitialized padding.
    (void)alignedWidth;
    // Integer fixed-point coefficients (>> 8). Every UV row sums to 0 so pure gray stays 128.
    // Video range: Y in [16..235], UV in [16..240]
    // Full range:  Y in [0..255],  UV in [0..255]
    struct YuvCoeffs {
        int32_t yr, yg, yb;
        int32_t ur, ug, ub;
        int32_t vr, vg, vb;
    };
    const bool isBt601 = (matrixCoeffs == 5u || matrixCoeffs == 6u);
    const bool isBt2020 = (matrixCoeffs == 9u || matrixCoeffs == 10u);
    const YuvCoeffs c =
        isBt601
            ? (fullRange ? YuvCoeffs{77, 150, 29, -43, -85, 128, 128, -107, -21}
                         : YuvCoeffs{66, 129, 25, -38, -74, 112, 112, -94, -18})
            : (isBt2020
                   ? (fullRange ? YuvCoeffs{67, 174, 15, -36, -92, 128, 128, -118, -10}
                                : YuvCoeffs{58, 149, 13, -31, -81, 112, 112, -103, -9})
                   : (fullRange ? YuvCoeffs{54, 183, 18, -29, -99, 128, 128, -116, -12}
                                : YuvCoeffs{47, 157, 16, -26, -86, 112, 112, -102, -10}));
    const int32_t yr = c.yr, yg = c.yg, yb = c.yb;
    const int32_t yOff = fullRange ? 0 : 16;
    const int32_t ur = c.ur, ug = c.ug, ub = c.ub;
    const int32_t vr = c.vr, vg = c.vg, vb = c.vb;

#if defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i cY = _mm_set_epi16(0, static_cast<int16_t>(yr), static_cast<int16_t>(yg),
                                     static_cast<int16_t>(yb), 0, static_cast<int16_t>(yr),
                                     static_cast<int16_t>(yg), static_cast<int16_t>(yb));
    const __m128i cU = _mm_set_epi16(0, static_cast<int16_t>(ur), static_cast<int16_t>(ug),
                                     static_cast<int16_t>(ub), 0, static_cast<int16_t>(ur),
                                     static_cast<int16_t>(ug), static_cast<int16_t>(ub));
    const __m128i cV = _mm_set_epi16(0, static_cast<int16_t>(vr), static_cast<int16_t>(vg),
                                     static_cast<int16_t>(vb), 0, static_cast<int16_t>(vr),
                                     static_cast<int16_t>(vg), static_cast<int16_t>(vb));
    const __m128i k128 = _mm_set1_epi32(128);
    const __m128i kYOff = _mm_set1_epi32(yOff);
    const __m128i kTwo = _mm_set1_epi16(2);
#endif

    // Single-pass 2-row fused loop: reads each BGRA row exactly once (hot in L1) while emitting
    // two luma rows and one 2x2-averaged chroma row simultaneously.
    const uint32_t uvH = height / 2u;
    const uint32_t alignedUvH = alignedHeight / 2u;
    for (uint32_t cy = 0; cy < uvH; ++cy) {
        const uint8_t *r0 = bgra + static_cast<size_t>(cy * 2u) * bgraStride;
        const uint8_t *r1 = bgra + static_cast<size_t>(cy * 2u + 1u) * bgraStride;
        uint8_t *yRow0 = dstY + static_cast<size_t>(cy * 2u) * dstYStride;
        uint8_t *yRow1 = dstY + static_cast<size_t>(cy * 2u + 1u) * dstYStride;
        uint8_t *uvRow = dstUV + static_cast<size_t>(cy) * dstUVStride;
        uint32_t x = 0;
#if defined(__SSE2__)
        for (; x + 4u <= width; x += 4u) {
            const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + x * 4u));
            const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(r1 + x * 4u));
            const __m128i p0lo = _mm_unpacklo_epi8(p0, zero);
            const __m128i p0hi = _mm_unpackhi_epi8(p0, zero);
            const __m128i p1lo = _mm_unpacklo_epi8(p1, zero);
            const __m128i p1hi = _mm_unpackhi_epi8(p1, zero);

            // Luma row 0 (4 pixels)
            const __m128i y0m0 = _mm_madd_epi16(p0lo, cY);
            const __m128i y0m1 = _mm_madd_epi16(p0hi, cY);
            const __m128i y0bg = _mm_castps_si128(_mm_shuffle_ps(
                _mm_castsi128_ps(y0m0), _mm_castsi128_ps(y0m1), _MM_SHUFFLE(2, 0, 2, 0)));
            const __m128i y0rr = _mm_castps_si128(_mm_shuffle_ps(
                _mm_castsi128_ps(y0m0), _mm_castsi128_ps(y0m1), _MM_SHUFFLE(3, 1, 3, 1)));
            const __m128i y0s = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(y0bg, y0rr), k128), 8), kYOff);
            const uint32_t y0p = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packs_epi32(y0s, y0s), zero)));
            memcpy(yRow0 + x, &y0p, sizeof(y0p));

            // Luma row 1 (4 pixels)
            const __m128i y1m0 = _mm_madd_epi16(p1lo, cY);
            const __m128i y1m1 = _mm_madd_epi16(p1hi, cY);
            const __m128i y1bg = _mm_castps_si128(_mm_shuffle_ps(
                _mm_castsi128_ps(y1m0), _mm_castsi128_ps(y1m1), _MM_SHUFFLE(2, 0, 2, 0)));
            const __m128i y1rr = _mm_castps_si128(_mm_shuffle_ps(
                _mm_castsi128_ps(y1m0), _mm_castsi128_ps(y1m1), _MM_SHUFFLE(3, 1, 3, 1)));
            const __m128i y1s = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(y1bg, y1rr), k128), 8), kYOff);
            const uint32_t y1p = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packs_epi32(y1s, y1s), zero)));
            memcpy(yRow1 + x, &y1p, sizeof(y1p));

            // Chroma 2x2 average (2 interleaved UV pairs) reusing unpacked p0/p1
            const __m128i sum0 = _mm_add_epi16(p0lo, p1lo);
            const __m128i sum1 = _mm_add_epi16(p0hi, p1hi);
            const __m128i s01 = _mm_add_epi16(_mm_add_epi16(sum0, _mm_srli_si128(sum0, 8)), kTwo);
            const __m128i s23 = _mm_add_epi16(_mm_add_epi16(sum1, _mm_srli_si128(sum1, 8)), kTwo);
            const __m128i avg = _mm_srli_epi16(_mm_unpacklo_epi64(s01, s23), 2);
            const __m128i mU = _mm_madd_epi16(avg, cU);
            const __m128i mV = _mm_madd_epi16(avg, cV);
            const __m128i bgUV = _mm_castps_si128(_mm_shuffle_ps(
                _mm_castsi128_ps(mU), _mm_castsi128_ps(mV), _MM_SHUFFLE(2, 0, 2, 0)));
            const __m128i rrUV = _mm_castps_si128(_mm_shuffle_ps(
                _mm_castsi128_ps(mU), _mm_castsi128_ps(mV), _MM_SHUFFLE(3, 1, 3, 1)));
            // Lanes: [U0, U1, V0, V1] -> pack to 4 bytes then interleave low/high halves as [U0,V0,U1,V1]
            const __m128i uv32 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(bgUV, rrUV), k128), 8), k128);
            const __m128i uv8 = _mm_packus_epi16(_mm_packs_epi32(uv32, uv32), zero);
            const __m128i uvInter = _mm_unpacklo_epi8(uv8, _mm_srli_si128(uv8, 2));
            const uint32_t uvPacked = static_cast<uint32_t>(_mm_cvtsi128_si32(uvInter));
            memcpy(uvRow + x, &uvPacked, sizeof(uvPacked));
        }
#endif
        for (; x < width; x += 2u) {
            const uint32_t p0 = x * 4u;
            const uint32_t p1 = (x + 1u) * 4u;
            yRow0[x + 0u] = clampU8(((yr * r0[p0 + 2] + yg * r0[p0 + 1] + yb * r0[p0 + 0] + 128) >> 8) + yOff);
            yRow0[x + 1u] = clampU8(((yr * r0[p1 + 2] + yg * r0[p1 + 1] + yb * r0[p1 + 0] + 128) >> 8) + yOff);
            yRow1[x + 0u] = clampU8(((yr * r1[p0 + 2] + yg * r1[p0 + 1] + yb * r1[p0 + 0] + 128) >> 8) + yOff);
            yRow1[x + 1u] = clampU8(((yr * r1[p1 + 2] + yg * r1[p1 + 1] + yb * r1[p1 + 0] + 128) >> 8) + yOff);
            const int32_t b = (r0[p0 + 0] + r0[p1 + 0] + r1[p0 + 0] + r1[p1 + 0] + 2) >> 2;
            const int32_t g = (r0[p0 + 1] + r0[p1 + 1] + r1[p0 + 1] + r1[p1 + 1] + 2) >> 2;
            const int32_t r = (r0[p0 + 2] + r0[p1 + 2] + r1[p0 + 2] + r1[p1 + 2] + 2) >> 2;
            uvRow[x + 0u] = clampU8(((ur * r + ug * g + ub * b + 128) >> 8) + 128);
            uvRow[x + 1u] = clampU8(((vr * r + vg * g + vb * b + 128) >> 8) + 128);
        }
        if (dstYStride > width) {
            memset(yRow0 + width, yRow0[width - 1u], dstYStride - width);
            memset(yRow1 + width, yRow1[width - 1u], dstYStride - width);
        }
        for (uint32_t px = width; px < dstUVStride; px += 2u) {
            uvRow[px + 0u] = uvRow[width - 2u];
            uvRow[px + 1u] = uvRow[width - 1u];
        }
    }
    if ((height & 1u) != 0u) {
        const uint32_t y = height - 1u;
        const uint8_t *row = bgra + static_cast<size_t>(y) * bgraStride;
        uint8_t *yRow = dstY + static_cast<size_t>(y) * dstYStride;
        for (uint32_t x = 0; x < width; ++x)
            yRow[x] = clampU8(((yr * row[x * 4u + 2u] + yg * row[x * 4u + 1u] + yb * row[x * 4u + 0u] + 128) >> 8) + yOff);
        if (dstYStride > width)
            memset(yRow + width, yRow[width - 1u], dstYStride - width);
    }
    for (uint32_t y = height; y < alignedHeight; ++y) {
        memcpy(dstY + static_cast<size_t>(y) * dstYStride,
               dstY + static_cast<size_t>(height - 1u) * dstYStride, dstYStride);
    }
    for (uint32_t cy = uvH; cy < alignedUvH; ++cy) {
        memcpy(dstUV + static_cast<size_t>(cy) * dstUVStride,
               dstUV + static_cast<size_t>(uvH - 1u) * dstUVStride, dstUVStride);
    }
}

void convertBgraToNv12(const uint8_t *bgra, uint32_t bgraStride, uint32_t width, uint32_t height,
                       uint32_t alignedWidth, uint32_t alignedHeight, bool fullRange,
                       uint8_t *dstY, uint32_t dstYStride, uint8_t *dstUV, uint32_t dstUVStride) {
    convertBgraToNv12WithMatrix(bgra, bgraStride, width, height, alignedWidth, alignedHeight,
                                fullRange, 1u, dstY, dstYStride, dstUV, dstUVStride);
}

EncodeSession::~EncodeSession() { close(); }

int EncodeSession::waitSeq(uint32_t seq) {
    if (!transport_)
        return -EINVAL;
    const uint64_t startMs = transport_->nowMs();
    uint32_t attempt = 0;
    for (;;) {
        const int st = transport_->isComplete(seq);
        if (st == 1)
            return 0;
        if (st < 0) {
            faulted_ = true;
            return st;
        }
        const uint64_t elapsed = transport_->nowMs() - startMs;
        if (elapsed >= cfg_.waitTimeoutMs) {
            // Transport::waitBounded matches isComplete(): 1 = retired, 0 = still pending,
            // negative = device/transport error.
            const int wr = transport_->waitBounded(seq, cfg_.waitTimeoutMs);
            if (wr == 1)
                return 0;
            faulted_ = true;
            return (wr < 0) ? wr : -ETIMEDOUT;
        }
        transport_->pollYield(attempt++);
    }
}

int EncodeSession::submitAndWait(const std::vector<uint32_t> &ib) {
    if (!transport_ || ib.empty())
        return -EINVAL;
    uint32_t seq = 0;
    const int rc = transport_->submit(ib.data(), static_cast<uint32_t>(ib.size()), seq);
    if (rc != 0) {
        faulted_ = true;
        return rc;
    }
    return waitSeq(seq);
}

int EncodeSession::submitInitIb(bool includeSessionInit, bool includePreset) {
    const uint32_t fpsNum = cfg_.fpsNum ? cfg_.fpsNum : 30u;
    const uint32_t fpsDen = cfg_.fpsDen ? cfg_.fpsDen : 1u;
    const uint32_t targetBps = cfg_.bitrateBps ? cfg_.bitrateBps : 4000000u;
    const uint32_t peakBps =
        (cfg_.rateControl == RateControlMode::Cbr) ? targetBps : std::max(targetBps, cfg_.maxBitrateBps);
    const uint32_t vbvMs = cfg_.vbvBufferMs ? cfg_.vbvBufferMs : 1000u;
    const uint64_t vbvBitsRaw = (static_cast<uint64_t>(targetBps) * vbvMs) / 1000ull;
    const uint32_t vbvBits = static_cast<uint32_t>(
        std::min<uint64_t>(std::max<uint64_t>(vbvBitsRaw, 64000ull),
                           std::numeric_limits<uint32_t>::max()));
    const uint32_t qp = std::min(cfg_.qp, 51u);

    EncIbBuilder ib;
    ib.beginSq();
    ib.emitSessionInfo(sessionCtx_.va);
    ib.beginTaskInfo(++taskId_, false);

    if (includeSessionInit) {
        ib.emitOp(kOpInitialize);
        ib.emitSessionInit(cfg_.codec == Codec::Hevc ? kStandardHevc : kStandardH264,
                           plan_.alignedWidth, plan_.alignedHeight,
                           plan_.alignedWidth - cfg_.width, plan_.alignedHeight - cfg_.height);
        ib.emitQualityParams();
        ib.emitLatency(cfg_.lowLatency);
    }

    ib.emitRcSessionInit(rateControlMethodFor(cfg_.rateControl), 64u);
    ib.emitLayerControl(1u);
    ib.emitLayerSelect(0u);
    ib.emitRcLayerInit(targetBps, peakBps, fpsNum, fpsDen, vbvBits);
    ib.emitLayerSelect(0u);
    ib.emitRcPerPicEx(qp, cfg_.rateControl == RateControlMode::Cbr);
    ib.emitOp(kOpInitRc);
    ib.emitOp(kOpInitRcVbv);

    if (includePreset) {
        uint32_t presetOp = kOpSetBalanceMode;
        if (cfg_.preset == EncodePreset::Quality) {
            presetOp = kOpSetQualityMode;
        } else if (cfg_.preset == EncodePreset::Speed) {
            // Mesa radv_enc_op_preset: VCN4 HEVC defaults to BALANCE rather than SPEED.
            presetOp = (cfg_.codec == Codec::Hevc) ? kOpSetBalanceMode : kOpSetSpeedMode;
        }
        ib.emitOp(presetOp);
    }

    ib.finishTask();
    ib.endSq();
    return submitAndWait(ib.dwords());
}

int EncodeSession::open(Transport &transport, const EncodeConfig &config) {
    if (open_)
        return -EBUSY;
    if (!planEncodeMemory(config, plan_))
        return -EINVAL;

    cfg_ = config;
    cfg_.pipelineDepth = plan_.slotCount;
    if (cfg_.fpsNum == 0 || cfg_.fpsDen == 0) {
        cfg_.fpsNum = 30u;
        cfg_.fpsDen = 1u;
    }
    if (cfg_.h264ProfileIdc == 66u)
        cfg_.cabac = false;
    transport_ = &transport;
    faulted_ = false;
    taskId_ = 0;
    framesEncoded_ = 0;
    frameInGop_ = 0;
    frameNum_ = 0;
    idrPicId_ = 0;
    curRecSlot_ = 0;
    prevRefSlot_ = 0;
    prevPicType_ = kPicTypeI;
    prevPoc_ = 0;
    hasValidRef_ = false;

    // Build standard parameter sets matching every flag we program into VCN 4.0.
    ParamSetConfig psc{};
    psc.width = cfg_.width;
    psc.height = cfg_.height;
    psc.bitDepth = cfg_.bitDepth;
    psc.fpsNum = cfg_.fpsNum;
    psc.fpsDen = cfg_.fpsDen;
    psc.h264ProfileIdc = cfg_.h264ProfileIdc;
    psc.h264LevelIdc = chooseH264LevelIdc(cfg_.width, cfg_.height, ceilFps(cfg_.fpsNum, cfg_.fpsDen));
    psc.cabac = cfg_.cabac;
    psc.fullRange = cfg_.fullRange;
    psc.colorPrimaries = cfg_.colorPrimaries;
    psc.transferChars = cfg_.transferChars;
    psc.matrixCoeffs = cfg_.matrixCoeffs;

    vps_.clear();
    if (cfg_.codec == Codec::H264) {
        sps_ = buildH264Sps(psc);
        pps_ = buildH264Pps(psc);
    } else {
        vps_ = buildHevcVps(psc);
        sps_ = buildHevcSps(psc);
        pps_ = buildHevcPps();
    }

    sessionCtx_ = transport_->allocate(plan_.sessionCtxBytes, 4096u);
    dpb_ = transport_->allocate(plan_.dpbTotalBytes, 4096u);
    bool buffersValid = bufValid(sessionCtx_) && bufValid(dpb_);
    for (uint32_t i = 0; buffersValid && i < plan_.slotCount; ++i) {
        slots_[i].input = transport_->allocate(plan_.inputLumaSize + plan_.inputChromaSize, 4096u);
        slots_[i].bitstream = transport_->allocate(plan_.bitstreamBytes, 4096u);
        slots_[i].feedback = transport_->allocate(plan_.feedbackBytes, 4096u);
        buffersValid = bufValid(slots_[i].input) && bufValid(slots_[i].bitstream) &&
                       bufValid(slots_[i].feedback);
        if (buffersValid) {
            memset(slots_[i].feedback.cpu, 0, slots_[i].feedback.size);
            transport_->flushCpuWrites(slots_[i].feedback, 0, slots_[i].feedback.size);
        }
    }

    if (!buffersValid) {
        close();
        return -ENOMEM;
    }

    memset(sessionCtx_.cpu, 0, sessionCtx_.size);
    transport_->flushCpuWrites(sessionCtx_, 0, sessionCtx_.size);

    const int rc = submitInitIb(true, true);
    if (rc != 0) {
        close();
        return rc;
    }

    open_ = true;
    return 0;
}

void EncodeSession::close() {
    for (uint32_t i = 0; i < kMaxPipeSlots; ++i) {
        if (slots_[i].inFlight) {
            if (transport_ && !faulted_)
                (void)waitSeq(slots_[i].seq);
            slots_[i].inFlight = false;
        }
    }
    if (transport_) {
        if (open_ && !faulted_ && bufValid(sessionCtx_)) {
            EncIbBuilder ib;
            ib.beginSq();
            ib.emitSessionInfo(sessionCtx_.va);
            ib.beginTaskInfo(++taskId_, false);
            ib.emitOp(kOpCloseSession);
            ib.finishTask();
            ib.endSq();
            (void)submitAndWait(ib.dwords());
        }
        for (uint32_t i = 0; i < kMaxPipeSlots; ++i) {
            if (bufValid(slots_[i].feedback))
                transport_->release(slots_[i].feedback);
            if (bufValid(slots_[i].bitstream))
                transport_->release(slots_[i].bitstream);
            if (bufValid(slots_[i].input))
                transport_->release(slots_[i].input);
            slots_[i] = {};
        }
        if (bufValid(dpb_))
            transport_->release(dpb_);
        if (bufValid(sessionCtx_))
            transport_->release(sessionCtx_);
    }
    dpb_ = {};
    sessionCtx_ = {};
    transport_ = nullptr;
    open_ = false;
    faulted_ = false;
}

void EncodeSession::copyInputFrame(const EncodeFrameInput &in, const Transport::Buffer &dstInput) {
    uint8_t *dstY = dstInput.cpu;
    uint8_t *dstUV = dstInput.cpu + plan_.inputLumaSize;
    if (in.format == EncodePixelFormat::Bgra32) {
        convertBgraToNv12WithMatrix(in.plane0, in.stride0, cfg_.width, cfg_.height,
                                    plan_.alignedWidth, plan_.alignedHeight, cfg_.fullRange,
                                    cfg_.matrixCoeffs, dstY, plan_.inputPitch, dstUV,
                                    plan_.inputPitch);
        return;
    }

    if (in.format == EncodePixelFormat::P010) {
        // P010: 16-bit little-endian samples. Luma is width samples (width*2 bytes),
        // chroma is width interleaved U/V samples (width*2 bytes) over height/2 rows.
        const uint32_t lumaRowBytes = cfg_.width * 2u;
        const uint32_t lumaAlignedRowBytes = plan_.inputRowBytes;
        for (uint32_t y = 0; y < cfg_.height; ++y) {
            const uint8_t *src = in.plane0 + static_cast<size_t>(y) * in.stride0;
            uint8_t *dst = dstY + static_cast<size_t>(y) * lumaAlignedRowBytes;
            memcpy(dst, src, lumaRowBytes);
            for (uint32_t bx = lumaRowBytes; bx < lumaAlignedRowBytes; bx += 2u) {
                dst[bx + 0u] = dst[lumaRowBytes - 2u];
                dst[bx + 1u] = dst[lumaRowBytes - 1u];
            }
        }
        for (uint32_t y = cfg_.height; y < plan_.alignedHeight; ++y) {
            memcpy(dstY + static_cast<size_t>(y) * lumaAlignedRowBytes,
                   dstY + static_cast<size_t>(cfg_.height - 1u) * lumaAlignedRowBytes,
                   lumaAlignedRowBytes);
        }

        const uint32_t uvH = cfg_.height / 2u;
        const uint32_t alignedUvH = plan_.alignedHeight / 2u;
        for (uint32_t cy = 0; cy < uvH; ++cy) {
            const uint8_t *src = in.plane1 + static_cast<size_t>(cy) * in.stride1;
            uint8_t *dst = dstUV + static_cast<size_t>(cy) * lumaAlignedRowBytes;
            memcpy(dst, src, lumaRowBytes);
            for (uint32_t bx = lumaRowBytes; bx < lumaAlignedRowBytes; bx += 4u) {
                // Replicate the last U/V sample pair (4 bytes) into the aligned right margin.
                dst[bx + 0u] = dst[lumaRowBytes - 4u];
                dst[bx + 1u] = dst[lumaRowBytes - 3u];
                dst[bx + 2u] = dst[lumaRowBytes - 2u];
                dst[bx + 3u] = dst[lumaRowBytes - 1u];
            }
        }
        for (uint32_t cy = uvH; cy < alignedUvH; ++cy) {
            memcpy(dstUV + static_cast<size_t>(cy) * lumaAlignedRowBytes,
                   dstUV + static_cast<size_t>(uvH - 1u) * lumaAlignedRowBytes,
                   lumaAlignedRowBytes);
        }
        return;
    }

    // NV12 linear copy with right/bottom edge replication through the full VCN row stride.
    // inputRowBytes equals inputPitch for 8-bit NV12 and can exceed alignedWidth (1728->1792,
    // 1920->2048); all padding bytes must be deterministic edge samples, not uninitialized memory.
    const uint32_t rowBytes = plan_.inputRowBytes;
    for (uint32_t y = 0; y < cfg_.height; ++y) {
        const uint8_t *src = in.plane0 + static_cast<size_t>(y) * in.stride0;
        uint8_t *dst = dstY + static_cast<size_t>(y) * rowBytes;
        memcpy(dst, src, cfg_.width);
        if (rowBytes > cfg_.width)
            memset(dst + cfg_.width, dst[cfg_.width - 1u], rowBytes - cfg_.width);
    }
    for (uint32_t y = cfg_.height; y < plan_.alignedHeight; ++y) {
        memcpy(dstY + static_cast<size_t>(y) * rowBytes,
               dstY + static_cast<size_t>(cfg_.height - 1u) * rowBytes, rowBytes);
    }

    const uint32_t uvH = cfg_.height / 2u;
    const uint32_t alignedUvH = plan_.alignedHeight / 2u;
    for (uint32_t cy = 0; cy < uvH; ++cy) {
        const uint8_t *src = in.plane1 + static_cast<size_t>(cy) * in.stride1;
        uint8_t *dst = dstUV + static_cast<size_t>(cy) * rowBytes;
        memcpy(dst, src, cfg_.width);
        for (uint32_t cx = cfg_.width; cx < rowBytes; cx += 2u) {
            dst[cx + 0u] = dst[cfg_.width - 2u];
            dst[cx + 1u] = dst[cfg_.width - 1u];
        }
    }
    for (uint32_t cy = uvH; cy < alignedUvH; ++cy) {
        memcpy(dstUV + static_cast<size_t>(cy) * rowBytes,
               dstUV + static_cast<size_t>(uvH - 1u) * rowBytes, rowBytes);
    }
}

int EncodeSession::reconfigureRateControl(uint32_t bitrateBps, uint32_t maxBitrateBps,
                                          RateControlMode mode) {
    if (!open_ || faulted_)
        return -EINVAL;
    if (pendingFrames() != 0)
        return -EBUSY;
    const EncodeConfig old = cfg_;
    cfg_.bitrateBps = bitrateBps;
    cfg_.maxBitrateBps = maxBitrateBps;
    cfg_.rateControl = mode;
    const int rc = submitInitIb(false, false);
    if (rc != 0)
        cfg_ = old;
    return rc;
}

int EncodeSession::reconfigureRateControl(uint32_t bitrateBps, uint32_t maxBitrateBps,
                                          RateControlMode mode, uint32_t vbvBufferMs,
                                          uint32_t fpsNum, uint32_t fpsDen) {
    if (!open_ || faulted_)
        return -EINVAL;
    if (pendingFrames() != 0)
        return -EBUSY;
    const EncodeConfig old = cfg_;
    cfg_.bitrateBps = bitrateBps;
    cfg_.maxBitrateBps = maxBitrateBps;
    cfg_.rateControl = mode;
    cfg_.vbvBufferMs = vbvBufferMs;
    cfg_.fpsNum = fpsNum ? fpsNum : 30u;
    cfg_.fpsDen = fpsDen ? fpsDen : 1u;
    const int rc = submitInitIb(false, false);
    if (rc != 0)
        cfg_ = old;
    return rc;
}

int EncodeSession::submitFrame(const EncodeFrameInput &in, uint32_t &slotOut) {
    if (!open_ || faulted_ || !in.plane0)
        return -EINVAL;
    uint32_t slot = 0;
    for (; slot < plan_.slotCount; ++slot) {
        if (!slots_[slot].inFlight)
            break;
    }
    if (slot == plan_.slotCount)
        return -EAGAIN;
    PipeSlot &s = slots_[slot];
    if (cfg_.bitDepth == 10u) {
        if (in.format != EncodePixelFormat::P010 || !in.plane1)
            return -EINVAL;
        const uint32_t minRowBytes = cfg_.width * 2u;
        if (in.stride0 < minRowBytes || in.stride1 < minRowBytes)
            return -EINVAL;
    } else {
        if (in.format == EncodePixelFormat::P010)
            return -EINVAL;
        if (in.format == EncodePixelFormat::Nv12) {
            if (!in.plane1 || in.stride0 < cfg_.width || in.stride1 < cfg_.width)
                return -EINVAL;
        } else if (in.format == EncodePixelFormat::Bgra32) {
            if (in.stride0 < cfg_.width * 4u)
                return -EINVAL;
        }
    }

    bool directUploadUsed = false;
    const bool directEligible = transport_->supportsDirectUpload() &&
                                (in.format == EncodePixelFormat::Nv12 ||
                                 in.format == EncodePixelFormat::P010) &&
                                cfg_.width == plan_.alignedWidth &&
                                cfg_.height == plan_.alignedHeight &&
                                in.stride0 == plan_.inputRowBytes &&
                                in.stride1 == plan_.inputRowBytes &&
                                in.plane0Bytes >= plan_.inputLumaSize &&
                                in.plane1Bytes >= plan_.inputChromaSize;
    Transport::DirectUploadSource directSource{};
    if (directEligible) {
        directSource.luma = in.plane0;
        directSource.lumaBytes = plan_.inputLumaSize;
        directSource.chroma = in.plane1;
        directSource.chromaOffsetInSurface = plan_.inputLumaSize;
        directSource.chromaBytes = plan_.inputChromaSize;
        directSource.contiguous = (in.plane1 == in.plane0 + plan_.inputLumaSize);
        transport_->armDirectUpload(&directSource);
        transport_->flushCpuWrites(s.input, 0, plan_.inputLumaSize + plan_.inputChromaSize);
        transport_->clearDirectUpload();
        directUploadUsed = directSource.consumed;
    }
    if (!directUploadUsed) {
        copyInputFrame(in, s.input);
        transport_->flushCpuWrites(s.input, 0, plan_.inputLumaSize + plan_.inputChromaSize);
    }

    // Clear feedback buffer before submission.
    memset(s.feedback.cpu, 0, kFeedbackPartitionBytes);
    transport_->flushCpuWrites(s.feedback, 0, kFeedbackPartitionBytes);

    const bool isIdr = !hasValidRef_ || in.forceKeyFrame ||
                       (cfg_.gopLength > 0 && frameInGop_ >= cfg_.gopLength);
    const uint32_t nextFrameInGop = isIdr ? 0u : frameInGop_;
    const uint32_t nextFrameNum = isIdr ? 0u : frameNum_;
    const uint32_t recIdx = isIdr ? 0u : curRecSlot_;
    const uint32_t poc = (cfg_.codec == Codec::H264) ? (nextFrameInGop * 2u) : nextFrameInGop;
    const uint32_t picType = isIdr ? kPicTypeI : kPicTypeP;
    const uint32_t refIdx = isIdr ? 0xFFFFFFFFu : prevRefSlot_;

    const uint64_t lumaVa = s.input.va;
    const uint64_t chromaVa = s.input.va + plan_.inputLumaSize;

    EncIbBuilder ib;
    ib.beginSq();
    ib.emitSessionInfo(sessionCtx_.va);
    ib.beginTaskInfo(++taskId_, true);
    ib.emitSessionInit(cfg_.codec == Codec::Hevc ? kStandardHevc : kStandardH264,
                       plan_.alignedWidth, plan_.alignedHeight,
                       plan_.alignedWidth - cfg_.width, plan_.alignedHeight - cfg_.height);

    if (cfg_.rateControl == RateControlMode::ConstantQp) {
        ib.emitLayerSelect(0u);
        ib.emitRcPerPicEx(std::min(cfg_.qp, 51u), false);
    }

    if (cfg_.codec == Codec::H264) {
        const uint32_t levelIdc =
            chooseH264LevelIdc(cfg_.width, cfg_.height, ceilFps(cfg_.fpsNum, cfg_.fpsDen));
        ib.emitH264SliceControl(plan_.alignedWidth, plan_.alignedHeight);
        ib.emitH264SpecMisc(cfg_.h264ProfileIdc, levelIdc, cfg_.cabac);
        ib.emitH264Deblocking();
        ib.emitH264SliceHeader(isIdr, nextFrameNum, idrPicId_, poc, cfg_.cabac);
        ib.emitLayerSelect(0u);
        ib.emitEncParams(picType, plan_.bitstreamBytes, lumaVa, chromaVa, plan_.inputPitch, refIdx,
                         recIdx);
        ib.emitH264EncParamsV4(poc, !isIdr, prevPicType_, prevPoc_);
    } else {
        ib.emitHevcSliceControl(plan_.alignedWidth, plan_.alignedHeight);
        ib.emitHevcSpecMisc();
        ib.emitHevcDeblocking();
        ib.emitHevcSliceHeader(isIdr, poc);
        ib.emitLayerSelect(0u);
        ib.emitEncParams(picType, plan_.bitstreamBytes, lumaVa, chromaVa, plan_.inputPitch, refIdx,
                         recIdx);
    }

    const bool tenBit = (cfg_.bitDepth == 10u);
    ib.emitCtxV4(dpb_.va, plan_, cfg_.codec == Codec::H264, tenBit);
    ib.emitBitstream(s.bitstream.va, plan_.bitstreamBytes);
    ib.emitFeedback(s.feedback.va);
    ib.emitIntraRefreshOff();
    ib.emitQpMapOff();
    ib.emitInputFormat(tenBit);
    ib.emitOutputFormatV4(cfg_.fullRange, tenBit);
    ib.emitOp(kOpEncode);
    ib.finishTask();
    ib.endSq();

    uint32_t seq = 0;
    const int rc = transport_->submit(ib.dwords().data(), static_cast<uint32_t>(ib.dwords().size()), seq);
    if (rc != 0) {
        faulted_ = true;
        return rc;
    }
    s.inFlight = true;
    s.seq = seq;
    s.isIdr = isIdr;
    s.frameIndex = framesEncoded_;
    s.poc = poc;
    s.directUploadUsed = directUploadUsed;
    prevRefSlot_ = recIdx;
    prevPicType_ = picType;
    prevPoc_ = poc;
    hasValidRef_ = true;
    curRecSlot_ = (recIdx + 1u) % plan_.dpbSlots;
    framesEncoded_++;
    frameInGop_ = nextFrameInGop + 1u;
    frameNum_ = (nextFrameNum + 1u) & 0xFFu;
    if (isIdr)
        idrPicId_ = (idrPicId_ + 1u) & 0xFFFFu;
    slotOut = slot;
    return 0;
}

int EncodeSession::collectFrame(uint32_t slot, EncodeFrameOutput &out) {
    out = {};
    if (!open_ || slot >= plan_.slotCount || !slots_[slot].inFlight)
        return -EINVAL;
    PipeSlot &s = slots_[slot];
    const int rc = waitSeq(s.seq);
    s.inFlight = false;
    if (rc != 0)
        return rc;
    const int fbRc = transport_->readback(s.feedback, 0, kFeedbackPartitionBytes);
    if (fbRc != 0) {
        faulted_ = true;
        return fbRc;
    }
    uint32_t fb[kFeedbackPartitionDwords] = {};
    memcpy(fb, s.feedback.cpu, kFeedbackPartitionBytes);
    const uint32_t bsOffset = fb[kFeedbackBsOffsetIdx];
    const uint32_t rawSize = fb[kFeedbackBsSizeIdx];
    const uint32_t padSize = fb[kFeedbackBsPadIdx];
    const uint32_t bsBytes = (rawSize >= padSize) ? (rawSize - padSize) : 0u;
    if (bsBytes == 0 || bsOffset > plan_.bitstreamBytes || bsBytes > plan_.bitstreamBytes - bsOffset)
        return -EIO;
    const int bsRc = transport_->readback(s.bitstream, bsOffset, bsBytes);
    if (bsRc != 0) {
        faulted_ = true;
        return bsRc;
    }
    out.annexB.assign(s.bitstream.cpu + bsOffset, s.bitstream.cpu + bsOffset + bsBytes);
    out.isIdr = s.isIdr;
    out.frameIndex = s.frameIndex;
    out.poc = s.poc;
    out.feedbackStatus = fb[kFeedbackStatusIdx];
    out.directUploadUsed = s.directUploadUsed;
    return 0;
}

int EncodeSession::encodeFrame(const EncodeFrameInput &in, EncodeFrameOutput &out) {
    uint32_t slot = 0;
    const int rc = submitFrame(in, slot);
    if (rc != 0)
        return rc;
    return collectFrame(slot, out);
}

uint32_t EncodeSession::pendingFrames() const {
    uint32_t count = 0;
    for (uint32_t i = 0; i < plan_.slotCount; ++i)
        count += slots_[i].inFlight ? 1u : 0u;
    return count;
}

}  // namespace phx_vcn
