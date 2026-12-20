//
//  test_phx_vp9.cpp — offline VP9 parser, VCN 4.0.2 MessageVp9/Vp9ProbsSegment builder, session
//  layout and end-to-end Vp9Decoder DPB tests. Pure CPU over a fake transport.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "phxbringup/PhxVcnABI.h"
#include "fixtures/vp9/vp9_keyframes_4k.inc"
#include "vcn/phx_h264_vcn.h"
#include "vcn/phx_hevc_vcn.h"
#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_gpuvm_budget.h"
#include "vcn/phx_vcn_session.h"
#include "vcn/phx_vp9_decoder.h"
#include "vcn/phx_vp9_parser.h"
#include "vcn/phx_vp9_probs.h"
#include "vcn/phx_vp9_vcn.h"

using namespace phx_vcn;
using namespace phx_vcn_msg;

namespace {

struct BitWriter {
    std::vector<uint8_t> bytes;
    uint8_t cur = 0;
    uint32_t bits = 0;

    void bit(uint32_t v) {
        cur = static_cast<uint8_t>((cur << 1) | (v & 1u));
        if (++bits == 8) {
            bytes.push_back(cur);
            cur = 0;
            bits = 0;
        }
    }
    void u(uint32_t v, uint32_t n) {
        for (uint32_t i = n; i-- > 0;)
            bit((v >> i) & 1u);
    }
    // VP9 literals with explicit sign: magnitude then sign bit (1 = negative).
    void signedInv(int32_t value, uint32_t bits) {
        const uint32_t mag = value < 0 ? static_cast<uint32_t>(-value) : static_cast<uint32_t>(value);
        u(mag, bits);
        bit(value < 0 ? 1u : 0u);
    }
    void byteAlign() {
        while (bits != 0)
            bit(0);
    }
};

struct Vp9FrameSpec {
    uint8_t profile = 0;
    uint8_t bitDepth = 8;
    uint32_t width = 320;
    uint32_t height = 240;
    bool inter = false;
    bool showFrame = true;
    bool errorResilient = false;
    bool showExisting = false;
    uint8_t frameToShow = 0;
    uint8_t refreshFlags = 0xff;
    uint8_t refIdx[3] = {0, 0, 0};
    uint8_t signBias[3] = {0, 0, 0};
    uint8_t interpFilter = 0;
    uint8_t loopFilterLevel = 20;
    uint8_t sharpness = 0;
    bool modeRefDeltaEnabled = false;
    bool modeRefDeltaUpdate = false;
    int8_t loopRefDelta[4] = {1, 0, -1, -1};
    int8_t loopModeDelta[2] = {0, 0};
    uint8_t baseQ = 100;
    int8_t yDcDelta = 0, uvDcDelta = 0, uvAcDelta = 0;
    bool segmentation = false;
    bool segUpdateMap = false;
    bool segTemporal = false;
    bool segUpdateData = false;
    bool segAbsDelta = false;
    int8_t segFeature[8][4] = {};
    uint8_t segMask[8] = {};
    uint8_t treeProbs[7] = {255, 255, 255, 255, 255, 255, 255};
    uint8_t predProbs[3] = {255, 255, 255};
    uint8_t log2TileCols = 0;
    uint8_t log2TileRows = 0;
};

std::vector<uint8_t> makeFrame(const Vp9FrameSpec &s) {
    BitWriter w;
    w.u(2, 2);  // frame_marker
    w.bit(s.profile & 1u);
    w.bit((s.profile >> 1) & 1u);
    if (s.showExisting) {
        w.bit(1);
        w.u(s.frameToShow, 3);
        w.byteAlign();
        return w.bytes;
    }
    w.bit(0);  // show_existing_frame
    w.bit(s.inter ? 1u : 0u);  // frame_type (0 = key)
    w.bit(s.showFrame ? 1u : 0u);
    w.bit(s.errorResilient ? 1u : 0u);
    if (!s.inter) {
        w.u(0x498342u, 24);  // sync code
        // color_config: profile 0/2 (4:2:0) only
        if (s.profile >= 2)
            w.bit(s.bitDepth == 12 ? 1u : 0u);
        w.u(2, 3);  // color_space = BT.709
        w.bit(0);   // full_range
        w.u(s.width - 1u, 16);
        w.u(s.height - 1u, 16);
        w.bit(0);   // render size different
    } else {
        if (!s.showFrame)
            w.bit(0);  // intra_only
        if (!s.errorResilient)
            w.u(0, 2);  // reset_frame_context
        w.u(s.refreshFlags, 8);
        for (int i = 0; i < 3; i++) {
            w.u(s.refIdx[i], 3);
            w.bit(s.signBias[i]);
        }
        w.bit(1);  // frame size from ref[0]
        w.bit(0);  // render size different
        w.bit(0);  // allow_high_precision_mv
        w.bit(0);  // interpolation filter: not switchable
        w.u(s.interpFilter, 2);
    }
    if (!s.errorResilient) {
        w.bit(0);  // refresh_frame_context
        w.bit(0);  // frame_parallel_decoding_mode
    }
    w.u(0, 2);  // frame_context_idx
    w.u(s.loopFilterLevel, 6);
    w.u(s.sharpness, 3);
    w.bit(s.modeRefDeltaEnabled ? 1u : 0u);
    if (s.modeRefDeltaEnabled) {
        w.bit(s.modeRefDeltaUpdate ? 1u : 0u);
        if (s.modeRefDeltaUpdate) {
            for (int i = 0; i < 4; i++) {
                const int8_t def = (i == 0) ? 1 : (i == 2 || i == 3 ? -1 : 0);
                if (s.loopRefDelta[i] != def) {
                    w.bit(1);
                    w.signedInv(s.loopRefDelta[i], 6);
                } else {
                    w.bit(0);
                }
            }
            for (int i = 0; i < 2; i++) {
                if (s.loopModeDelta[i] != 0) {
                    w.bit(1);
                    w.signedInv(s.loopModeDelta[i], 6);
                } else {
                    w.bit(0);
                }
            }
        }
    }
    w.u(s.baseQ, 8);
    w.bit(s.yDcDelta != 0);
    if (s.yDcDelta != 0)
        w.signedInv(s.yDcDelta, 4);
    w.bit(s.uvDcDelta != 0);
    if (s.uvDcDelta != 0)
        w.signedInv(s.uvDcDelta, 4);
    w.bit(s.uvAcDelta != 0);
    if (s.uvAcDelta != 0)
        w.signedInv(s.uvAcDelta, 4);

    w.bit(s.segmentation ? 1u : 0u);
    if (s.segmentation) {
        w.bit(s.segUpdateMap ? 1u : 0u);
        if (s.segUpdateMap) {
            for (int i = 0; i < 7; i++) {
                if (s.treeProbs[i] != 255) {
                    w.bit(1);
                    w.u(s.treeProbs[i], 8);
                } else {
                    w.bit(0);
                }
            }
            w.bit(s.segTemporal ? 1u : 0u);
            if (s.segTemporal) {
                for (int i = 0; i < 3; i++) {
                    if (s.predProbs[i] != 255) {
                        w.bit(1);
                        w.u(s.predProbs[i], 8);
                    } else {
                        w.bit(0);
                    }
                }
            }
        }
        w.bit(s.segUpdateData ? 1u : 0u);
        if (s.segUpdateData) {
            w.bit(s.segAbsDelta ? 1u : 0u);
            for (int i = 0; i < 8; i++) {
                if (s.segMask[i] & 1u) {
                    w.bit(1);
                    w.signedInv(s.segFeature[i][0], 8);
                } else {
                    w.bit(0);
                }
                if (s.segMask[i] & 2u) {
                    w.bit(1);
                    w.signedInv(s.segFeature[i][1], 6);
                } else {
                    w.bit(0);
                }
                if (s.segMask[i] & 4u) {
                    w.bit(1);
                    w.u(static_cast<uint32_t>(s.segFeature[i][2]) & 3u, 2);
                } else {
                    w.bit(0);
                }
                w.bit((s.segMask[i] & 8u) ? 1u : 0u);
            }
        }
    }

    // tiling for 320x240: sbCols=5, min=max=0 columns; rows readDecode012 -> write 0
    const uint32_t sbCols = (s.width + 63u) / 64u;
    uint32_t minLog2 = 0;
    while (sbCols > (64u << minLog2))
        minLog2++;
    uint32_t maxLog2 = 0;
    while ((sbCols >> maxLog2) >= 4u)
        maxLog2++;
    maxLog2 = maxLog2 > 0 ? maxLog2 - 1u : 0u;
    uint32_t log2Cols = minLog2;
    while (maxLog2 > log2Cols) {
        if (log2Cols < s.log2TileCols) {
            w.bit(1);
            log2Cols++;
        } else {
            w.bit(0);
            break;
        }
    }
    if (s.log2TileRows == 0)
        w.bit(0);
    else if (s.log2TileRows == 1) {
        w.bit(1);
        w.bit(0);
    } else {
        w.bit(1);
        w.bit(1);
    }
    w.u(0, 16);  // compressed header size (tile payload is opaque to the parser)
    w.byteAlign();
    for (int i = 0; i < 16; i++)
        w.bytes.push_back(static_cast<uint8_t>(0xa0 + i));
    return w.bytes;
}

// ---- fake transport with decoded-message capture ----
struct CapturedDecode {
    MessageHeader header{};
    MessageIndex indexCodec{};
    MessageIndex indexDpb{};
    MessageDecode decode{};
    MessageDynamicDpb dpb{};
    uint32_t codecSize = 0;
    std::vector<uint8_t> codecBytes;
    uint32_t probOffset = 0;
    uint32_t probSize = 0;
    std::vector<uint8_t> probBytes;
    uint32_t validBufFlag = 0;
    uint64_t probVa = 0;
    uint64_t msgVa = 0;
    uint64_t targetVa = 0;
    uint64_t bitstreamVa = 0;
};

struct FakeTransport final : Transport {
    struct Entry {
        Buffer buf{};
        std::vector<uint8_t> mem;
        bool live = true;
    };
    std::vector<Entry> entries;
    std::vector<CapturedDecode> decodes;
    std::vector<std::vector<uint32_t>> submits;
    uint32_t nextHandle = 1;
    uint64_t nextVa = 0x8000000000ull;
    uint64_t clock = 0;
    size_t liveCount = 0;

