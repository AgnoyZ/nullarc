//
//  phx_vcn_enc_session.h — VCN 4.0.2 unified-queue H.264 / HEVC hardware encode session.
//
//  Drives VCN 4.0.2 RENCODE commands over any phx_vcn::Transport (PhxBringupVcnTransport in
//  production using PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE, or a mock Transport in offline
//  unit tests). Produces Annex-B encoded slices from VCN + matching H.264 SPS/PPS or HEVC
//  VPS/SPS/PPS parameter sets for VideoToolbox CMSampleBuffer emission.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "amd/phx_vcn_enc_msg.h"
#include "vcn/phx_vcn_session.h"

namespace phx_vcn {

enum class RateControlMode : uint8_t {
    Vbr = 0,
    Cbr = 1,
    ConstantQp = 2,
};

enum class EncodePreset : uint8_t {
    Speed = 0,
    Balance = 1,
    Quality = 2,
};

struct EncodeConfig {
    Codec codec = Codec::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bitDepth = 8u;             // 8 (NV12/BGRA) or 10 (HEVC Main10 + P010)
    uint32_t fpsNum = 30;
    uint32_t fpsDen = 1;
    uint32_t bitrateBps = 4000000;      // average target bitrate in bits/sec
    uint32_t maxBitrateBps = 6000000;   // peak bitrate in bits/sec (VBR)
    uint32_t vbvBufferMs = 1000;        // VBV buffer window in milliseconds
    RateControlMode rateControl = RateControlMode::Vbr;
    uint32_t qp = 26;                   // ConstantQP / initial QP (0..51)
    uint32_t gopLength = 60;            // max frames between IDRs (0 = first frame only)
    uint32_t h264ProfileIdc = 100;      // 66 Baseline, 77 Main, 100 High
    bool cabac = true;                  // H.264 entropy coding (false for Baseline)
    bool lowLatency = false;
    EncodePreset preset = EncodePreset::Balance;
    bool fullRange = false;
    uint32_t colorPrimaries = 1;        // H.273 (1 = BT.709)
    uint32_t transferChars = 1;         // H.273 (1 = BT.709)
    uint32_t matrixCoeffs = 1;          // H.273 (1 = BT.709)
    uint32_t waitTimeoutMs = 2000;
    uint32_t pipelineDepth = 1;
};

enum class EncodePixelFormat : uint8_t {
    Nv12 = 0,
    Bgra32 = 1,
    P010 = 2,   // 10-bit 4:2:0 semi-planar (16-bit little-endian samples, HEVC Main10)
};

struct EncodeFrameInput {
    EncodePixelFormat format = EncodePixelFormat::Nv12;
    const uint8_t *plane0 = nullptr;    // Y plane (NV12/P010) or BGRA plane
    uint32_t stride0 = 0;               // bytes per row (luma plane or BGRA)
    const uint8_t *plane1 = nullptr;    // interleaved UV plane (NV12/P010), bytes
    uint32_t stride1 = 0;
    bool forceKeyFrame = false;
    uint64_t plane0Bytes = 0;
    uint64_t plane1Bytes = 0;
};

struct EncodeFrameOutput {
    std::vector<uint8_t> annexB;        // raw bitstream bytes written by VCN
    bool isIdr = false;
    uint32_t frameIndex = 0;
    uint32_t poc = 0;
    uint32_t feedbackStatus = 0;
    bool directUploadUsed = false;
};

// Pure sizing planner so callers can check arena budget before allocating.
struct EncodeMemoryPlan {
    uint32_t alignedWidth = 0;
    uint32_t alignedHeight = 0;
    uint32_t inputPitch = 0;            // VCN element pitch (samples per row)
    uint32_t inputRowBytes = 0;         // buffer stride in bytes (pitch * bytes/sample)
    uint32_t inputLumaSize = 0;
    uint32_t inputChromaSize = 0;
    uint32_t dpbPitch = 0;
    uint32_t dpbLumaSize = 0;
    uint32_t dpbChromaSize = 0;
    uint32_t collocBytes = 0;
    uint32_t dpbSlot0Offset = 0;
    uint32_t dpbSlots = 2;
    uint32_t dpbTotalBytes = 0;
    uint32_t bitstreamBytes = 0;
    uint32_t sessionCtxBytes = phx_vcn_enc::kSessionContextSize;
    uint32_t feedbackBytes = 4096u;
    uint64_t totalBytes = 0;
    uint32_t slotCount = 1;
};

bool planEncodeMemory(const EncodeConfig &cfg, EncodeMemoryPlan &plan);

// Converts 32BGRA pixels into 8-bit NV12 (video range or full range) using the requested H.273
// matrix coefficients (1 = BT.709 default, 5/6 = BT.601, 9/10 = BT.2020), replicating right edge
// samples through dstYStride/dstUVStride and bottom rows through alignedHeight.
void convertBgraToNv12WithMatrix(const uint8_t *bgra, uint32_t bgraStride, uint32_t width,
                                 uint32_t height, uint32_t alignedWidth, uint32_t alignedHeight,
                                 bool fullRange, uint32_t matrixCoeffs, uint8_t *dstY,
                                 uint32_t dstYStride, uint8_t *dstUV, uint32_t dstUVStride);

// Convenience wrapper using BT.709 (H.273 matrix_coeffs = 1).
void convertBgraToNv12(const uint8_t *bgra, uint32_t bgraStride, uint32_t width, uint32_t height,
                       uint32_t alignedWidth, uint32_t alignedHeight, bool fullRange,
                       uint8_t *dstY, uint32_t dstYStride, uint8_t *dstUV, uint32_t dstUVStride);

class EncodeSession {
public:
    EncodeSession() = default;
    ~EncodeSession();

