//
//  phx_vcn_enc_msg.h — VCN 4.0.x (Phoenix VCN 4.0.2) unified-queue RENCODE constants, opcodes,
//  feedback layout, and spec-compliant H.264/HEVC parameter-set & slice-header bitstream helpers.
//
//  Provenance:
//    - Constants and command IDs transcribed from Mesa src/amd/common/ac_vcn_enc.h,
//      src/amd/common/ac_vcn_enc.c, src/amd/common/ac_vcn.h, and src/amd/vulkan/radv_video_enc.c
//      (MIT licensed, AMD / Red Hat).
//
//  Pure C++17 freestanding header; nothing here touches hardware or OS APIs.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <vector>

namespace phx_vcn_enc {

// ---- Unified-queue SQ engine info (Mesa ac_vcn.h) ----
constexpr uint32_t kEngineInfo = 0x30000001u;         // RADEON_VCN_ENGINE_INFO
constexpr uint32_t kEngineInfoSize = 0x00000010u;     // RADEON_VCN_ENGINE_INFO_SIZE
constexpr uint32_t kEngineTypeEncode = 0x00000002u;   // RADEON_VCN_ENGINE_TYPE_ENCODE

// ---- VCN 4.0 firmware interface version (Mesa radv_video_enc.c) ----
constexpr uint32_t kVcn4InterfaceMajor = 1u;
constexpr uint32_t kVcn4InterfaceMinor = 11u;
constexpr uint32_t kVcn4InterfaceVersion = (kVcn4InterfaceMajor << 16) | kVcn4InterfaceMinor;

// ---- VCN 4.0 IB opcodes (Mesa ac_vcn_enc.h) ----
constexpr uint32_t kOpInitialize = 0x01000001u;
constexpr uint32_t kOpCloseSession = 0x01000002u;
constexpr uint32_t kOpEncode = 0x01000003u;
constexpr uint32_t kOpInitRc = 0x01000004u;
constexpr uint32_t kOpInitRcVbv = 0x01000005u;
constexpr uint32_t kOpSetSpeedMode = 0x01000006u;
constexpr uint32_t kOpSetBalanceMode = 0x01000007u;
constexpr uint32_t kOpSetQualityMode = 0x01000008u;
constexpr uint32_t kOpSetHighQualityMode = 0x01000009u;

// ---- VCN 4.0 IB parameter command IDs (Mesa ac_vcn_enc.c, version == VCN_4_0_0) ----
constexpr uint32_t kCmdSessionInfo = 0x00000001u;
constexpr uint32_t kCmdTaskInfo = 0x00000002u;
constexpr uint32_t kCmdSessionInit = 0x00000003u;
constexpr uint32_t kCmdLayerControl = 0x00000004u;
constexpr uint32_t kCmdLayerSelect = 0x00000005u;
constexpr uint32_t kCmdRcSessionInit = 0x00000006u;
constexpr uint32_t kCmdRcLayerInit = 0x00000007u;
constexpr uint32_t kCmdRcPerPic = 0x00000008u;
constexpr uint32_t kCmdQualityParams = 0x00000009u;
constexpr uint32_t kCmdDirectOutputNalu = 0x0000000au;  // RENCODE_V2_IB_PARAM_DIRECT_OUTPUT_NALU
constexpr uint32_t kCmdSliceHeader = 0x0000000bu;       // RENCODE_V2_IB_PARAM_SLICE_HEADER
constexpr uint32_t kCmdInputFormat = 0x0000000cu;       // RENCODE_V2_IB_PARAM_INPUT_FORMAT
constexpr uint32_t kCmdOutputFormat = 0x0000000du;      // RENCODE_V2_IB_PARAM_OUTPUT_FORMAT
constexpr uint32_t kCmdEncParams = 0x0000000fu;         // RENCODE_V2_IB_PARAM_ENCODE_PARAMS
constexpr uint32_t kCmdIntraRefresh = 0x00000010u;      // RENCODE_V2_IB_PARAM_INTRA_REFRESH
constexpr uint32_t kCmdCtx = 0x00000011u;               // RENCODE_V2_IB_PARAM_ENCODE_CONTEXT_BUFFER
constexpr uint32_t kCmdBitstream = 0x00000012u;         // RENCODE_V2_IB_PARAM_VIDEO_BITSTREAM_BUFFER
constexpr uint32_t kCmdQpMap = 0x00000014u;             // RENCODE_V2_IB_PARAM_QP_MAP
constexpr uint32_t kCmdFeedback = 0x00000015u;          // RENCODE_V2_IB_PARAM_FEEDBACK_BUFFER
constexpr uint32_t kCmdEncLatency = 0x00000018u;        // RENCODE_V2_IB_PARAM_ENCODE_LATENCY
constexpr uint32_t kCmdEncStatsV4 = 0x0000001au;        // RENCODE_V4_IB_PARAM_ENCODE_STATISTICS
constexpr uint32_t kCmdRcPerPicEx = 0x0000001du;        // RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE_EX

constexpr uint32_t kCmdHevcSliceControl = 0x00100001u;
constexpr uint32_t kCmdHevcSpecMisc = 0x00100002u;
constexpr uint32_t kCmdHevcDeblocking = 0x00100003u;

constexpr uint32_t kCmdH264SliceControl = 0x00200001u;
constexpr uint32_t kCmdH264SpecMisc = 0x00200002u;
constexpr uint32_t kCmdH264EncParams = 0x00200003u;
constexpr uint32_t kCmdH264Deblocking = 0x00200004u;

// ---- Standards, picture types, rate control, formats (Mesa ac_vcn_enc.h) ----
constexpr uint32_t kStandardHevc = 0u;
constexpr uint32_t kStandardH264 = 1u;

constexpr uint32_t kPicTypeB = 0u;
constexpr uint32_t kPicTypeP = 1u;
constexpr uint32_t kPicTypeI = 2u;

constexpr uint32_t kRcMethodNone = 0u;
constexpr uint32_t kRcMethodLatencyVbr = 1u;
constexpr uint32_t kRcMethodPeakVbr = 2u;
constexpr uint32_t kRcMethodCbr = 3u;
constexpr uint32_t kRcMethodQvbr = 4u;

constexpr uint32_t kH264SliceModeFixedMbs = 0u;
constexpr uint32_t kHevcSliceModeFixedCtbs = 0u;

constexpr uint32_t kInputSwizzleLinear = 0u;
constexpr uint32_t kRecSwizzle256BD = 2u;
constexpr uint32_t kRecSwizzle10BitVcn4 = 0x10000000u;

constexpr uint32_t kBitstreamModeLinear = 0u;
constexpr uint32_t kFeedbackModeLinear = 0u;

constexpr uint32_t kColorVolumeBt709 = 0u;
constexpr uint32_t kColorSpaceYuv = 0u;
constexpr uint32_t kColorRangeFull = 0u;
constexpr uint32_t kColorRangeStudio = 1u;
constexpr uint32_t kChromaSubsampling420 = 0u;
constexpr uint32_t kChromaLocationInterstitial = 0u;
constexpr uint32_t kColorBitDepth8 = 0u;
constexpr uint32_t kColorBitDepth10 = 1u;
constexpr uint32_t kColorPackingNv12 = 0u;
constexpr uint32_t kColorPackingP010 = 1u;

constexpr uint32_t kMaxReconstructedPictures = 34u;
constexpr uint32_t kSliceHeaderMaxDwords = 16u;
constexpr uint32_t kSliceHeaderMaxInstructions = 16u;
constexpr uint32_t kEncAlignment = 256u;
constexpr uint32_t kSessionContextSize = 128u * 1024u;

// ---- Slice header template instructions (Mesa ac_vcn_enc.h) ----
constexpr uint32_t kHdrInstEnd = 0x00000000u;
constexpr uint32_t kHdrInstCopy = 0x00000001u;
constexpr uint32_t kHevcHdrInstDependentSliceEnd = 0x00010000u;
constexpr uint32_t kHevcHdrInstFirstSlice = 0x00010001u;
constexpr uint32_t kHevcHdrInstSliceSegment = 0x00010002u;
constexpr uint32_t kHevcHdrInstSliceQpDelta = 0x00010003u;
constexpr uint32_t kHevcHdrInstSaoEnable = 0x00010004u;
constexpr uint32_t kHevcHdrInstLoopFilterAcrossSlices = 0x00010005u;
constexpr uint32_t kH264HdrInstFirstMb = 0x00020000u;
constexpr uint32_t kH264HdrInstSliceQpDelta = 0x00020001u;

// ---- Feedback buffer dword indices (Mesa radv_video.h & radv_query.c) ----
constexpr uint32_t kFeedbackPartitionDwords = 14u;
constexpr uint32_t kFeedbackPartitionBytes = kFeedbackPartitionDwords * 4u;
constexpr uint32_t kFeedbackStatusIdx = 1u;
constexpr uint32_t kFeedbackBsOffsetIdx = 5u;
constexpr uint32_t kFeedbackBsSizeIdx = 6u;
constexpr uint32_t kFeedbackBsPadIdx = 8u;

// ---- Mesa radv_enc_* big-endian-in-dword bitstream packer for slice header templates ----
struct SliceTemplatePacker {
    uint32_t words[kSliceHeaderMaxDwords] = {};
    uint32_t wordCount = 0;
    uint32_t shifter = 0;
    uint32_t bitsInShifter = 0;
    uint32_t bitsOutput = 0;
    uint32_t byteIndex = 0;
    uint32_t numZeros = 0;
    bool emulationPrevention = false;
    bool overflow = false;