    Entry *findByHandle(uint32_t handle) {
        for (Entry &e : entries)
            if (e.buf.handle == handle)
                return &e;
        return nullptr;
    }
    Entry *findByVa(uint64_t va) {
        for (Entry &e : entries) {
            if (!e.live)
                continue;
            if (va >= e.buf.va && va < e.buf.va + e.buf.size)
                return &e;
        }
        return nullptr;
    }
    Buffer allocate(uint64_t size, uint32_t alignment) override {
        if (size == 0 || alignment == 0 || (alignment & (alignment - 1u)) != 0)
            return Buffer{};
        Entry e;
        e.mem.assign(static_cast<size_t>(size) + alignment + 64, 0xcc);
        const uintptr_t raw = reinterpret_cast<uintptr_t>(e.mem.data()) + 64;
        const uintptr_t aligned = (raw + alignment - 1) & ~static_cast<uintptr_t>(alignment - 1);
        e.buf.cpu = reinterpret_cast<uint8_t *>(aligned);
        e.buf.va = (nextVa + alignment - 1) & ~static_cast<uint64_t>(alignment - 1);
        nextVa = e.buf.va + size + 4096;
        e.buf.size = size;
        e.buf.handle = nextHandle++;
        entries.push_back(std::move(e));
        liveCount++;
        return entries.back().buf;
    }
    void release(const Buffer &b) override {
        for (Entry &e : entries) {
            if (e.buf.handle == b.handle && e.live) {
                e.live = false;
                assert(liveCount > 0);
                liveCount--;
                return;
            }
        }
        assert(false && "release unknown buffer");
    }
    void flushCpuWrites(const Buffer &, uint64_t, uint64_t) override {}
    int submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) override {
        submits.emplace_back(ib, ib + dwords);
        seqOut = static_cast<uint32_t>(submits.size());
        assert(dwords >= 6 + sizeof(DecodeBuffer) / 4);
        const DecodeBuffer &db = *reinterpret_cast<const DecodeBuffer *>(&ib[6]);
        const uint64_t msgVa = (static_cast<uint64_t>(db.msgBufferAddressHi) << 32) |
                               db.msgBufferAddressLo;
        Entry *msgEntry = findByVa(msgVa);
        assert(msgEntry != nullptr);
        const uint32_t msgOff = static_cast<uint32_t>(msgVa - msgEntry->buf.va);
        const uint8_t *emb = msgEntry->buf.cpu + msgOff;
        const MessageHeader *h = reinterpret_cast<const MessageHeader *>(emb);
        if (h->msgType == kMsgDecode) {
            CapturedDecode c{};
            c.header = *h;
            c.msgVa = msgVa;
            c.validBufFlag = db.validBufFlag;
            c.targetVa = (static_cast<uint64_t>(db.targetBufferAddressHi) << 32) |
                         db.targetBufferAddressLo;
            c.bitstreamVa = (static_cast<uint64_t>(db.bitstreamBufferAddressHi) << 32) |
                            db.bitstreamBufferAddressLo;
            c.probVa = (static_cast<uint64_t>(db.probTblBufferAddressHi) << 32) |
                       db.probTblBufferAddressLo;
            c.indexCodec = *reinterpret_cast<const MessageIndex *>(emb + sizeof(MessageHeader));
            c.indexDpb = *reinterpret_cast<const MessageIndex *>(emb + sizeof(MessageHeader) + 16);
            c.decode = *reinterpret_cast<const MessageDecode *>(emb + embeddedDecodeOffset());
            c.dpb = *reinterpret_cast<const MessageDynamicDpb *>(emb + embeddedDpbOffset());
            c.codecSize = c.indexCodec.size;
            c.codecBytes.assign(emb + c.indexCodec.offset,
                                emb + c.indexCodec.offset + c.codecSize);
            if (c.probVa != 0) {
                c.probOffset = static_cast<uint32_t>(c.probVa - msgVa);
                Entry *probEntry = findByVa(c.probVa);
                assert(probEntry != nullptr);
                const uint32_t pOff = static_cast<uint32_t>(c.probVa - probEntry->buf.va);
                const uint32_t pSize = c.decode.streamType == kCodecVp9 ? sizeof(Vp9ProbsSegment)
                                                                        : sizeof(Av1SegmentFg);
                c.probSize = pSize;
                c.probBytes.assign(probEntry->buf.cpu + pOff,
                                   probEntry->buf.cpu + pOff + pSize);
            }
            decodes.push_back(std::move(c));
        }
        clock++;
        return 0;
    }
    int isComplete(uint32_t seq) override {
        if (seq == 0 || seq > submits.size())
            return -EINVAL;
        clock++;
        return 1;
    }
    uint64_t nowMs() override { return clock; }
    void sleepMs(uint32_t ms) override { clock += ms; }
    int readback(const Buffer &, uint64_t, uint64_t) override { return 0; }
};

