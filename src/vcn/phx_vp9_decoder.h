//
//  phx_vp9_decoder.h — hardware-independent end-to-end VP9 decoder over DecodeSession.
//
//  Connects Vp9Parser, MessageVp9 + Vp9ProbsSegment translation, 8-slot reference-frame DPB
//  ownership, linear NV12/P010 surfaces, DecodeSession submission, and show_existing_frame
//  playback.  Pure CPU over Transport; touches no hardware or kext.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <deque>
#include <functional>
#include <vector>

#include "phx_h264_decoder.h"
#include "phx_vcn_session.h"
#include "phx_vp9_parser.h"
#include "phx_vp9_vcn.h"

namespace phx_vcn {

class Vp9Decoder {
public:
    struct Config {
        uint32_t streamHandle = 3;
        uint32_t waitTimeoutMs = 2000;
        uint32_t dpbAlignment = 0;   // 0 = 64 (Mesa ac_vcn_dec_dpb_alignment for VP9 on VCN >= 2)
        bool preferP010For10Bit = true;
        bool lowLatency = false;
    };

    using FrameCallback = std::function<void(const DecodedFrame &)>;

    Vp9Decoder(Transport &transport, const Config &cfg, FrameCallback onFrame = {});
    explicit Vp9Decoder(Transport &transport);
    ~Vp9Decoder();

    void queuePts(int64_t pts);
    size_t pendingPts() const { return pendingPts_.size(); }

    // Feeds one complete VP9 frame sample (uncompressed header + compressed header + tile data).
    int feedFrame(const uint8_t *data, size_t size);
    int flush();
    int close();

    bool popFrame(DecodedFrame &out);
    bool releaseFrame(uint8_t slotIndex);

    bool isOpen() const { return sessionOpen_; }
    bool isFaulted() const { return fault_ != 0; }
    int fault() const { return fault_; }
    uint32_t picturesDecoded() const { return picturesDecoded_; }
    uint32_t framesOutput() const { return framesOutput_; }
    size_t queuedFrameCount() const { return readyFrames_.size(); }
    Vp9OutputFormat outputFormat() const { return outputFormat_; }
    uint32_t dpbAlignment() const { return activeDpbAlignment_; }
    uint32_t bitDepth() const { return maxBitDepth_; }
    const SessionParams &sessionParams() const { return session_.params(); }

private:
    static constexpr uint32_t kNumRefSlots = 8u;
    // 8 live reference slots + 1 active decode target slot so decoding a new frame when all
    // 8 reference slots hold distinct frames does not exhaust the DPB with -EBUSY.
    static constexpr uint32_t kNumDpbSlots = 9u;
    struct SlotState {
        Transport::Buffer buffer{};
        Surface surface{};
        Transport::Buffer dpbBuffer{};
        Surface dpbSurface{};
        uint32_t readyCount = 0;
        uint32_t heldCount = 0;
    };
    struct TargetEntry {
        Transport::Buffer buffer{};
        Surface surface{};
    };

    int ensureSession(uint32_t width, uint32_t height, uint8_t bitDepth);
    int acquireTargetBuffer(uint8_t slot, uint32_t width, uint32_t height);
    void recycleTargetBuffer(uint8_t slot);
    int ensureDpbBuffer(uint8_t slot, uint32_t width, uint32_t height);
    void recycleDpbBuffer(uint8_t slot);
    void reclaimSlot(uint8_t slot);
    void reclaimUnusedSlots();
    int ensureBitstreamBuffer(size_t requiredBytes);
    bool slotIsMapped(uint8_t slot) const;
    int chooseSlot(const uint8_t oldMap[8], uint8_t &slotOut) const;
    int decodeFrame(const Vp9FrameHeader &hdr, const uint8_t *data, size_t size, int64_t pts);
    int outputExisting(const Vp9FrameHeader &hdr, int64_t pts);
    void emitFrame(const DecodedFrame &frame);
    void releaseOwnedBuffers();

    Transport &transport_;
    Config cfg_{};
    FrameCallback onFrame_{};
    Vp9Parser parser_{};
    DecodeSession session_;
    bool sessionOpen_ = false;
    bool closed_ = false;
    int fault_ = 0;
    uint32_t codedWidth_ = 0;
    uint32_t codedHeight_ = 0;
    uint8_t maxBitDepth_ = 8;
    uint32_t activeDpbAlignment_ = 64;
    Vp9OutputFormat outputFormat_ = Vp9OutputFormat::Nv12;
    uint32_t picturesDecoded_ = 0;
    uint32_t framesOutput_ = 0;
    uint32_t sampleCounter_ = 0;
    uint8_t refMap_[kNumRefSlots] = {0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f};
    SlotState slots_[kNumDpbSlots];
    std::vector<TargetEntry> freeTargets_;
    std::vector<TargetEntry> freeDpbs_;
    Transport::Buffer bitstreamBuf_{};
    std::deque<DecodedFrame> readyFrames_;
    std::deque<int64_t> pendingPts_;
};

} // namespace phx_vcn