    void reset() {
        wordCount = 0;
        shifter = 0;
        bitsInShifter = 0;
        bitsOutput = 0;
        byteIndex = 0;
        numZeros = 0;
        emulationPrevention = false;
        overflow = false;
        for (uint32_t &w : words)
            w = 0;
    }

    void setEmulationPrevention(bool enable) {
        if (enable != emulationPrevention) {
            emulationPrevention = enable;
            numZeros = 0;
        }
    }

    void outputByte(uint8_t byte) {
        if (wordCount >= kSliceHeaderMaxDwords) {
            overflow = true;
            return;
        }
        static constexpr uint32_t kShifts[4] = {24u, 16u, 8u, 0u};
        if (byteIndex == 0)
            words[wordCount] = 0;
        words[wordCount] |= static_cast<uint32_t>(byte) << kShifts[byteIndex];
        byteIndex++;
        if (byteIndex >= 4) {
            byteIndex = 0;
            wordCount++;
        }
    }

    void emitEmulationCheck(uint8_t byte) {
        if (emulationPrevention) {
            if (numZeros >= 2 && byte <= 0x03u) {
                outputByte(0x03u);
                bitsOutput += 8u;
                numZeros = 0;
            }
            numZeros = (byte == 0u) ? (numZeros + 1u) : 0u;
        }
    }