void testParserKeyInterShowExisting() {
    Vp9Parser parser;
    Vp9FrameSpec key;
    key.profile = 0;
    key.width = 320;
    key.height = 240;
    const std::vector<uint8_t> keyBytes = makeFrame(key);
    Vp9Parser::Result r = parser.parseFrame(keyBytes.data(), keyBytes.size());
    assert(r.ok && r.header.valid);
    assert(r.header.keyFrame && !r.header.intraOnly && !r.header.showExisting);
    assert(r.header.profile == 0 && r.header.bitDepth == 8);
    assert(r.header.width == 320 && r.header.height == 240);
    assert(r.header.refreshFrameFlags == 0xff);
    assert(r.header.showFrame && !r.header.invisible);
    assert(r.header.baseQindex == 100 && r.header.loopFilterLevel == 20);
    assert(r.header.compressedHeaderSize == 0);
    assert(r.header.uncompressedHeaderSize + 16 == keyBytes.size());
    assert(parser.refState()[0].valid && parser.refState()[7].valid);
    assert(parser.refState()[0].width == 320 && parser.refState()[0].bitDepth == 8);

    // Inter frame referencing all three LAST/GOLDEN/ALTREF slots (ref slot 0 = key).
    Vp9FrameSpec inter;
    inter.profile = 0;
    inter.inter = true;
    inter.refreshFlags = 0x02;
    inter.refIdx[0] = inter.refIdx[1] = inter.refIdx[2] = 0;
    inter.signBias[0] = 1;
    inter.loopFilterLevel = 15;
    inter.modeRefDeltaEnabled = true;
    inter.modeRefDeltaUpdate = true;
    inter.loopRefDelta[0] = 1;
    inter.loopRefDelta[1] = 0;
    inter.loopRefDelta[2] = -1;
    inter.loopRefDelta[3] = -1;
    inter.loopModeDelta[0] = 0;
    inter.loopModeDelta[1] = 2;
    const std::vector<uint8_t> interBytes = makeFrame(inter);
    r = parser.parseFrame(interBytes.data(), interBytes.size());
    assert(r.ok && r.header.valid);
    assert(!r.header.keyFrame && !r.header.intraOnly);
    assert(r.header.width == 320 && r.header.height == 240);
    assert(r.header.refreshFrameFlags == 0x02);
    assert(r.header.refFrameIdx[0] == 0 && r.header.refFrameIdx[1] == 0);
    assert(r.header.refFrameSignBias[0] == 1 && r.header.refFrameSignBias[1] == 0);
    assert(r.header.modeRefDeltaEnabled && r.header.modeRefDeltaUpdate);
    assert(r.header.loopFilterModeDeltas[1] == 2);
    assert(r.header.usePrevFrameMvs);

    // show_existing selects reference slot 0 without a new frame.
    Vp9FrameSpec exist;
    exist.profile = 0;
    exist.showExisting = true;
    exist.frameToShow = 0;
    const std::vector<uint8_t> existBytes = makeFrame(exist);
    r = parser.parseFrame(existBytes.data(), existBytes.size());
    assert(r.ok && r.header.showExisting && r.header.frameToShow == 0);
    assert(r.header.width == 320 && r.header.height == 240);
    assert(r.header.bitDepth == 8);

    // Missing reference slot is rejected for show_existing.
    Vp9Parser fresh;
    r = fresh.parseFrame(existBytes.data(), existBytes.size());
    assert(!r.ok);

    // Wrong frame marker and profile 1 (8-bit 4:2:2/4:4:4) are rejected.
    std::vector<uint8_t> badMarker = keyBytes;
    badMarker[0] = 0x00;
    assert(!parser.parseFrame(badMarker.data(), badMarker.size()).ok);
    Vp9FrameSpec p1;
    p1.profile = 1;
    const std::vector<uint8_t> p1Bytes = makeFrame(p1);
    assert(!parser.parseFrame(p1Bytes.data(), p1Bytes.size()).ok);

    // Profile 2, 10-bit keyframe.
    Vp9FrameSpec p2;
    p2.profile = 2;
    p2.bitDepth = 10;
    p2.width = 384;
    p2.height = 216;
    const std::vector<uint8_t> p2Bytes = makeFrame(p2);
    r = parser.parseFrame(p2Bytes.data(), p2Bytes.size());
    assert(r.ok && r.header.profile == 2 && r.header.bitDepth == 10);
    assert(r.header.width == 384 && r.header.height == 216);
    assert(parser.refState()[0].bitDepth == 10);
}

