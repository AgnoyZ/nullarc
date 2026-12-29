#include "phx_vp9_decoder.h"

#include <errno.h>
#include <string.h>
#include <algorithm>

#include "phx_hevc_vcn.h"
#include "phx_bitstream.h"

namespace phx_vcn {

namespace {
constexpr size_t kMinBitstreamBytes = 64u * 1024u;
constexpr uint32_t kBufferAlign = 256u;

size_t alignUpSize(size_t value, size_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}
} // namespace

Vp9Decoder::Vp9Decoder(Transport &transport, const Config &cfg, FrameCallback onFrame)
    : transport_(transport),
      cfg_(cfg),
      onFrame_(std::move(onFrame)),
      session_(transport, cfg.waitTimeoutMs) {}

Vp9Decoder::Vp9Decoder(Transport &transport)
    : Vp9Decoder(transport, Config{}, FrameCallback{}) {}

Vp9Decoder::~Vp9Decoder() {
    // Do not implicitly release buffers if close() was not called cleanly.
}

void Vp9Decoder::queuePts(int64_t pts) {
    pendingPts_.push_back(pts);
}

int Vp9Decoder::ensureSession(uint32_t width, uint32_t height, uint8_t bitDepth) {
    if (width == 0 || height == 0 || (bitDepth != 8 && bitDepth != 10))
        return -EINVAL;
    if (sessionOpen_) {
        if (width > codedWidth_ || height > codedHeight_ || bitDepth != maxBitDepth_)
            return -EINVAL;
        return 0;
    }
    const uint32_t align = cfg_.dpbAlignment != 0 ? cfg_.dpbAlignment : 64u;
    const Vp9OutputFormat fmt =
        (bitDepth == 10 && cfg_.preferP010For10Bit) ? Vp9OutputFormat::P010 : Vp9OutputFormat::Nv12;
    const uint64_t bytes = fmt == Vp9OutputFormat::P010
                               ? linearP010SurfaceBytes(width, height, align)
                               : linearNv12SurfaceBytes(width, height, align);
    if (bytes == 0)
        return -EINVAL;
    SessionParams params{};
    params.codec = Codec::Vp9;
    params.maxWidth = width;
    params.maxHeight = height;
    params.maxNumRef = 8u;
    params.streamHandle = cfg_.streamHandle;
    params.maxBitDepth = bitDepth;
    int rc = session_.open(params);
    if (rc != 0)
        return rc;
    rc = session_.submitCreate();
    if (rc != 0) {
        fault_ = rc;
        return rc;
    }
    codedWidth_ = width;
    codedHeight_ = height;
    maxBitDepth_ = bitDepth;
    activeDpbAlignment_ = align;
    outputFormat_ = fmt;
    sessionOpen_ = true;
    return 0;
}

int Vp9Decoder::acquireTargetBuffer(uint8_t slot, uint32_t width, uint32_t height) {
    if (slot >= kNumDpbSlots)
        return -EINVAL;
    SlotState &st = slots_[slot];
    if (st.buffer.handle != 0)
        return 0;
    if (!freeTargets_.empty()) {
        const TargetEntry e = freeTargets_.back();
        freeTargets_.pop_back();
        st.buffer = e.buffer;
        st.surface = e.surface;
        return 0;
    }
    const uint64_t bytes = outputFormat_ == Vp9OutputFormat::P010
                               ? linearP010SurfaceBytes(width, height, activeDpbAlignment_)
                               : linearNv12SurfaceBytes(width, height, activeDpbAlignment_);
    if (bytes == 0)
        return -EINVAL;
    Transport::Buffer buf = transport_.allocate(bytes, kBufferAlign);
    if (buf.handle == 0 || !buf.cpu) {
        if (buf.handle != 0)
            transport_.release(buf);
        return -ENOMEM;
    }
    const Surface surf = outputFormat_ == Vp9OutputFormat::P010
                             ? makeLinearP010Surface(buf.va, width, height, activeDpbAlignment_)
                             : makeLinearNv12Surface(buf.va, width, height, activeDpbAlignment_);
    if (surf.lumaVa == 0) {
        transport_.release(buf);
        return -EINVAL;
    }
    st.buffer = buf;
    st.surface = surf;
    return 0;
}

void Vp9Decoder::recycleTargetBuffer(uint8_t slot) {
    if (slot >= kNumDpbSlots)
        return;
    SlotState &st = slots_[slot];
    if (st.buffer.handle != 0) {
        freeTargets_.push_back(TargetEntry{st.buffer, st.surface});
        st.buffer = Transport::Buffer{};
        st.surface = Surface{};
    }
}

int Vp9Decoder::ensureDpbBuffer(uint8_t slot, uint32_t width, uint32_t height) {
    if (slot >= kNumDpbSlots)
        return -EINVAL;
    SlotState &st = slots_[slot];
    if (st.dpbBuffer.handle != 0)
        return 0;
    if (!freeDpbs_.empty()) {
        const TargetEntry e = freeDpbs_.back();
        freeDpbs_.pop_back();
        st.dpbBuffer = e.buffer;
        st.dpbSurface = e.surface;
        return 0;
    }
    const uint64_t bytes = outputFormat_ == Vp9OutputFormat::P010
                               ? linearP010SurfaceBytes(width, height, activeDpbAlignment_)
                               : linearNv12SurfaceBytes(width, height, activeDpbAlignment_);
    if (bytes == 0)
        return -EINVAL;
    Transport::Buffer buf = transport_.allocate(bytes, kBufferAlign);
    if (buf.handle == 0 || !buf.cpu) {
        if (buf.handle != 0)
            transport_.release(buf);
        return -ENOMEM;
    }
    const Surface surf = outputFormat_ == Vp9OutputFormat::P010
                             ? makeLinearP010Surface(buf.va, width, height, activeDpbAlignment_)
                             : makeLinearNv12Surface(buf.va, width, height, activeDpbAlignment_);
    if (surf.lumaVa == 0) {
        transport_.release(buf);
        return -EINVAL;
    }
    st.dpbBuffer = buf;
    st.dpbSurface = surf;
    return 0;
}

void Vp9Decoder::recycleDpbBuffer(uint8_t slot) {
    if (slot >= kNumDpbSlots)
        return;
    SlotState &st = slots_[slot];
    if (st.dpbBuffer.handle != 0) {
        freeDpbs_.push_back(TargetEntry{st.dpbBuffer, st.dpbSurface});
        st.dpbBuffer = Transport::Buffer{};
        st.dpbSurface = Surface{};
    }
}

bool Vp9Decoder::slotIsMapped(uint8_t slot) const {
    for (uint32_t i = 0; i < kNumRefSlots; i++) {
        if (refMap_[i] != 0x7fu && refMap_[i] == slot)
            return true;
    }
    return false;
}

void Vp9Decoder::reclaimSlot(uint8_t slot) {
    if (slot >= kNumDpbSlots)
        return;
    SlotState &st = slots_[slot];
    if (st.readyCount != 0 || st.heldCount != 0 || slotIsMapped(slot))
        return;
    recycleTargetBuffer(slot);
    recycleDpbBuffer(slot);
}

void Vp9Decoder::reclaimUnusedSlots() {
    for (uint8_t s = 0; s < kNumDpbSlots; s++)
        reclaimSlot(s);
}

int Vp9Decoder::ensureBitstreamBuffer(size_t requiredBytes) {
    if (requiredBytes == 0)
        return -EINVAL;
    const size_t aligned = alignUpSize(std::max(requiredBytes, kMinBitstreamBytes), kBufferAlign);
    if (bitstreamBuf_.handle != 0 && bitstreamBuf_.size >= aligned)
        return 0;
    if (bitstreamBuf_.handle != 0) {
        transport_.release(bitstreamBuf_);
        bitstreamBuf_ = Transport::Buffer{};
    }
    Transport::Buffer buf = transport_.allocate(aligned, kBufferAlign);
    if (buf.handle == 0 || !buf.cpu) {
        if (buf.handle != 0)
            transport_.release(buf);
        return -ENOMEM;
    }
    bitstreamBuf_ = buf;
    return 0;
}

int Vp9Decoder::chooseSlot(const uint8_t oldMap[8], uint8_t &slotOut) const {
    uint16_t used = 0;
    for (uint32_t i = 0; i < kNumRefSlots; i++) {
        if (oldMap[i] != 0x7fu && oldMap[i] < kNumDpbSlots)
            used |= static_cast<uint16_t>(1u << oldMap[i]);
    }
    for (uint8_t s = 0; s < kNumDpbSlots; s++) {
        if (used & (1u << s))
            continue;
        const SlotState &st = slots_[s];
        if (st.readyCount != 0 || st.heldCount != 0)
            continue;
        slotOut = s;
        return 0;
    }
    return -EBUSY;
}

void Vp9Decoder::emitFrame(const DecodedFrame &frame) {
    framesOutput_++;
    if (onFrame_) {
        onFrame_(frame);
        reclaimSlot(frame.slotIndex);
        return;
    }
    readyFrames_.push_back(frame);
    if (frame.slotIndex < kNumDpbSlots)
        slots_[frame.slotIndex].readyCount++;
}

int Vp9Decoder::outputExisting(const Vp9FrameHeader &hdr, int64_t pts) {
    if (hdr.frameToShow >= kNumRefSlots)
        return -EINVAL;
    const uint8_t dpbSlot = refMap_[hdr.frameToShow];
    if (dpbSlot >= kNumDpbSlots)
        return -EINVAL;
    SlotState &st = slots_[dpbSlot];
    if (st.buffer.handle == 0 || st.surface.lumaVa == 0)
        return -EINVAL;
    const int rb = transport_.readback(st.buffer, 0, st.buffer.size);
    if (rb != 0) {
        fault_ = rb;
        return rb;
    }
    DecodedFrame frame{};
    frame.slotIndex = dpbSlot;
    frame.bufferHandle = st.buffer.handle;
    frame.surface = st.surface;
    frame.cpu = st.buffer.cpu;
    frame.bufferSize = st.buffer.size;
    frame.crop.left = 0;
    frame.crop.top = 0;
    frame.crop.width = hdr.displayWidth ? hdr.displayWidth : hdr.width;
    frame.crop.height = hdr.displayHeight ? hdr.displayHeight : hdr.height;
    frame.poc = 0;
    frame.decodeOrder = sampleCounter_;
    frame.pts = pts;
    frame.idr = false;
    frame.isReference = false;
    emitFrame(frame);
    reclaimUnusedSlots();
    return 0;
}

int Vp9Decoder::decodeFrame(const Vp9FrameHeader &hdr, const uint8_t *data, size_t size,
                            int64_t pts) {
    if (!hdr.valid || !data || size == 0 || size > 0xffffffffu)
        return -EINVAL;
    if (hdr.showExisting)
        return outputExisting(hdr, pts);
    int rc = ensureSession(hdr.width, hdr.height, hdr.bitDepth);
    if (rc != 0)
        return rc;
    if (hdr.profile != 0 && hdr.profile != 2)
        return -EINVAL;

    uint8_t oldMap[8];
    memcpy(oldMap, refMap_, sizeof(oldMap));
    uint8_t targetSlot = 0;
    rc = chooseSlot(oldMap, targetSlot);
    if (rc != 0)
        return rc;

    const bool hadTarget = (slots_[targetSlot].buffer.handle != 0);
    const bool hadDpb = (slots_[targetSlot].dpbBuffer.handle != 0);
    auto rollbackPreSubmit = [&]() {
        if (!hadTarget)
            recycleTargetBuffer(targetSlot);
        if (!hadDpb)
            recycleDpbBuffer(targetSlot);
    };
    rc = acquireTargetBuffer(targetSlot, codedWidth_, codedHeight_);
    if (rc != 0)
        return rc;
    rc = ensureDpbBuffer(targetSlot, codedWidth_, codedHeight_);
    if (rc != 0) {
        rollbackPreSubmit();
        return rc;
    }

    uint8_t frameRefs[3];
    for (uint32_t i = 0; i < 3; i++)
        frameRefs[i] = oldMap[hdr.refFrameIdx[i]];

    // Every distinct DPB slot referenced by frameRefs or the old map becomes an addressable DPB
    // entry.  The current slot is also supplied so TIER2 finds its current-picture DPB slot.
    Surface refSurfaces[kNumDpbSlots];
    uint32_t refIds[kNumDpbSlots];
    uint32_t numRefs = 0;
    auto addRef = [&](uint8_t dpbSlot) -> bool {
        if (dpbSlot >= kNumDpbSlots)
            return true;
        for (uint32_t i = 0; i < numRefs; i++)
            if (refIds[i] == dpbSlot)
                return true;
        if (slots_[dpbSlot].dpbBuffer.handle == 0 || slots_[dpbSlot].dpbSurface.lumaVa == 0)
            return false;
        refSurfaces[numRefs] = slots_[dpbSlot].dpbSurface;
        refIds[numRefs] = dpbSlot;
        numRefs++;
        return true;
    };
    for (uint32_t i = 0; i < 3; i++) {
        if (!addRef(frameRefs[i])) {
            rollbackPreSubmit();
            return -EINVAL;
        }
    }
    for (uint32_t i = 0; i < kNumRefSlots; i++) {
        if (oldMap[i] != 0x7fu && !addRef(oldMap[i])) {
            rollbackPreSubmit();
            return -EINVAL;
        }
    }
    if (!addRef(targetSlot)) {
        rollbackPreSubmit();
        return -EINVAL;
    }

    phx_vcn_msg::MessageVp9 vp9Msg{};
    phx_vcn_msg::Vp9ProbsSegment probs{};
    if (!buildVp9Message(hdr, targetSlot, oldMap, frameRefs, outputFormat_, vp9Msg, probs)) {
        rollbackPreSubmit();
        return -EINVAL;
    }

    rc = ensureBitstreamBuffer(size);
    if (rc != 0) {
        rollbackPreSubmit();
        return rc;
    }
    memcpy(bitstreamBuf_.cpu, data, size);
    transport_.flushCpuWrites(bitstreamBuf_, 0, size);

    Picture vcnPic{};
    vcnPic.width = hdr.width;
    vcnPic.height = hdr.height;
    vcnPic.bitstreamVa = bitstreamBuf_.va;
    vcnPic.bitstreamSize = static_cast<uint32_t>(size);
    vcnPic.curId = targetSlot;
    vcnPic.target = slots_[targetSlot].surface;
    vcnPic.refs = refSurfaces;
    vcnPic.refIds = refIds;
    vcnPic.numRefs = numRefs;
    vcnPic.vp9 = &vp9Msg;
    vcnPic.vp9Probs = &probs;
    vcnPic.dpbArraySize = kNumRefSlots;
    vcnPic.lowLatency = cfg_.lowLatency ? 1u : 0u;

    rc = session_.decode(vcnPic);
    if (rc != 0) {
        if (session_.sessionState() == SessionState::Faulted)
            fault_ = session_.fault();
        return rc;
    }
    picturesDecoded_++;

    // VP9 refresh_frame_flags updates which DPB slot each of the 8 reference entries holds.
    for (uint32_t i = 0; i < kNumRefSlots; i++) {
        if (hdr.refreshFrameFlags & (1u << i))
            refMap_[i] = targetSlot;
    }

    // Hidden frames only update the reference buffers, no output surface is handed out.
    const bool isReference = hdr.refreshFrameFlags != 0;
    if (!hdr.showFrame || hdr.invisible) {
        if (!isReference) {
            recycleTargetBuffer(targetSlot);
            recycleDpbBuffer(targetSlot);
        }
        reclaimUnusedSlots();
        return 0;
    }

    const Transport::Buffer &target = slots_[targetSlot].buffer;
    const int rb = transport_.readback(target, 0, target.size);
    if (rb != 0) {
        fault_ = rb;
        return rb;
    }
    DecodedFrame frame{};
    frame.slotIndex = targetSlot;
    frame.bufferHandle = target.handle;
    frame.surface = slots_[targetSlot].surface;
    frame.cpu = target.cpu;
    frame.bufferSize = target.size;
    frame.crop.left = 0;
    frame.crop.top = 0;
    frame.crop.width = hdr.displayWidth ? hdr.displayWidth : hdr.width;
    frame.crop.height = hdr.displayHeight ? hdr.displayHeight : hdr.height;
    frame.poc = 0;
    frame.decodeOrder = sampleCounter_;
    frame.pts = pts;
    frame.idr = hdr.keyFrame;
    frame.isReference = isReference;
    emitFrame(frame);
    if (!isReference) {
        recycleDpbBuffer(targetSlot);
    }
    reclaimUnusedSlots();
    return 0;
}

int Vp9Decoder::feedFrame(const uint8_t *data, size_t size) {
    if (closed_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    if (!data || size == 0)
        return -EINVAL;
    Vp9SuperframeSlice slices[8];
    uint32_t sliceCount = 0;
    if (!parseVp9SuperframeIndex(data, size, slices, sliceCount) || sliceCount == 0)
        return -EINVAL;
    for (uint32_t i = 0; i < sliceCount; i++) {
        const uint8_t *sliceData = data + slices[i].offset;
        const size_t sliceSize = slices[i].size;
        const Vp9Parser::Result res = parser_.parseFrame(sliceData, sliceSize);
        if (!res.ok)
            return -EINVAL;
        const bool producesOutput =
            res.header.showExisting || (res.header.showFrame && !res.header.invisible);
        int64_t pts = kNoPts;
        if (producesOutput && !pendingPts_.empty()) {
            pts = pendingPts_.front();
            pendingPts_.pop_front();
        }
        sampleCounter_++;
        const int rc = decodeFrame(res.header, sliceData, sliceSize, pts);
        if (rc != 0)
            return rc;
    }
    return 0;
}

int Vp9Decoder::flush() {
    if (closed_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    pendingPts_.clear();
    return 0;
}

bool Vp9Decoder::popFrame(DecodedFrame &out) {
    if (readyFrames_.empty())
        return false;
    out = readyFrames_.front();
    readyFrames_.pop_front();
    if (out.slotIndex < kNumDpbSlots) {
        SlotState &st = slots_[out.slotIndex];
        if (st.readyCount > 0)
            st.readyCount--;
        st.heldCount++;
    }
    return true;
}

bool Vp9Decoder::releaseFrame(uint8_t slotIndex) {
    if (slotIndex >= kNumDpbSlots)
        return false;
    SlotState &st = slots_[slotIndex];
    if (st.heldCount == 0)
        return false;
    st.heldCount--;
    reclaimSlot(slotIndex);
    return true;
}

void Vp9Decoder::releaseOwnedBuffers() {
    if (bitstreamBuf_.handle != 0) {
        transport_.release(bitstreamBuf_);
        bitstreamBuf_ = Transport::Buffer{};
    }
    for (uint32_t i = 0; i < kNumDpbSlots; i++) {
        if (slots_[i].buffer.handle != 0)
            transport_.release(slots_[i].buffer);
        if (slots_[i].dpbBuffer.handle != 0)
            transport_.release(slots_[i].dpbBuffer);
        slots_[i] = SlotState{};
    }
    for (TargetEntry &e : freeTargets_) {
        if (e.buffer.handle != 0)
            transport_.release(e.buffer);
    }
    freeTargets_.clear();
    for (TargetEntry &e : freeDpbs_) {
        if (e.buffer.handle != 0)
            transport_.release(e.buffer);
    }
    freeDpbs_.clear();
}

int Vp9Decoder::close() {
    if (closed_)
        return 0;
    const int rc = session_.close();
    if (rc != 0) {
        fault_ = rc;
        return rc;
    }
    releaseOwnedBuffers();
    readyFrames_.clear();
    pendingPts_.clear();
    sessionOpen_ = false;
    closed_ = true;
    return 0;
}

} // namespace phx_vcn