    void codeFixedBits(uint32_t value, uint32_t numBits) {
        while (numBits > 0) {
            const uint32_t mask = (numBits >= 32u) ? 0xFFFFFFFFu : ((1u << numBits) - 1u);
            uint32_t toPack = value & mask;
            const uint32_t room = 32u - bitsInShifter;
            const uint32_t take = (numBits > room) ? room : numBits;
            if (take < numBits)
                toPack >>= (numBits - take);
            shifter |= toPack << (32u - bitsInShifter - take);
            numBits -= take;
            bitsInShifter += take;
            while (bitsInShifter >= 8u) {
                const uint8_t b = static_cast<uint8_t>(shifter >> 24);
                shifter <<= 8u;
                emitEmulationCheck(b);
                outputByte(b);
                bitsInShifter -= 8u;
                bitsOutput += 8u;
            }
        }
    }

    void codeUe(uint32_t value) {
        uint32_t v = value + 1u;
        uint32_t bits = 0;
        while (v != 0) {
            v >>= 1u;
            bits++;
        }
        if (bits > 1u)
            codeFixedBits(0u, bits - 1u);
        codeFixedBits(value + 1u, bits);
    }

    void codeSe(int32_t value) {
        uint32_t mapped = 0;
        if (value > 0)
            mapped = static_cast<uint32_t>(value) * 2u - 1u;
        else if (value < 0)
            mapped = static_cast<uint32_t>(-value) * 2u;
        codeUe(mapped);
    }

    void flushHeaders() {
        if (bitsInShifter != 0) {
            const uint8_t b = static_cast<uint8_t>(shifter >> 24);
            emitEmulationCheck(b);
            outputByte(b);
            bitsOutput += bitsInShifter;
            shifter = 0;
            bitsInShifter = 0;
            numZeros = 0;
        }
        if (byteIndex > 0) {
            if (wordCount < kSliceHeaderMaxDwords)
                wordCount++;
            else
                overflow = true;
            byteIndex = 0;
        }
    }
};

// ---- Standard RBSP bit writer for H.264 SPS/PPS and HEVC VPS/SPS/PPS ----
class RbspBitWriter {
public:
    void writeBits(uint32_t value, uint32_t count) {
        for (uint32_t i = count; i > 0; --i) {
            cur_ = static_cast<uint8_t>((cur_ << 1) | ((value >> (i - 1u)) & 1u));
            bits_++;
            if (bits_ == 8u) {
                bytes_.push_back(cur_);
                cur_ = 0;
                bits_ = 0;
            }
        }
    }

    void writeBit(uint32_t bit) { writeBits(bit & 1u, 1u); }

    void writeUe(uint32_t value) {
        uint32_t v = value + 1u;
        uint32_t bits = 0;
        while (v != 0) {
            v >>= 1u;
            bits++;
        }
        if (bits > 1u)
            writeBits(0u, bits - 1u);
        writeBits(value + 1u, bits);
    }

    void writeSe(int32_t value) {
        uint32_t mapped = 0;
        if (value > 0)
            mapped = static_cast<uint32_t>(value) * 2u - 1u;
        else if (value < 0)
            mapped = static_cast<uint32_t>(-value) * 2u;
        writeUe(mapped);
    }

    void writeRbspTrailingBits() {
        writeBit(1u);
        while (bits_ != 0)
            writeBit(0u);
    }