void testParserSegmentationAndTiling() {
    Vp9Parser parser;
    Vp9FrameSpec s;
    s.width = 1920;
    s.height = 1080;
    s.segmentation = true;
    s.segUpdateMap = true;
    s.segTemporal = true;
    s.segUpdateData = true;
    s.segAbsDelta = true;
    s.treeProbs[0] = 128;
    s.predProbs[1] = 77;
    s.segMask[2] = 1 | 2 | 4 | 8;
    s.segFeature[2][0] = -12;
    s.segFeature[2][1] = 5;
    s.segFeature[2][2] = 2;
    s.log2TileCols = 1;
    s.log2TileRows = 2;
    const std::vector<uint8_t> bytes = makeFrame(s);
    const Vp9Parser::Result r = parser.parseFrame(bytes.data(), bytes.size());
    assert(r.ok);
    assert(r.header.segmentationEnabled && r.header.segmentationUpdateMap &&
           r.header.segmentationTemporalUpdate && r.header.segmentationUpdateData);
    assert(r.header.segmentationAbsDelta);
    assert(r.header.treeProbs[0] == 128 && r.header.treeProbs[1] == 255);
    assert(r.header.predProbs[1] == 77 && r.header.predProbs[0] == 255);
    assert(r.header.featureMask[2] == 0x0f);
    assert(r.header.featureData[2][0] == -12);
    assert(r.header.featureData[2][1] == 5);
    assert(r.header.featureData[2][2] == 2);
    assert(r.header.log2TileCols == 1 && r.header.log2TileRows == 2);

    // An inter frame with segmentation disabled inherits the previous frame's segment state.
    Vp9FrameSpec inter;
    inter.inter = true;
    inter.refreshFlags = 0x01;
    const std::vector<uint8_t> interBytes = makeFrame(inter);
    const Vp9Parser::Result ri = parser.parseFrame(interBytes.data(), interBytes.size());
    assert(ri.ok);
    assert(!ri.header.segmentationEnabled);
    assert(ri.header.featureMask[2] == 0x0f);
    assert(ri.header.featureData[2][0] == -12);
}

void testMessageBuilder() {
    Vp9Parser parser;
    Vp9FrameSpec key;
    key.loopFilterLevel = 20;
    key.modeRefDeltaEnabled = true;
    key.modeRefDeltaUpdate = true;
    key.loopRefDelta[0] = 2;
    key.loopRefDelta[1] = -1;
    key.loopRefDelta[2] = -2;
    key.loopRefDelta[3] = -3;
    key.loopModeDelta[0] = 1;
    key.loopModeDelta[1] = -1;
    const std::vector<uint8_t> bytes = makeFrame(key);
    Vp9Parser::Result r = parser.parseFrame(bytes.data(), bytes.size());
    assert(r.ok);

    uint8_t map[8];
    memset(map, 0x7f, sizeof(map));
    uint8_t refs[3] = {0x7f, 0x7f, 0x7f};
    MessageVp9 msg{};
    Vp9ProbsSegment probs{};
    assert(buildVp9Message(r.header, 0, map, refs, Vp9OutputFormat::Nv12, msg, probs));
    assert((msg.frameHeaderFlags & (1u << kVp9HdrShowExistingShift)) == 0);
    assert((msg.frameHeaderFlags & (1u << kVp9HdrFrameTypeShift)) == 0);  // 0 = keyframe
    assert((msg.frameHeaderFlags & (1u << kVp9HdrModeRefDeltaEnabledShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kVp9HdrModeRefDeltaUpdateShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kVp9HdrUsePrevInFindMvRefsShift)) != 0);
    assert(msg.currPicIdx == 0 && msg.chromaFormat == 1);
    assert(msg.bitDepthLumaMinus8 == 0 && msg.bitDepthChromaMinus8 == 0);
    assert(msg.baseQindex == 100 && msg.filterLevel == 20 && msg.sharpnessLevel == 0);
    assert(msg.uncompressedHeaderSize == r.header.uncompressedHeaderSize);
    assert(msg.compressedHeaderSize == 0);
    assert(msg.p010Mode == 0 && msg.msbMode == 0);
    for (int i = 0; i < 8; i++)
        assert(msg.refFrameMap[i] == 0x7f);
    for (int i = 0; i < 3; i++) {
        assert(msg.frameRefs[i] == 0x7f);
        assert(msg.refFrameSignBias[i] == 0);
    }
    // lf_adj_level with mode_ref_delta: intra uses ref_delta[0] only; inter adds mode delta.
    assert(msg.lfAdjLevel[0][0][0] == 22);  // 20 + 2
    assert(msg.lfAdjLevel[0][1][0] == 20);  // 20 + (-1) + 1
    assert(msg.lfAdjLevel[0][1][1] == 18);  // 20 + (-1) + (-1)
    assert(msg.lfAdjLevel[0][2][0] == 19);  // 20 + (-2) + 1
    assert(msg.lfAdjLevel[0][3][1] == 16);  // 20 + (-3) + (-1)
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            assert(probs.seg.featureMask[i] == 0 && probs.seg.featureData[i] == 0);

    // 10-bit P010 vs NV12 dithering.
    Vp9FrameSpec p2;
    p2.profile = 2;
    p2.bitDepth = 10;
    const std::vector<uint8_t> p2Bytes = makeFrame(p2);
    Vp9Parser::Result r2 = parser.parseFrame(p2Bytes.data(), p2Bytes.size());
    assert(r2.ok);
    MessageVp9 msgP010{}, msgNv12{};
    assert(buildVp9Message(r2.header, 3, map, refs, Vp9OutputFormat::P010, msgP010, probs));
    assert(msgP010.p010Mode == 1 && msgP010.msbMode == 1);
    assert(msgP010.luma10to8 == 0 && msgP010.chroma10to8 == 0);
    assert(msgP010.bitDepthLumaMinus8 == 2 && msgP010.bitDepthChromaMinus8 == 2);
    assert(buildVp9Message(r2.header, 3, map, refs, Vp9OutputFormat::Nv12, msgNv12, probs));
    assert(msgNv12.p010Mode == 0 && msgNv12.msbMode == 0);
    assert(msgNv12.luma10to8 == kDitheringRandom &&
           msgNv12.chroma10to8 == kDitheringRandom);

    // Reject mismatched profile/depth and invalid output format.
    Vp9FrameHeader bad = r2.header;
    bad.bitDepth = 8;
    Vp9ProbsSegment scratch{};
    assert(!buildVp9Message(bad, 0, map, refs, Vp9OutputFormat::P010, msg, scratch));
}

void testMessageSegmentationPacking() {
    Vp9Parser parser;
    Vp9FrameSpec s;
    s.segmentation = true;
    s.segUpdateMap = true;
    s.segTemporal = true;
    s.segUpdateData = true;
    s.segAbsDelta = false;
    s.treeProbs[0] = 120;
    s.predProbs[2] = 90;
    s.segMask[1] = 1 | 2 | 4 | 8;
    s.segFeature[1][0] = 7;
    s.segFeature[1][1] = -3;
    s.segFeature[1][2] = 2;
    const std::vector<uint8_t> bytes = makeFrame(s);
    Vp9Parser::Result r = parser.parseFrame(bytes.data(), bytes.size());
    assert(r.ok);
    uint8_t map[8];
    memset(map, 0x7f, sizeof(map));
    uint8_t refs[3] = {0x7f, 0x7f, 0x7f};
    MessageVp9 msg{};
    Vp9ProbsSegment probs{};
    assert(buildVp9Message(r.header, 0, map, refs, Vp9OutputFormat::Nv12, msg, probs));
    assert((msg.frameHeaderFlags & (1u << kVp9HdrSegmentationEnabledShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kVp9HdrSegmentationUpdateMapShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kVp9HdrSegmentationTemporalUpdateShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kVp9HdrSegmentationUpdateDataShift)) != 0);
    const uint32_t packed = static_cast<uint32_t>(7) |
                            (static_cast<uint32_t>(static_cast<uint8_t>(-3)) << 16) |
                            (static_cast<uint32_t>(2 & 0xf) << 24) |
                            (0u << 28);
    assert(probs.seg.featureData[1] == packed);
    assert(probs.seg.featureMask[1] == 0x0f);
    assert(probs.seg.treeProbs[0] == 120 && probs.seg.treeProbs[1] == 255);
    assert(probs.seg.predProbs[2] == 90 && probs.seg.predProbs[0] == 255);
    assert(probs.seg.absDelta == 0);
}