    EncodeSession(const EncodeSession &) = delete;
    EncodeSession &operator=(const EncodeSession &) = delete;

    // Allocates arena buffers, generates parameter sets, and submits the VCN 4.0 init + RC + preset
    // IB. Returns 0 on success or negative errno on failure.
    int open(Transport &transport, const EncodeConfig &config);
    void close();

    // Encodes one frame synchronously (submit + wait + feedback + bitstream readback).
    int encodeFrame(const EncodeFrameInput &in, EncodeFrameOutput &out);
    int submitFrame(const EncodeFrameInput &in, uint32_t &slotOut);
    int collectFrame(uint32_t slot, EncodeFrameOutput &out);
    uint32_t pendingFrames() const;
    uint32_t pipelineDepth() const { return cfg_.pipelineDepth; }

    // Keep the current reference and elapsed frame count when the caller changes the cap.
    void setGopLength(uint32_t frames) { cfg_.gopLength = frames; }

    // Dynamically updates bitrate / rate-control mode mid-session via a VCN RC-reinit IB.
    int reconfigureRateControl(uint32_t bitrateBps, uint32_t maxBitrateBps, RateControlMode mode);
    int reconfigureRateControl(uint32_t bitrateBps, uint32_t maxBitrateBps, RateControlMode mode,
                               uint32_t vbvBufferMs, uint32_t fpsNum, uint32_t fpsDen);

    bool isOpen() const { return open_; }
    const EncodeConfig &config() const { return cfg_; }
    const EncodeMemoryPlan &memoryPlan() const { return plan_; }
    uint32_t framesEncoded() const { return framesEncoded_; }

    // Parameter-set NALUs (without Annex-B start codes), ready for CMVideoFormatDescriptionCreate.
    const std::vector<uint8_t> &h264Sps() const { return sps_; }
    const std::vector<uint8_t> &h264Pps() const { return pps_; }
    const std::vector<uint8_t> &hevcVps() const { return vps_; }
    const std::vector<uint8_t> &hevcSps() const { return sps_; }
    const std::vector<uint8_t> &hevcPps() const { return pps_; }

private:
    int waitSeq(uint32_t seq);
    int submitAndWait(const std::vector<uint32_t> &ib);
    int submitInitIb(bool includeSessionInit, bool includePreset);
    void copyInputFrame(const EncodeFrameInput &in, const Transport::Buffer &dstInput);

    Transport *transport_ = nullptr;
    EncodeConfig cfg_{};
    EncodeMemoryPlan plan_{};
    bool open_ = false;
    bool faulted_ = false;

    Transport::Buffer sessionCtx_{};
    Transport::Buffer dpb_{};
    static constexpr uint32_t kMaxPipeSlots = 2u;
    struct PipeSlot {
        Transport::Buffer input{};
        Transport::Buffer bitstream{};
        Transport::Buffer feedback{};
        bool inFlight = false;
        uint32_t seq = 0;
        bool isIdr = false;
        uint32_t frameIndex = 0;
        uint32_t poc = 0;
        bool directUploadUsed = false;
    };
    PipeSlot slots_[kMaxPipeSlots]{};

    std::vector<uint8_t> vps_;
    std::vector<uint8_t> sps_;
    std::vector<uint8_t> pps_;

    uint32_t taskId_ = 0;
    uint32_t framesEncoded_ = 0;
    uint32_t frameInGop_ = 0;
    uint32_t frameNum_ = 0;
    uint32_t idrPicId_ = 0;
    uint32_t curRecSlot_ = 0;
    uint32_t prevRefSlot_ = 0;
    uint32_t prevPicType_ = phx_vcn_enc::kPicTypeI;
    uint32_t prevPoc_ = 0;
    bool hasValidRef_ = false;
};

}  // namespace phx_vcn