    // Escapes RBSP (inserts 0x03 emulation prevention byte after 00 00 before 00..03) and prepends
    // the 1-byte (H.264) or 2-byte (HEVC) NAL header. Returns raw NALU without Annex-B start code.
    std::vector<uint8_t> finishNalu(const uint8_t *nalHeader, size_t nalHeaderLen) const {
        std::vector<uint8_t> out;
        out.reserve(nalHeaderLen + bytes_.size() + 8);
        for (size_t i = 0; i < nalHeaderLen; ++i)
            out.push_back(nalHeader[i]);
        uint32_t zeros = 0;
        for (uint8_t b : bytes_) {
            if (zeros >= 2u && b <= 0x03u) {
                out.push_back(0x03u);
                zeros = 0;
            }
            out.push_back(b);
            zeros = (b == 0u) ? (zeros + 1u) : 0u;
        }
        return out;
    }

private:
    std::vector<uint8_t> bytes_;
    uint8_t cur_ = 0;
    uint32_t bits_ = 0;
};

struct ParamSetConfig {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 30;
    uint32_t fpsDen = 1;
    uint32_t bitDepth = 8u;          // HEVC Main (8) or Main10 (10)
    uint32_t h264ProfileIdc = 100u;  // 66 Baseline, 77 Main, 100 High
    uint32_t h264LevelIdc = 41u;     // 41 = 4.1, 51 = 5.1
    bool cabac = true;
    bool fullRange = false;
    uint32_t colorPrimaries = 1u;    // 1 = BT.709
    uint32_t transferChars = 1u;     // 1 = BT.709
    uint32_t matrixCoeffs = 1u;      // 1 = BT.709
};

inline uint32_t ceilFps(uint32_t fpsNum, uint32_t fpsDen) {
    if (fpsNum == 0u)
        return 30u;
    if (fpsDen == 0u)
        return fpsNum;
    const uint64_t num = fpsNum;
    const uint64_t den = fpsDen;
    const uint64_t q = (num + den - 1ull) / den;
    return q > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(q);
}

inline uint32_t chooseH264LevelIdc(uint32_t width, uint32_t height, uint32_t fps) {
    const uint64_t mbs = static_cast<uint64_t>((width + 15u) / 16u) * ((height + 15u) / 16u);
    const uint64_t mbps = mbs * (fps ? fps : 30u);
    if (mbs <= 1620u && mbps <= 40500u)
        return 30u;
    if (mbs <= 3600u && mbps <= 108000u)
        return 31u;
    if (mbs <= 5120u && mbps <= 216000u)
        return 32u;
    if (mbs <= 8192u && mbps <= 245760u)
        return 41u;
    if (mbs <= 8704u && mbps <= 522240u)
        return 42u;
    if (mbs <= 22080u && mbps <= 589824u)
        return 50u;
    if (mbs <= 36864u && mbps <= 983040u)
        return 51u;
    return 52u;
}

inline uint32_t chooseHevcLevelIdc(uint32_t width, uint32_t height, uint32_t fps) {
    // HEVC general_level_idc = 30 * level (e.g., 120 = 4.0, 123 = 4.1, 150 = 5.0, 153 = 5.1).
    const uint64_t samples = static_cast<uint64_t>(width) * height;
    const uint64_t sps = samples * (fps ? fps : 30u);
    if (samples <= 983040u && sps <= 33423360u)
        return 93u;   // 3.1
    if (samples <= 2228224u && sps <= 66846720u)
        return 120u;  // 4.0
    if (samples <= 2228224u && sps <= 133693440u)
        return 123u;  // 4.1
    if (samples <= 8912896u && sps <= 267386880u)
        return 150u;  // 5.0
    return 153u;      // 5.1
}

// Builds a standard-compliant H.264 SPS NALU (without Annex-B start code) matching our VCN4
// encoder configuration (IPPP, 8-bit 4:2:0, POC type 0, 8-bit frame_num & POC lsb, 1 ref frame).
inline std::vector<uint8_t> buildH264Sps(const ParamSetConfig &cfg) {
    const uint32_t alignedW = (cfg.width + 15u) & ~15u;
    const uint32_t alignedH = (cfg.height + 15u) & ~15u;
    const uint32_t widthInMbs = alignedW / 16u;
    const uint32_t heightInMbs = alignedH / 16u;
    const uint32_t cropRight = (alignedW - cfg.width) / 2u;
    const uint32_t cropBottom = (alignedH - cfg.height) / 2u;
    const uint32_t profileIdc =
        (cfg.h264ProfileIdc == 66u || cfg.h264ProfileIdc == 77u) ? cfg.h264ProfileIdc : 100u;
    const uint32_t levelIdc =
        cfg.h264LevelIdc ? cfg.h264LevelIdc : chooseH264LevelIdc(cfg.width, cfg.height, ceilFps(cfg.fpsNum, cfg.fpsDen));

    RbspBitWriter bw;
    bw.writeBits(profileIdc, 8);
    // constraint_set0..5 + reserved 2 bits: Constrained Baseline when 66, Main constraint when 77.
    const uint32_t constraints = (profileIdc == 66u) ? 0xC0u : (profileIdc == 77u ? 0x40u : 0x00u);
    bw.writeBits(constraints, 8);
    bw.writeBits(levelIdc, 8);
    bw.writeUe(0u);  // seq_parameter_set_id

    if (profileIdc == 100u) {
        bw.writeUe(1u);  // chroma_format_idc = 1 (4:2:0)
        bw.writeUe(0u);  // bit_depth_luma_minus8 = 0
        bw.writeUe(0u);  // bit_depth_chroma_minus8 = 0
        bw.writeBit(0u); // qpprime_y_zero_transform_bypass_flag
        bw.writeBit(0u); // seq_scaling_matrix_present_flag
    }

    bw.writeUe(4u);  // log2_max_frame_num_minus4 = 4 (8-bit frame_num)
    bw.writeUe(0u);  // pic_order_cnt_type = 0
    bw.writeUe(4u);  // log2_max_pic_order_cnt_lsb_minus4 = 4 (8-bit POC lsb)
    bw.writeUe(1u);  // max_num_ref_frames = 1 (IPPP)
    bw.writeBit(0u); // gaps_in_frame_num_value_allowed_flag
    bw.writeUe(widthInMbs - 1u);
    bw.writeUe(heightInMbs - 1u);
    bw.writeBit(1u); // frame_mbs_only_flag = 1 (progressive)
    bw.writeBit(1u); // direct_8x8_inference_flag = 1

    if (cropRight != 0 || cropBottom != 0) {
        bw.writeBit(1u);  // frame_cropping_flag
        bw.writeUe(0u);
        bw.writeUe(cropRight);
        bw.writeUe(0u);
        bw.writeUe(cropBottom);
    } else {
        bw.writeBit(0u);
    }

    // VUI parameters: color range + H.273 color description + bitstream_restriction (0 reorder frames).
    bw.writeBit(1u);  // vui_parameters_present_flag
    bw.writeBit(0u);  // aspect_ratio_info_present_flag
    bw.writeBit(0u);  // overscan_info_present_flag
    bw.writeBit(1u);  // video_signal_type_present_flag
    bw.writeBits(5u, 3);  // video_format = unspecified
    bw.writeBit(cfg.fullRange ? 1u : 0u);
    bw.writeBit(1u);  // colour_description_present_flag
    bw.writeBits(cfg.colorPrimaries ? cfg.colorPrimaries : 1u, 8);
    bw.writeBits(cfg.transferChars ? cfg.transferChars : 1u, 8);
    bw.writeBits(cfg.matrixCoeffs ? cfg.matrixCoeffs : 1u, 8);
    bw.writeBit(0u);  // chroma_loc_info_present_flag
    bw.writeBit(0u);  // timing_info_present_flag
    bw.writeBit(0u);  // nal_hrd_parameters_present_flag
    bw.writeBit(0u);  // vcl_hrd_parameters_present_flag
    bw.writeBit(0u);  // pic_struct_present_flag
    bw.writeBit(1u);  // bitstream_restriction_flag
    bw.writeBit(1u);  // motion_vectors_over_pic_boundaries_flag
    bw.writeUe(0u);   // max_bytes_per_pic_denom
    bw.writeUe(0u);   // max_bits_per_mb_denom
    bw.writeUe(11u);  // log2_max_mv_length_horizontal
    bw.writeUe(11u);  // log2_max_mv_length_vertical
    bw.writeUe(0u);   // max_num_reorder_frames = 0 (IPPP)
    bw.writeUe(1u);   // max_dec_frame_buffering = 1
    bw.writeRbspTrailingBits();

    const uint8_t hdr[1] = {0x67u};  // nal_ref_idc=3, type=7 (SPS)
    return bw.finishNalu(hdr, 1);
}

// Builds a standard-compliant H.264 PPS NALU matching our VCN4 encoder configuration.
inline std::vector<uint8_t> buildH264Pps(const ParamSetConfig &cfg) {
    const bool useCabac = (cfg.h264ProfileIdc != 66u) && cfg.cabac;
    const bool highProfile = (cfg.h264ProfileIdc != 66u && cfg.h264ProfileIdc != 77u);
    RbspBitWriter bw;
    bw.writeUe(0u);  // pic_parameter_set_id
    bw.writeUe(0u);  // seq_parameter_set_id
    bw.writeBit(useCabac ? 1u : 0u);  // entropy_coding_mode_flag
    bw.writeBit(0u); // bottom_field_pic_order_in_frame_present_flag
    bw.writeUe(0u);  // num_slice_groups_minus1
    bw.writeUe(0u);  // num_ref_idx_l0_default_active_minus1 (1 ref)
    bw.writeUe(0u);  // num_ref_idx_l1_default_active_minus1
    bw.writeBit(0u); // weighted_pred_flag
    bw.writeBits(0u, 2); // weighted_bipred_idc = 0
    bw.writeSe(0);   // pic_init_qp_minus26
    bw.writeSe(0);   // pic_init_qs_minus26
    bw.writeSe(0);   // chroma_qp_index_offset
    bw.writeBit(1u); // deblocking_filter_control_present_flag = 1 (matches slice header!)
    bw.writeBit(0u); // constrained_intra_pred_flag
    bw.writeBit(0u); // redundant_pic_cnt_present_flag
    if (highProfile) {
        bw.writeBit(0u); // transform_8x8_mode_flag = 0 (matches VCN4 default)
        bw.writeBit(0u); // pic_scaling_matrix_present_flag
        bw.writeSe(0);   // second_chroma_qp_index_offset
    }
    bw.writeRbspTrailingBits();

    const uint8_t hdr[1] = {0x68u};  // nal_ref_idc=3, type=8 (PPS)
    return bw.finishNalu(hdr, 1);
}

inline void writeHevcProfileTierLevel(RbspBitWriter &bw, uint32_t levelIdc,
                                         uint32_t bitDepth = 8u) {
    const bool main10 = (bitDepth == 10u);
    const uint32_t profileIdc = main10 ? 2u : 1u;  // 2 = Main 10, 1 = Main
    bw.writeBits(0u, 2);  // general_profile_space
    bw.writeBit(0u);      // general_tier_flag (Main tier)
    bw.writeBits(profileIdc, 5);
    for (uint32_t i = 0; i < 32u; ++i) {
        // Main10 signals Main10 compatibility (bit 2) and Main compatibility (bit 1);
        // Main signals bit 1 only (matches radv/x265 Main + Main10 hvcC PTL flags).
        const bool compat = (i == profileIdc) || (main10 && i == 1u);
        bw.writeBit(compat ? 1u : 0u);
    }
    bw.writeBit(1u);      // general_progressive_source_flag
    bw.writeBit(0u);      // general_interlaced_source_flag
    bw.writeBit(1u);      // general_non_packed_constraint_flag
    bw.writeBit(1u);      // general_frame_only_constraint_flag
    bw.writeBits(0u, 32); // reserved_zero_44bits (hi 32)
    bw.writeBits(0u, 12); // reserved_zero_44bits (lo 12)
    bw.writeBits(levelIdc, 8);
}

// Builds a standard-compliant HEVC VPS NALU (type 32, without Annex-B start code).
inline std::vector<uint8_t> buildHevcVps(const ParamSetConfig &cfg) {
    const uint32_t fps = ceilFps(cfg.fpsNum, cfg.fpsDen);
    const uint32_t levelIdc = chooseHevcLevelIdc(cfg.width, cfg.height, fps);

    RbspBitWriter bw;
    bw.writeBits(0u, 4);    // vps_video_parameter_set_id
    bw.writeBit(1u);        // vps_base_layer_internal_flag
    bw.writeBit(1u);        // vps_base_layer_available_flag
    bw.writeBits(0u, 6);    // vps_max_layers_minus1
    bw.writeBits(0u, 3);    // vps_max_sub_layers_minus1 = 0
    bw.writeBit(1u);        // vps_temporal_id_nesting_flag
    bw.writeBits(0xFFFFu, 16);  // vps_reserved_0xffff_16bits
    writeHevcProfileTierLevel(bw, levelIdc, cfg.bitDepth);
    bw.writeBit(0u);        // vps_sub_layer_ordering_info_present_flag
    bw.writeUe(1u);         // vps_max_dec_pic_buffering_minus1[0] = 1 (2 DPB pics)
    bw.writeUe(0u);         // vps_max_num_reorder_pics[0] = 0
    bw.writeUe(0u);         // vps_max_latency_increase_plus1[0]
    bw.writeBits(0u, 6);    // vps_max_layer_id
    bw.writeUe(0u);         // vps_num_layer_sets_minus1
    bw.writeBit(0u);        // vps_timing_info_present_flag
    bw.writeBit(0u);        // vps_extension_flag
    bw.writeRbspTrailingBits();

    // HEVC 2-byte NAL header: F(0) | type(32 << 1) = 0x40, layer_id(0) | tid+1(1) = 0x01
    const uint8_t hdr[2] = {static_cast<uint8_t>(32u << 1), 0x01u};
    return bw.finishNalu(hdr, 2);
}

// Builds a standard-compliant HEVC SPS NALU (type 33) matching VCN4's HEVC encoder settings:
// 64x64 CTB, 8x8 min CB, 4x4 min TB, 32x32 max TB, AMP disabled, SAO disabled, strong intra
// smoothing enabled, aligned width to 64 and height to 16 (matching radv_enc_aligned_coded_extent).
inline std::vector<uint8_t> buildHevcSps(const ParamSetConfig &cfg) {
    const uint32_t fps = ceilFps(cfg.fpsNum, cfg.fpsDen);
    const uint32_t levelIdc = chooseHevcLevelIdc(cfg.width, cfg.height, fps);
    const uint32_t alignedW = (cfg.width + 63u) & ~63u;
    const uint32_t alignedH = (cfg.height + 15u) & ~15u;
    const uint32_t cropRight = (alignedW - cfg.width) / 2u;
    const uint32_t cropBottom = (alignedH - cfg.height) / 2u;

    RbspBitWriter bw;
    bw.writeBits(0u, 4);    // sps_video_parameter_set_id
    bw.writeBits(0u, 3);    // sps_max_sub_layers_minus1 = 0
    bw.writeBit(1u);        // sps_temporal_id_nesting_flag
    writeHevcProfileTierLevel(bw, levelIdc, cfg.bitDepth);
    bw.writeUe(0u);         // sps_seq_parameter_set_id
    bw.writeUe(1u);         // chroma_format_idc = 1 (4:2:0)
    bw.writeUe(alignedW);   // pic_width_in_luma_samples
    bw.writeUe(alignedH);   // pic_height_in_luma_samples
    if (cropRight != 0 || cropBottom != 0) {
        bw.writeBit(1u);    // conformance_window_flag
        bw.writeUe(0u);
        bw.writeUe(cropRight);
        bw.writeUe(0u);
        bw.writeUe(cropBottom);
    } else {
        bw.writeBit(0u);
    }
    const uint32_t bitDepthMinus8 = (cfg.bitDepth == 10u) ? 2u : 0u;
    bw.writeUe(bitDepthMinus8);  // bit_depth_luma_minus8 (0 = 8-bit, 2 = 10-bit)
    bw.writeUe(bitDepthMinus8);  // bit_depth_chroma_minus8
    bw.writeUe(4u);         // log2_max_pic_order_cnt_lsb_minus4 = 4 (8-bit POC)
    bw.writeBit(0u);        // sps_sub_layer_ordering_info_present_flag
    bw.writeUe(1u);         // sps_max_dec_pic_buffering_minus1[0] = 1
    bw.writeUe(0u);         // sps_max_num_reorder_pics[0] = 0
    bw.writeUe(0u);         // sps_max_latency_increase_plus1[0]
    bw.writeUe(0u);         // log2_min_luma_coding_block_size_minus3 = 0 (8x8)
    constexpr uint32_t log2CodingBlockDiff = 3u; // 8x8 to 64x64 CTB
    bw.writeUe(log2CodingBlockDiff);
    bw.writeUe(0u);         // log2_min_luma_transform_block_size_minus2 = 0 (4x4)
    bw.writeUe(3u);         // log2_diff_max_min_luma_transform_block_size = 3 (32x32)
    // VCN can split from a 64x64 CTB down to 4x4 transforms. A smaller
    // signalled depth changes which split flags the CABAC decoder reads.
    bw.writeUe(log2CodingBlockDiff + 1u); // max_transform_hierarchy_depth_inter
    bw.writeUe(log2CodingBlockDiff + 1u); // max_transform_hierarchy_depth_intra
    bw.writeBit(0u);        // scaling_list_enabled_flag
    bw.writeBit(0u);        // amp_enabled_flag = 0 (matches amp_disabled=1 in spec_misc)
    bw.writeBit(0u);        // sample_adaptive_offset_enabled_flag = 0 (matches disable_sao=1)
    bw.writeBit(0u);        // pcm_enabled_flag
    bw.writeUe(0u);         // num_short_term_ref_pic_sets = 0 (inline ST-RPS in slice header)
    bw.writeBit(0u);        // long_term_ref_pics_present_flag = 0
    bw.writeBit(0u);        // sps_temporal_mvp_enabled_flag = 0
    bw.writeBit(1u);        // strong_intra_smoothing_enabled_flag = 1

    // VUI parameters (H.273 color description + full/limited range)
    bw.writeBit(1u);        // vui_parameters_present_flag
    bw.writeBit(0u);        // aspect_ratio_info_present_flag
    bw.writeBit(0u);        // overscan_info_present_flag
    bw.writeBit(1u);        // video_signal_type_present_flag
    bw.writeBits(5u, 3);    // video_format = unspecified
    bw.writeBit(cfg.fullRange ? 1u : 0u);
    bw.writeBit(1u);        // colour_description_present_flag
    bw.writeBits(cfg.colorPrimaries ? cfg.colorPrimaries : 1u, 8);
    bw.writeBits(cfg.transferChars ? cfg.transferChars : 1u, 8);
    bw.writeBits(cfg.matrixCoeffs ? cfg.matrixCoeffs : 1u, 8);
    bw.writeBit(0u);        // chroma_loc_info_present_flag
    bw.writeBit(0u);        // neutral_chroma_indication_flag
    bw.writeBit(0u);        // field_seq_flag
    bw.writeBit(0u);        // frame_field_info_present_flag
    bw.writeBit(0u);        // default_display_window_flag
    bw.writeBit(0u);        // vui_timing_info_present_flag
    bw.writeBit(0u);        // bitstream_restriction_flag
    bw.writeBit(0u);        // sps_extension_present_flag
    bw.writeRbspTrailingBits();

    const uint8_t hdr[2] = {static_cast<uint8_t>(33u << 1), 0x01u};
    return bw.finishNalu(hdr, 2);
}

// Builds a standard-compliant HEVC PPS NALU (type 34) matching our VCN4 HEVC slice header.
inline std::vector<uint8_t> buildHevcPps() {
    RbspBitWriter bw;
    bw.writeUe(0u);         // pps_pic_parameter_set_id
    bw.writeUe(0u);         // pps_seq_parameter_set_id
    bw.writeBit(0u);        // dependent_slice_segments_enabled_flag
    bw.writeBit(0u);        // output_flag_present_flag
    bw.writeBits(0u, 3);    // num_extra_slice_header_bits
    bw.writeBit(0u);        // sign_data_hiding_enabled_flag
    bw.writeBit(0u);        // cabac_init_present_flag = 0 (matches slice header!)
    bw.writeUe(0u);         // num_ref_idx_l0_default_active_minus1 = 0 (1 ref)
    bw.writeUe(0u);         // num_ref_idx_l1_default_active_minus1 = 0
    bw.writeSe(0);          // init_qp_minus26 = 0
    bw.writeBit(0u);        // constrained_intra_pred_flag = 0
    bw.writeBit(0u);        // transform_skip_enabled_flag = 0 (matches transform_skip_disabled=1)
    bw.writeBit(1u);        // cu_qp_delta_enabled_flag = 1 (matches VCN4 RC / spec_misc!)
    bw.writeUe(0u);         // diff_cu_qp_delta_depth = 0
    bw.writeSe(0);          // pps_cb_qp_offset
    bw.writeSe(0);          // pps_cr_qp_offset
    bw.writeBit(0u);        // pps_slice_chroma_qp_offsets_present_flag = 0
    bw.writeBit(0u);        // weighted_pred_flag = 0
    bw.writeBit(0u);        // weighted_bipred_flag = 0
    bw.writeBit(0u);        // transquant_bypass_enabled_flag = 0
    bw.writeBit(0u);        // tiles_enabled_flag = 0
    bw.writeBit(0u);        // entropy_coding_sync_enabled_flag = 0
    bw.writeBit(1u);        // pps_loop_filter_across_slices_enabled_flag = 1
    bw.writeBit(0u);        // deblocking_filter_control_present_flag = 0
    bw.writeBit(0u);        // pps_scaling_list_data_present_flag = 0
    bw.writeBit(0u);        // lists_modification_present_flag = 0
    bw.writeUe(0u);         // log2_parallel_merge_level_minus2 = 0
    bw.writeBit(0u);        // slice_segment_header_extension_present_flag = 0
    bw.writeBit(0u);        // pps_extension_present_flag = 0
    bw.writeRbspTrailingBits();

    const uint8_t hdr[2] = {static_cast<uint8_t>(34u << 1), 0x01u};
    return bw.finishNalu(hdr, 2);
}

// Converts an Annex-B bitstream (3- or 4-byte start codes) — or a bare single NALU if no start
// code is present — into 4-byte big-endian length-prefixed AVCC/HVCC NALUs suitable for
// VideoToolbox CMSampleBuffer. Drops optional parameter-set NALUs (H.264 SPS/PPS/AUD or HEVC
// VPS/SPS/PPS/AUD) when stripParamSets is true so VCL slices stay clean.
inline std::vector<uint8_t> annexBToLengthPrefixed(const uint8_t *data, size_t size,
                                                   bool isHevc, bool stripParamSets = true) {
    std::vector<uint8_t> out;
    if (!data || size == 0)
        return out;
    out.reserve(size + 16u);

    auto isParamOrAud = [isHevc](uint8_t b0) -> bool {
        if (isHevc) {
            const uint32_t t = (b0 >> 1) & 0x3Fu;
            return t == 32u || t == 33u || t == 34u || t == 35u;  // VPS, SPS, PPS, AUD
        }
        const uint32_t t = b0 & 0x1Fu;
        return t == 7u || t == 8u || t == 9u;  // SPS, PPS, AUD
    };

    auto appendNalu = [&](const uint8_t *nal, size_t len) {
        if (len == 0 || len > 0xFFFFFFFFu)
            return;
        if (stripParamSets && isParamOrAud(nal[0]))
            return;
        const size_t base = out.size();
        out.resize(base + 4u + len);
        const uint32_t l = static_cast<uint32_t>(len);
        out[base + 0] = static_cast<uint8_t>(l >> 24);
        out[base + 1] = static_cast<uint8_t>(l >> 16);
        out[base + 2] = static_cast<uint8_t>(l >> 8);
        out[base + 3] = static_cast<uint8_t>(l);
        memcpy(out.data() + base + 4u, nal, len);
    };

    size_t nalStart = size;
    size_t i = 0;
    bool foundStartCode = false;
    while (i + 3 <= size) {
        size_t scLen = 0;
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1)
                scLen = 3;
            else if (i + 4 <= size && data[i + 2] == 0 && data[i + 3] == 1)
                scLen = 4;
        }
        if (scLen != 0) {
            foundStartCode = true;
            if (nalStart < i)
                appendNalu(data + nalStart, i - nalStart);
            i += scLen;
            nalStart = i;
        } else {
            ++i;
        }
    }
    if (foundStartCode) {
        if (nalStart < size)
            appendNalu(data + nalStart, size - nalStart);
    } else {
        appendNalu(data, size);
    }
    return out;
}

}  // namespace phx_vcn_enc