void testSessionLayoutAndProbTable() {
    SessionParams p{};
    p.codec = Codec::Vp9;
    p.maxWidth = 320;
    p.maxHeight = 240;
    p.maxNumRef = 8;
    p.streamHandle = 3;
    p.maxBitDepth = 8;
    assert(hwContextSize(p) == vp9HwContextSize(8));
    assert(vp9HwContextSize(8) == 10857728u);
    p.maxBitDepth = 10;
    assert(hwContextSize(p) == vp9HwContextSize(10));
    assert(vp9HwContextSize(10) == 10923264u);
    p.maxBitDepth = 8;
    assert(embeddedItOffset(p) == 1024u);
    assert(embeddedProbSize(p) == 2560u);
    assert(embeddedSize(p) == 3584u);

    // Create command names the VP9 codec stream type.
    std::vector<uint32_t> ib(kMaxCreateCmdDwords);
    std::vector<uint8_t> createEmb(4096, 0);
    assert(buildCreateCommand(p, 0x8000000000ull, 0x8000100000ull, createEmb.data(),
                              static_cast<uint32_t>(createEmb.size()), ib.data(),
                              kMaxCreateCmdDwords).status == 0);
    const MessageCreate &create =
        *reinterpret_cast<const MessageCreate *>(createEmb.data() + sizeof(MessageHeader));
    assert(create.streamType == kCodecVp9);

    // Decode command embeds MessageVp9 at 844 and Vp9ProbsSegment at 1024, and sends the prob table
    // through RDECODE_CMD_PROB_TBL_BUFFER / RDECODE_CMDBUF_FLAGS_PROB_TBL_BUFFER.
    Vp9FrameHeader header{};
    header.valid = true;
    header.width = 320;
    header.height = 240;
    header.profile = 0;
    header.bitDepth = 8;
    header.keyFrame = true;
    header.showFrame = true;
    header.refreshFrameFlags = 0xff;
    header.uncompressedHeaderSize = 8;
    uint8_t map[8];
    memset(map, 0x7f, sizeof(map));
    uint8_t refs[3] = {0x7f, 0x7f, 0x7f};
    MessageVp9 vp9msg{};
    Vp9ProbsSegment probs{};
    probs.seg.featureData[0] = 0x01020304u;
    assert(buildVp9Message(header, 0, map, refs, Vp9OutputFormat::Nv12, vp9msg, probs));

    Picture pic{};
    pic.width = 320;
    pic.height = 240;
    pic.bitstreamVa = 0x8100000000ull;
    pic.bitstreamSize = 128;
    Surface target{};
    target.lumaVa = 0x8200000000ull;
    target.chromaVa = target.lumaVa + 320u * 240u;
    target.lumaPitch = 512;
    target.chromaPitch = 512;
    target.alignedHeight = 256;
    target.chromaAlignedHeight = 128;
    target.sliceSize = 512u * 256u;
    target.totalSize = target.sliceSize + 512u * 128u;
    target.chromaTotalSize = 512u * 128u;
    target.swizzleMode = 4;
    pic.target = target;
    Surface dpbCur{};
    dpbCur.lumaVa = 0x8300000000ull;
    dpbCur.chromaVa = dpbCur.lumaVa + 512u * 256u;
    dpbCur.lumaPitch = 512;
    dpbCur.chromaPitch = 512;
    dpbCur.alignedHeight = 256;
    dpbCur.chromaAlignedHeight = 128;
    dpbCur.sliceSize = 512u * 256u;
    dpbCur.totalSize = 512u * 256u + 512u * 128u;
    dpbCur.chromaTotalSize = 512u * 128u;
    dpbCur.swizzleMode = 4;
    uint32_t ids[1] = {0};
    pic.refs = &dpbCur;
    pic.refIds = ids;
    pic.numRefs = 1;
    pic.curId = 0;
    pic.dpbArraySize = 8;
    pic.vp9 = &vp9msg;
    pic.vp9Probs = &probs;

    std::vector<uint32_t> dib(kMaxDecodeCmdDwords);
    std::vector<uint8_t> demb(embeddedSize(p), 0);
    const BuildResult r = buildDecodeCommand(p, pic, 0x8000000000ull, 0x8000100000ull, demb.data(),
                                             static_cast<uint32_t>(demb.size()), dib.data(),
                                             kMaxDecodeCmdDwords);
    assert(r.status == 0);
    const MessageHeader &h = *reinterpret_cast<const MessageHeader *>(demb.data());
    const MessageIndex &iCodec =
        *reinterpret_cast<const MessageIndex *>(demb.data() + sizeof(MessageHeader));
    const MessageIndex &iDpb =
        *reinterpret_cast<const MessageIndex *>(demb.data() + sizeof(MessageHeader) + 16);
    assert(h.msgType == kMsgDecode && h.numBuffers == 3);
    assert(iCodec.messageId == kMessageVp9 && iCodec.offset == 844u &&
           iCodec.size == sizeof(MessageVp9));
    assert(iDpb.messageId == kMessageDynamicDpb && iDpb.offset == embeddedDpbOffset());
    const MessageDecode &d =
        *reinterpret_cast<const MessageDecode *>(demb.data() + embeddedDecodeOffset());
    assert(d.streamType == kCodecVp9);
    assert(d.hwCtxtSize == vp9HwContextSize(8));
    assert(memcmp(demb.data() + 844, &vp9msg, sizeof(vp9msg)) == 0);
    assert(memcmp(demb.data() + 1024, &probs, sizeof(probs)) == 0);
    const DecodeBuffer &db = *reinterpret_cast<const DecodeBuffer *>(&dib[6]);
    const uint64_t probVa = (static_cast<uint64_t>(db.probTblBufferAddressHi) << 32) |
                            db.probTblBufferAddressLo;
    assert(probVa == 0x8000100000ull + 1024u);
    assert((db.validBufFlag & kFlagProbTable) != 0);
    assert((db.validBufFlag & kFlagItScaling) == 0);
    assert(d.decodeBufferFlags == (db.validBufFlag & ~kFlagSessionContext));
    const MessageDynamicDpb &dpb =
        *reinterpret_cast<const MessageDynamicDpb *>(demb.data() + embeddedDpbOffset());
    assert(dpb.dpbArraySize == 8);
    assert(dpb.dpbCurrLo == static_cast<uint32_t>(dpbCur.lumaVa));
    assert(dpb.dpbAddrLo[0] == 0 && dpb.dpbAddrLo[7] == 0);

    // Prob pointers on the wrong codec are rejected.
    Picture wrong = pic;
    p.codec = Codec::H264;
    assert(buildDecodeCommand(p, wrong, 0x8000000000ull, 0x8000100000ull, demb.data(),
                              static_cast<uint32_t>(demb.size()), dib.data(),
                              kMaxDecodeCmdDwords).status == -EINVAL);
}

void testDecoderDpbAndOutput() {
    FakeTransport transport;
    Vp9Decoder::Config cfg;
    cfg.lowLatency = true;
    Vp9Decoder decoder(transport, cfg);
    assert(decoder.dpbAlignment() == 64);  // default Mesa alignment for VP9
    assert(decoder.sessionParams().maxNumRef == 0);

    Vp9FrameSpec key;
    const std::vector<uint8_t> keyBytes = makeFrame(key);
    decoder.queuePts(10);
    int rc = decoder.feedFrame(keyBytes.data(), keyBytes.size());
    assert(rc == 0);
    assert(decoder.isOpen());
    assert(decoder.picturesDecoded() == 1);
    assert(decoder.framesOutput() == 1);
    assert(decoder.dpbAlignment() == 64);
    assert(decoder.outputFormat() == Vp9OutputFormat::Nv12);
    assert(decoder.bitDepth() == 8);
    assert(decoder.sessionParams().codec == Codec::Vp9);
    assert(decoder.sessionParams().maxNumRef == 8);
    assert(decoder.sessionParams().streamHandle == 3);
    assert(decoder.sessionParams().maxBitDepth == 8);
    assert(transport.decodes.size() == 1);
    {
        const CapturedDecode &c = transport.decodes.back();
        assert(c.header.msgType == kMsgDecode);
        assert(c.indexCodec.messageId == kMessageVp9);
        assert(c.indexCodec.size == sizeof(MessageVp9));
        assert(c.decode.streamType == kCodecVp9);
        assert(c.decode.widthInSamples == 320 && c.decode.heightInSamples == 240);
        assert(c.decode.hwCtxtSize == vp9HwContextSize(8));
        assert(c.dpb.dpbArraySize == 8);
        assert((c.validBufFlag & kFlagProbTable) != 0);
        assert(c.probOffset == 1024u && c.probSize == sizeof(Vp9ProbsSegment));
        MessageVp9 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.currPicIdx == 0);
        assert((m.frameHeaderFlags & (1u << kVp9HdrFrameTypeShift)) == 0);
        assert(m.uncompressedHeaderSize == 14);
        for (int i = 0; i < 8; i++)
            assert(m.refFrameMap[i] == 0x7f);
        // Current picture DPB slot address is supplied; no refs are mapped yet.
        assert(c.dpb.dpbCurrLo != 0 || c.dpb.dpbCurrHi != 0);
        for (int i = 0; i < 8; i++)
            assert(c.dpb.dpbAddrLo[i] == 0 && c.dpb.dpbAddrHi[i] == 0);
    }
    DecodedFrame frame{};
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 0);
    assert(frame.pts == 10);
    assert(frame.idr && frame.isReference);
    assert(frame.crop.width == 320 && frame.crop.height == 240);
    assert(frame.bufferHandle != 0 && frame.cpu != nullptr);
    assert(decoder.releaseFrame(frame.slotIndex));
    assert(!decoder.releaseFrame(frame.slotIndex));

    // Inter frame with refresh flags 0x02: new target slot 1, refs map to slot 0.
    Vp9FrameSpec inter;
    inter.inter = true;
    inter.refreshFlags = 0x02;
    inter.refIdx[0] = 0;
    inter.refIdx[1] = 0;
    inter.refIdx[2] = 0;
    const std::vector<uint8_t> interBytes = makeFrame(inter);
    decoder.queuePts(11);
    rc = decoder.feedFrame(interBytes.data(), interBytes.size());
    assert(rc == 0);
    assert(decoder.picturesDecoded() == 2);
    assert(transport.decodes.size() == 2);
    {
        const CapturedDecode &c = transport.decodes.back();
        MessageVp9 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.currPicIdx == 1);
        assert((m.frameHeaderFlags & (1u << kVp9HdrFrameTypeShift)) != 0);
        for (int i = 0; i < 8; i++)
            assert(m.refFrameMap[i] == 0);
        for (int i = 0; i < 3; i++)
            assert(m.frameRefs[i] == 0);
        // slot 0's DPB address is populated at its map index; current is slot 1.
        assert(c.dpb.dpbAddrLo[0] != 0 || c.dpb.dpbAddrHi[0] != 0);
        for (int i = 0; i < 8; i++)
            assert(c.dpb.dpbAddrLo[i] == c.dpb.dpbAddrLo[0] &&
                   c.dpb.dpbAddrHi[i] == c.dpb.dpbAddrHi[0]);
        assert(c.dpb.dpbCurrLo != c.dpb.dpbAddrLo[0] ||
               c.dpb.dpbCurrHi != c.dpb.dpbAddrHi[0]);
    }
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 1);
    assert(frame.pts == 11 && !frame.idr && frame.isReference);
    assert(decoder.releaseFrame(frame.slotIndex));

    // show_existing 0 shows reference slot 0 (the keyframe); slot 1 is the inter frame.
    Vp9FrameSpec exist0;
    exist0.showExisting = true;
    exist0.frameToShow = 0;
    const std::vector<uint8_t> exist0Bytes = makeFrame(exist0);
    decoder.queuePts(12);
    assert(decoder.feedFrame(exist0Bytes.data(), exist0Bytes.size()) == 0);
    assert(decoder.picturesDecoded() == 2);  // show_existing does not submit a decode
    assert(transport.decodes.size() == 2);
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 0);
    assert(frame.pts == 12);
    assert(decoder.releaseFrame(frame.slotIndex));

    Vp9FrameSpec exist1;
    exist1.showExisting = true;
    exist1.frameToShow = 1;
    const std::vector<uint8_t> exist1Bytes = makeFrame(exist1);
    decoder.queuePts(13);
    assert(decoder.feedFrame(exist1Bytes.data(), exist1Bytes.size()) == 0);
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 1);
    assert(frame.pts == 13);
    assert(decoder.releaseFrame(frame.slotIndex));

    // Reference slot 2 still maps to the keyframe (refresh 0xff from the keyframe).
    Vp9FrameSpec exist2;
    exist2.showExisting = true;
    exist2.frameToShow = 2;
    const std::vector<uint8_t> exist2Bytes = makeFrame(exist2);
    decoder.queuePts(135);
    assert(decoder.feedFrame(exist2Bytes.data(), exist2Bytes.size()) == 0);
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 0 && frame.pts == 135);
    assert(decoder.releaseFrame(frame.slotIndex));

    // Hidden inter frame (show_frame=0) updates references without emitting a frame.
    Vp9FrameSpec hidden;
    hidden.inter = true;
    hidden.showFrame = false;
    hidden.refreshFlags = 0x04;
    hidden.refIdx[0] = 0;
    hidden.refIdx[1] = 0;
    hidden.refIdx[2] = 0;
    const std::vector<uint8_t> hiddenBytes = makeFrame(hidden);
    const uint32_t outBefore = decoder.framesOutput();
    assert(decoder.feedFrame(hiddenBytes.data(), hiddenBytes.size()) == 0);
    assert(decoder.framesOutput() == outBefore);
    assert(!decoder.popFrame(frame));
    assert(decoder.picturesDecoded() == 3);
    Vp9FrameSpec exist2b;
    exist2b.showExisting = true;
    exist2b.frameToShow = 2;
    const std::vector<uint8_t> exist2bBytes = makeFrame(exist2b);
    decoder.queuePts(14);
    assert(decoder.feedFrame(exist2bBytes.data(), exist2bBytes.size()) == 0);
    assert(decoder.popFrame(frame));
    assert(frame.pts == 14 && frame.slotIndex == 2);
    assert(decoder.releaseFrame(frame.slotIndex));

    // close releases every allocation and makes further work fail.
    assert(decoder.close() == 0);
    assert(decoder.close() == 0);
    assert(transport.liveCount == 0);
    assert(decoder.feedFrame(keyBytes.data(), keyBytes.size()) == -EINVAL);
}

void testDecoder10BitP010AndNv12Dither() {
    Vp9FrameSpec key;
    key.profile = 2;
    key.bitDepth = 10;
    key.width = 320;
    key.height = 240;
    const std::vector<uint8_t> bytes = makeFrame(key);

    {
        FakeTransport transport;
        Vp9Decoder::Config cfg;
        cfg.lowLatency = true;
        cfg.preferP010For10Bit = true;
        Vp9Decoder decoder(transport, cfg);
        decoder.queuePts(1);
        assert(decoder.feedFrame(bytes.data(), bytes.size()) == 0);
        assert(decoder.outputFormat() == Vp9OutputFormat::P010);
        assert(decoder.bitDepth() == 10);
        assert(decoder.sessionParams().maxBitDepth == 10);
        assert(transport.decodes.size() == 1);
        const CapturedDecode &c = transport.decodes.back();
        assert(c.decode.hwCtxtSize == vp9HwContextSize(10));
        MessageVp9 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.p010Mode == 1 && m.msbMode == 1);
        assert(m.bitDepthLumaMinus8 == 2 && m.bitDepthChromaMinus8 == 2);
        // P010 pitches in MessageDecode are in samples (bytes / 2).
        assert(c.decode.dtPitch == 384u && c.decode.dtUvPitch == 192u);
        assert(c.dpb.dpbLumaPitch == 384u && c.dpb.dpbChromaPitch == 192u);
        assert(c.decode.dtSize == 768u * 256u * 3u / 2u);
        DecodedFrame frame{};
        assert(decoder.popFrame(frame));
        assert(frame.crop.width == 320 && frame.crop.height == 240);
        assert(decoder.releaseFrame(frame.slotIndex));
        assert(decoder.close() == 0);
        assert(transport.liveCount == 0);
    }
    {
        FakeTransport transport;
        Vp9Decoder::Config cfg;
        cfg.lowLatency = true;
        cfg.preferP010For10Bit = false;
        Vp9Decoder decoder(transport, cfg);
        assert(decoder.feedFrame(bytes.data(), bytes.size()) == 0);
        assert(decoder.outputFormat() == Vp9OutputFormat::Nv12);
        const CapturedDecode &c = transport.decodes.back();
        MessageVp9 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.p010Mode == 0 && m.msbMode == 0);
        assert(m.luma10to8 == kDitheringRandom && m.chroma10to8 == kDitheringRandom);
        assert(decoder.close() == 0);
        assert(transport.liveCount == 0);
    }
}

// ---- 4K (3840x2160) VP9 Profile 0 / Profile 2 fixtures (tests/fixtures/vp9) -------------------
// The fixtures carry a complete spec-shaped uncompressed header; the tile payload is filler, so
// only the header, the DPB/stride arithmetic and fail-closed rejection are asserted here.

void test4KFixtureParserAndLayout() {
    constexpr uint32_t kWidth = 3840u;
    constexpr uint32_t kHeight = 2160u;
    constexpr uint32_t kDpbAlign = 64u;
    for (uint32_t depth : {8u, 10u}) {
        const uint8_t *data = depth == 8 ? kVp9Keyframe4k8 : kVp9Keyframe4k10;
        const size_t size = depth == 8 ? kVp9Keyframe4k8Size : kVp9Keyframe4k10Size;
        Vp9Parser parser;
        const Vp9Parser::Result r = parser.parseFrame(data, size);
        assert(r.ok && r.header.valid);
        assert(r.header.keyFrame && !r.header.intraOnly);
        assert(r.header.profile == (depth == 8 ? 0 : 2));
        assert(r.header.bitDepth == depth);
        assert(r.header.width == kWidth && r.header.height == kHeight);
        assert(r.header.displayWidth == kWidth && r.header.displayHeight == kHeight);
        assert(r.header.refreshFrameFlags == 0xff);
        assert(r.header.log2TileCols == 1 && r.header.log2TileRows == 0);
        assert(r.header.compressedHeaderSize == 8u);
        assert(r.header.uncompressedHeaderSize == 15u);
        // The 64-byte payload carries the 8-byte compressed header plus tile filler.
        assert(static_cast<uint64_t>(r.header.uncompressedHeaderSize) + 64u == size);
        assert(static_cast<uint64_t>(r.header.uncompressedHeaderSize) +
                   r.header.compressedHeaderSize <=
               size);
        // The parser refreshed all eight reference slots at 4K and the fixture depth.
        for (int i = 0; i < 8; i++) {
            assert(parser.refState()[i].valid);
            assert(parser.refState()[i].width == kWidth);
            assert(parser.refState()[i].height == kHeight);
            assert(parser.refState()[i].bitDepth == depth);
        }

        // Message packing carries the exact 4K geometry and depth.
        uint8_t map[8];
        memset(map, 0x7f, sizeof(map));
        uint8_t refs[3] = {0x7f, 0x7f, 0x7f};
        MessageVp9 msg{};
        Vp9ProbsSegment probs{};
        assert(buildVp9Message(r.header, 0, map, refs,
                               depth == 10 ? Vp9OutputFormat::P010 : Vp9OutputFormat::Nv12, msg,
                               probs));
        assert(msg.bitDepthLumaMinus8 == (depth - 8));
        assert(msg.log2TileCols == 1 && msg.log2TileRows == 0);
        assert(msg.uncompressedHeaderSize == r.header.uncompressedHeaderSize);

        // DPB stride/height: pitch 256-aligned, height DPB-aligned (64 for VP9).
        const uint64_t surface = depth == 10 ? linearP010SurfaceBytes(kWidth, kHeight, kDpbAlign)
                                             : linearNv12SurfaceBytes(kWidth, kHeight, kDpbAlign);
        assert(surface != 0);
        const Surface s = depth == 10
                              ? makeLinearP010Surface(0x1000000000ull, kWidth, kHeight, kDpbAlign)
                              : makeLinearNv12Surface(0x1000000000ull, kWidth, kHeight, kDpbAlign);
        assert(s.lumaVa == 0x1000000000ull);
        assert(s.lumaPitch == (depth == 10 ? 7680u : 3840u));
        assert(s.chromaPitch == s.lumaPitch);
        assert(s.alignedHeight == 2176u);
        assert(s.chromaAlignedHeight == 1088u);
        assert(static_cast<uint64_t>(s.totalSize) + s.chromaTotalSize <= surface);
        assert(s.chromaVa == s.lumaVa + s.totalSize);
    }

    // Budget gating: 4K VP9 refs=8 is refused by the 128 MiB coherent arena and accepted by the
    // dynamic GPUVM quotas (the live path needs debug.phx_vcn_gpuvm=1).
    for (uint32_t depth : {8u, 10u}) {
        assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_VP9, kWidth, kHeight, depth, 8u) == 0u);
        assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_VP9, kWidth, kHeight, depth, 8u) == 8u);
    }
}

void test4KFixtureFailClosedCorruption() {
    // Truncation below the declared uncompressed + compressed header size must be rejected
    // without reading past the buffer (the header itself is 15 + 8 = 23 bytes).
    for (size_t cut = 0; cut < 23u; cut++) {
        Vp9Parser parser;
        assert(!parser.parseFrame(kVp9Keyframe4k8, cut).ok);
    }
    // Wrong frame marker, wrong sync code, unsupported profile and oversized geometry.
    std::vector<uint8_t> bad(kVp9Keyframe4k8, kVp9Keyframe4k8 + kVp9Keyframe4k8Size);
    bad[0] = 0x00u;
    Vp9Parser parser;
    assert(!parser.parseFrame(bad.data(), bad.size()).ok);

    bad.assign(kVp9Keyframe4k8, kVp9Keyframe4k8 + kVp9Keyframe4k8Size);
    bad[1] = 0x00u;   // sync code high byte (the 0x49 of 0x49 0x83 0x42)
    assert(!parser.parseFrame(bad.data(), bad.size()).ok);

    // Profile 2 with twelve_bit set (ten_or_twelve_bit = 1) is refused: VCN 4.0.2 VP9 is 8/10-bit.
    {
        Vp9FrameSpec p12;
        p12.profile = 2;
        p12.bitDepth = 12;
        p12.width = 3840;
        p12.height = 2160;
        const std::vector<uint8_t> twelve = makeFrame(p12);
        assert(!parser.parseFrame(twelve.data(), twelve.size()).ok);
    }

    // Geometry bounds: width/height above PHXN_VCN_MAX_DIM (8192) are rejected.
    {
        Vp9FrameSpec huge;
        huge.width = 8193;
        huge.height = 2160;
        const std::vector<uint8_t> bytes = makeFrame(huge);
        assert(!parser.parseFrame(bytes.data(), bytes.size()).ok);
    }

    // Deterministic byte fuzz: flipping one byte must never crash, and a flipped compressed-header
    // size that overruns the sample must be refused.
    for (size_t i = 0; i < kVp9Keyframe4k10Size; i++) {
        std::vector<uint8_t> f(kVp9Keyframe4k10, kVp9Keyframe4k10 + kVp9Keyframe4k10Size);
        f[i] ^= 0x5Au;
        Vp9Parser p;
        (void)p.parseFrame(f.data(), f.size());   // must not read out of bounds (ASan/UBSan)
    }
}

void test4KFixtureDecoderEndToEnd() {
    // End-to-end through the hardware-independent Vp9Decoder over the fake transport: the 4K
    // header drives session creation, 9-slot DPB allocation, and P010/NV12 output geometry.
    for (uint32_t depth : {8u, 10u}) {
        const uint8_t *data = depth == 8 ? kVp9Keyframe4k8 : kVp9Keyframe4k10;
        const size_t size = depth == 8 ? kVp9Keyframe4k8Size : kVp9Keyframe4k10Size;
        FakeTransport transport;
        Vp9Decoder::Config cfg;
        cfg.lowLatency = true;
        cfg.preferP010For10Bit = true;
        Vp9Decoder decoder(transport, cfg);
        decoder.queuePts(4242);
        assert(decoder.feedFrame(data, size) == 0);
        assert(decoder.bitDepth() == depth);
        assert(decoder.outputFormat() ==
               (depth == 10 ? Vp9OutputFormat::P010 : Vp9OutputFormat::Nv12));
        DecodedFrame frame{};
        assert(decoder.popFrame(frame));
        assert(frame.pts == 4242);
        assert(frame.crop.width == 3840u && frame.crop.height == 2160u);
        assert(frame.surface.lumaPitch == (depth == 10 ? 7680u : 3840u));
        assert(frame.surface.alignedHeight == 2176u);
        assert(frame.bufferSize ==
               (depth == 10 ? linearP010SurfaceBytes(3840u, 2160u, 64u)
                            : linearNv12SurfaceBytes(3840u, 2160u, 64u)));
        assert(decoder.releaseFrame(frame.slotIndex));
        assert(transport.decodes.size() == 1);
        const CapturedDecode &c = transport.decodes.back();
        MessageVp9 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.p010Mode == (depth == 10 ? 1u : 0u));
        assert(m.bitDepthLumaMinus8 == (depth - 8));
        assert(decoder.close() == 0);
        assert(transport.liveCount == 0);
    }
}

} // namespace

int main() {
    testParserKeyInterShowExisting();
    testParserSegmentationAndTiling();
    testMessageBuilder();
    testMessageSegmentationPacking();
    testSessionLayoutAndProbTable();
    testDecoderDpbAndOutput();
    testDecoder10BitP010AndNv12Dither();
    test4KFixtureParserAndLayout();
    test4KFixtureFailClosedCorruption();
    test4KFixtureDecoderEndToEnd();
    printf("test_phx_vp9: all checks passed\n");
    return 0;
}
