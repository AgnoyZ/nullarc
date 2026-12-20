//
//  test_phx_av1.cpp — offline AV1 OBU parser, MessageAv1/Av1SegmentFg builder, session layout and
//  end-to-end Av1Decoder DPB tests. Pure CPU over a fake transport.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "phxbringup/PhxVcnABI.h"
#include "vcn/phx_av1_decoder.h"
#include "vcn/phx_av1_parser.h"
#include "vcn/phx_av1_probs.h"
#include "vcn/phx_av1_vcn.h"
#include "vcn/phx_vcn_session.h"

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
    void su(int32_t v, uint32_t totalBits) {
        // AV1 su(n): sign bit first, then n-1 magnitude bits.
        bit(v < 0 ? 1u : 0u);
        const uint32_t mag = v < 0 ? static_cast<uint32_t>(-v) : static_cast<uint32_t>(v);
        if (totalBits > 1)
            u(mag, totalBits - 1u);
    }
    void byteAlign() {
        while (bits != 0)
            bit(0);
    }
};

std::vector<uint8_t> obu(uint8_t type, const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> out;
    out.push_back(static_cast<uint8_t>((type << 3) | 0x02u));
    size_t n = payload.size();
    do {
        uint8_t b = static_cast<uint8_t>(n & 0x7fu);
        n >>= 7;
        if (n)
            b |= 0x80u;
        out.push_back(b);
    } while (n);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> concat(std::vector<uint8_t> a, const std::vector<uint8_t> &b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

struct SeqSpec {
    uint32_t width = 320;
    uint32_t height = 240;
    bool highBitdepth = false;
    bool enableCdef = false;
    bool enableRestoration = false;
    bool enableWarpedMotion = false;
    bool filmGrain = false;
    bool enableOrderHint = true;
};

std::vector<uint8_t> makeSeqPayload(const SeqSpec &s) {
    BitWriter w;
    w.u(0, 3);   // seq_profile = 0 (Main)
    w.bit(0);    // still_picture
    w.bit(0);    // reduced_still_picture_header
    w.bit(0);    // timing_info_present_flag
    w.bit(0);    // initial_display_delay_present_flag
    w.u(0, 5);   // operating_points_cnt_minus_1
    w.u(0, 12);  // operating_point_idc[0]
    w.u(5, 5);   // seq_level_idx[0] (<= 7 so no seq_tier bit)
    w.u(15, 4);  // frame_width_bits_minus_1
    w.u(15, 4);  // frame_height_bits_minus_1
    w.u(s.width - 1u, 16);
    w.u(s.height - 1u, 16);
    w.bit(0);    // frame_id_numbers_present_flag
    w.bit(0);    // use_128x128_superblock
    w.bit(0);    // enable_filter_intra
    w.bit(0);    // enable_intra_edge_filter
    w.bit(0);    // enable_interintra_compound
    w.bit(0);    // enable_masked_compound
    w.bit(s.enableWarpedMotion ? 1u : 0u);
    w.bit(0);    // enable_dual_filter
    w.bit(s.enableOrderHint ? 1u : 0u);
    if (s.enableOrderHint) {
        w.bit(0);  // enable_jnt_comp
        w.bit(0);  // enable_ref_frame_mvs
    }
    w.bit(0);  // choose_screen_content_tools
    w.bit(0);  // seq_force_screen_content_tools = 0
    if (s.enableOrderHint)
        w.u(2, 3);  // order_hint_bits_minus_1 = 2 -> 3 bits
    w.bit(0);  // enable_superres
    w.bit(s.enableCdef ? 1u : 0u);
    w.bit(s.enableRestoration ? 1u : 0u);
    w.bit(s.highBitdepth ? 1u : 0u);
    w.bit(0);  // mono_chrome
    w.bit(0);  // color_description_present_flag
    w.bit(0);  // color_range
    w.u(0, 2); // chroma_sample_position
    w.bit(0);  // separate_uv_delta_q
    w.bit(s.filmGrain ? 1u : 0u);
    w.bit(1);    // trailing_bits(): mandatory single 1 bit before byte alignment
    w.byteAlign();
    return w.bytes;
}

std::vector<uint8_t> makeSeqObu(const SeqSpec &s) { return obu(1, makeSeqPayload(s)); }

struct FrameSpec {
    bool inter = false;
    bool showFrame = true;
    uint8_t orderHint = 0;
    uint8_t refreshFlags = 0xff;
    uint8_t refIdx[7] = {0, 0, 0, 0, 0, 0, 0};
    uint8_t interpolationFilter = 0;
    uint8_t baseQ = 100;
    uint8_t loopFilter[4] = {10, 10, 10, 10};
    uint8_t sharpness = 0;
    bool loopFilterDeltaEnabled = false;
    bool loopFilterDeltaUpdate = false;
    bool reducedTxSet = false;
    bool referenceSelect = false;
    bool globalMotionFirst = false;

    // Optional feature bits (only when the sequence enables them).
    bool cdef = false;
    uint8_t cdefDampingMinus3 = 0;
    uint8_t cdefBits = 0;
    uint8_t cdefY[8][2] = {};
    uint8_t cdefUv[8][2] = {};

    bool restoration = false;
    uint8_t restorationType[3] = {};
    uint8_t lrUnitShift = 0;

    bool segmentation = false;
    int8_t segAltQ[8] = {};
    bool segAltQEnabled[8] = {};
    uint8_t segGlobalMvRef[8] = {};
    bool segGlobalMvRefEnabled[8] = {};

    bool filmGrain = false;
    uint16_t grainSeed = 0;
    uint8_t numYPoints = 0;
    uint8_t scalingPointsY[14][2] = {};
    bool chromaFromLuma = false;
    uint8_t grainScalingMinus8 = 0;
    uint8_t arCoeffLag = 0;
    int8_t arCoeffY[24] = {};
    int8_t arCoeffCb[25] = {};
    int8_t arCoeffCr[25] = {};
    uint8_t arCoeffShiftMinus6 = 0;
    uint8_t grainScaleShift = 0;
    bool overlap = false;
    bool clip = false;

    uint8_t tileBytes[16] = {0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc,
                             0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    uint32_t tileBytesCount = 16;
};

struct FrameBuildOpts {
    SeqSpec seq;
    FrameSpec frame;
};

std::vector<uint8_t> makeFramePayload(const FrameBuildOpts &o) {
    const SeqSpec &seq = o.seq;
    const FrameSpec &f = o.frame;
    BitWriter w;
    w.bit(0);  // show_existing_frame
    w.u(f.inter ? 1u : 0u, 2);  // frame_type: 0 KEY, 1 INTER
    w.bit(f.showFrame ? 1u : 0u);
    if (!f.showFrame)
        w.bit(0);  // showable_frame
    if (f.inter)
        w.bit(0);  // error_resilient_mode
    w.bit(0);      // disable_cdf_update
    // screen content tools forced off by sequence; no bit.
    w.bit(0);      // frame_size_override_flag
    if (seq.enableOrderHint)
        w.u(f.orderHint, 3);
    if (f.inter)
        w.u(7, 3);  // primary_ref_frame = PRIMARY_REF_NONE
    if (f.inter)
        w.u(f.refreshFlags, 8);
    // Frame size from sequence max dimensions; render size equal.
    w.bit(0);  // render_and_frame_size_different
    if (f.inter) {
        w.bit(0);  // frame_refs_short_signaling
        for (int i = 0; i < 7; i++)
            w.u(f.refIdx[i], 3);
        w.bit(0);  // allow_high_precision_mv
        w.bit(0);  // interpolation_filter not switchable
        w.u(f.interpolationFilter, 2);
        w.bit(0);  // is_motion_mode_switchable
    }
    w.bit(0);      // disable_frame_end_update_cdf
    // tile_info: uniform spacing, log2 cols 0, log2 rows 0
    w.bit(1);
    w.bit(0);
    w.bit(0);
    // quantization_params
    w.u(f.baseQ, 8);
    w.bit(0);  // delta_q_y_dc present
    w.bit(0);  // delta_q_u_dc present
    w.bit(0);  // delta_q_u_ac present
    w.bit(0);  // using_qmatrix
    // segmentation_params
    w.bit(f.segmentation ? 1u : 0u);
    if (f.segmentation) {
        // primary_ref_frame == PRIMARY_REF_NONE -> update_map/temporal/data implied true.
        static const uint8_t kBits[8] = {8, 6, 6, 6, 6, 3, 0, 0};
        static const uint8_t kSign[8] = {1, 1, 1, 1, 1, 0, 0, 0};
        for (int i = 0; i < 8; i++) {
            for (int j = 0; j < 8; j++) {
                bool en = false;
                int32_t val = 0;
                if (j == 0 && f.segAltQEnabled[i]) {
                    en = true;
                    val = f.segAltQ[i];
                } else if (j == 5 && f.segGlobalMvRefEnabled[i]) {
                    en = true;
                    val = f.segGlobalMvRef[i];
                }
                w.bit(en ? 1u : 0u);
                if (!en)
                    continue;
                if (j == 5) {
                    w.u(static_cast<uint32_t>(val), kBits[j]);
                } else if (kBits[j] > 0) {
                    if (kSign[j])
                        w.su(val, 1u + kBits[j]);
                    else
                        w.u(static_cast<uint32_t>(val), kBits[j]);
                }
            }
        }
    }
    // delta_q_params / delta_lf_params
    if (f.baseQ > 0)
        w.bit(0);  // delta_q_present
    // loop_filter_params (non-lossless)
    w.u(f.loopFilter[0], 6);
    w.u(f.loopFilter[1], 6);
    if (f.loopFilter[0] != 0 || f.loopFilter[1] != 0) {
        w.u(f.loopFilter[2], 6);
        w.u(f.loopFilter[3], 6);
    }
    w.u(f.sharpness, 3);
    w.bit(f.loopFilterDeltaEnabled ? 1u : 0u);
    if (f.loopFilterDeltaEnabled) {
        w.bit(f.loopFilterDeltaUpdate ? 1u : 0u);
        // With update=false all deltas inherit defaults; no per-entry bits are read.
    }
    // cdef_params
    if (seq.enableCdef) {
        w.u(f.cdefDampingMinus3, 2);
        w.u(f.cdefBits, 2);
        const uint32_t count = 1u << f.cdefBits;
        for (uint32_t i = 0; i < count; i++) {
            w.u(f.cdefY[i][0], 4);
            w.u(f.cdefY[i][1], 2);
            w.u(f.cdefUv[i][0], 4);
            w.u(f.cdefUv[i][1], 2);
        }
    }
    // lr_params
    if (seq.enableRestoration) {
        for (int plane = 0; plane < 3; plane++)
            w.u(f.restorationType[plane], 2);
        bool usesLr = f.restorationType[0] || f.restorationType[1] || f.restorationType[2];
        if (usesLr) {
            // readIncrement(0, 2): bit 0 -> lr_unit_shift = 0; if chroma LR used,
            // lr_uv_shift bit is read.  Keep frame 4:2:0 with luma-only LR in tests unless
            // explicitly requested; parser reads lr_uv_shift only when chroma LR is used.
            if (f.restorationType[1] || f.restorationType[2])
                w.bit(f.lrUnitShift);
            else
                w.bit(0);
        }
    }
    // tx_mode: !coded_lossless -> read_increment(1, 2); bit 0 -> 1 (LARGEST)
    w.bit(0);
    if (f.inter)
        w.bit(f.referenceSelect ? 1u : 0u);  // reference_select
    // skip_mode_params: reference_select false or no order hint -> no bits
    // allow_warped_motion: sequence disables warped motion or intra frame -> no bits
    w.bit(f.reducedTxSet ? 1u : 0u);
    if (f.inter) {
        for (int ref = 0; ref < 7; ref++)
            w.bit((ref == 0 && f.globalMotionFirst) ? 1u : 0u);
    }
    // film_grain_params
    if (seq.filmGrain) {
        w.bit(f.filmGrain ? 1u : 0u);
        if (f.filmGrain) {
            w.u(f.grainSeed, 16);
            // frame_type KEY/INTRA -> update_grain implied true, no bit
            w.u(f.numYPoints, 4);
            for (uint32_t i = 0; i < f.numYPoints; i++) {
                w.u(f.scalingPointsY[i][0], 8);
                w.u(f.scalingPointsY[i][1], 8);
            }
            w.bit(f.chromaFromLuma ? 1u : 0u);
            if (!f.chromaFromLuma && !(f.numYPoints == 0)) {
                // Tests use chroma_from_luma so Cb/Cr point lists are absent.
                w.u(0, 4);
                w.u(0, 4);
            }
            w.u(f.grainScalingMinus8, 2);
            w.u(f.arCoeffLag, 2);
            const uint32_t numPosLuma = 2u * f.arCoeffLag * (f.arCoeffLag + 1u);
            uint32_t numPosChroma = numPosLuma;
            if (f.numYPoints > 0) {
                numPosChroma = numPosLuma + 1u;
                for (uint32_t i = 0; i < numPosLuma; i++)
                    w.u(static_cast<uint32_t>(f.arCoeffY[i]) + 128u, 8);
            }
            if (f.chromaFromLuma) {
                for (uint32_t i = 0; i < numPosChroma; i++)
                    w.u(static_cast<uint32_t>(f.arCoeffCb[i]) + 128u, 8);
                for (uint32_t i = 0; i < numPosChroma; i++)
                    w.u(static_cast<uint32_t>(f.arCoeffCr[i]) + 128u, 8);
            }
            w.u(f.arCoeffShiftMinus6, 2);
            w.u(f.grainScaleShift, 2);
            // no Cb/Cr points -> no cb/cr mult/offset fields
            w.bit(f.overlap ? 1u : 0u);
            w.bit(f.clip ? 1u : 0u);
        }
    }
    w.byteAlign();
    for (uint32_t i = 0; i < f.tileBytesCount; i++)
        w.bytes.push_back(f.tileBytes[i]);
    return w.bytes;
}

std::vector<uint8_t> makeFrameObu(const FrameBuildOpts &o) {
    return obu(6, makeFramePayload(o));
}

std::vector<uint8_t> makeShowExistingObu(uint8_t mapIdx) {
    BitWriter w;
    w.bit(1);  // show_existing_frame
    w.u(mapIdx, 3);
    w.byteAlign();
    return obu(3, w.bytes);
}

// ---- fake transport with decoded-message capture ----
struct CapturedDecode {
    MessageHeader header{};
    MessageIndex indexCodec{};
    MessageDecode decode{};
    MessageDynamicDpb dpb{};
    std::vector<uint8_t> codecBytes;
    uint32_t probOffset = 0;
    uint32_t probSize = 0;
    std::vector<uint8_t> probBytes;
    uint32_t validBufFlag = 0;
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

    Entry *findByVa(uint64_t va) {
        for (Entry &e : entries) {
            if (e.live && va >= e.buf.va && va < e.buf.va + e.buf.size)
                return &e;
        }
        return nullptr;
    }
    Buffer allocate(uint64_t size, uint32_t alignment) override {
        if (size == 0 || alignment == 0 || (alignment & (alignment - 1u)) != 0)
            return Buffer{};
        Entry e;
        e.mem.assign(static_cast<size_t>(size) + alignment + 64, 0);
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
            c.validBufFlag = db.validBufFlag;
            c.indexCodec = *reinterpret_cast<const MessageIndex *>(emb + sizeof(MessageHeader));
            c.decode = *reinterpret_cast<const MessageDecode *>(emb + embeddedDecodeOffset());
            c.dpb = *reinterpret_cast<const MessageDynamicDpb *>(emb + embeddedDpbOffset());
            c.codecBytes.assign(emb + c.indexCodec.offset,
                                emb + c.indexCodec.offset + c.indexCodec.size);
            const uint64_t probVa = (static_cast<uint64_t>(db.probTblBufferAddressHi) << 32) |
                                    db.probTblBufferAddressLo;
            if (probVa != 0) {
                c.probOffset = static_cast<uint32_t>(probVa - msgVa);
                Entry *probEntry = findByVa(probVa);
                assert(probEntry != nullptr);
                const uint32_t pOff = static_cast<uint32_t>(probVa - probEntry->buf.va);
                c.probSize = sizeof(Av1SegmentFg);
                c.probBytes.assign(probEntry->buf.cpu + pOff,
                                   probEntry->buf.cpu + pOff + c.probSize);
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

void testParserSequenceAndKeyInter() {
    SeqSpec seq;
    Av1Parser parser;
    // Sequence-only sample is accepted as incomplete but valid.
    std::vector<uint8_t> seqSample = makeSeqObu(seq);
    Av1Parser seqParser;
    Av1Parser::Result sr = seqParser.parseSample(seqSample.data(), seqSample.size());
    assert(sr.ok && !sr.hasFrame);
    assert(seqParser.sequenceHeader().valid);
    assert(seqParser.sequenceHeader().profile == 0);
    assert(seqParser.sequenceHeader().maxFrameWidth == 320);
    assert(seqParser.sequenceHeader().maxFrameHeight == 240);
    assert(seqParser.sequenceHeader().bitDepth == 8);
    assert(seqParser.sequenceHeader().orderHintBits == 3);

    FrameBuildOpts keyOpts;
    keyOpts.seq = seq;
    keyOpts.frame.orderHint = 0;
    keyOpts.frame.baseQ = 100;
    std::vector<uint8_t> keySample = concat(makeSeqObu(seq), makeFrameObu(keyOpts));
    Av1Parser::Result r = parser.parseSample(keySample.data(), keySample.size());
    assert(r.ok && r.hasFrame && !r.needsTileGroup);
    assert(r.header.frameType == 0 && r.header.showFrame && r.header.errorResilient);
    assert(r.header.refreshFrameFlags == 0xff);
    assert(r.header.upscaledWidth == 320 && r.header.frameHeight == 240);
    assert(r.header.frameWidth == 320 && r.header.renderWidth == 320);
    assert(r.header.tileCols == 1 && r.header.tileRows == 1);
    assert(r.header.tileColsLog2 == 0 && r.header.tileRowsLog2 == 0);
    assert(r.header.tileSizeBytes == 0xff);
    assert(r.header.tileDataSize == keyOpts.frame.tileBytesCount);
    assert(r.header.tileSizes[0] == keyOpts.frame.tileBytesCount);
    assert(r.header.tileOffsets[0] + r.header.tileSizes[0] == keySample.size());
    assert(r.header.baseQIdx == 100 && r.header.txMode == 1);
    assert(r.header.codedLossless == false && r.header.allLossless == false);
    assert(r.header.loopFilterLevel[0] == 10 && r.header.loopFilterLevel[1] == 10);
    assert(r.header.loopFilterLevel[2] == 10 && r.header.loopFilterLevel[3] == 10);
    assert(r.header.cdefBits == 0 && r.header.cdefDampingMinus3 == 0);
    assert(r.header.frameRestorationType[0] == 0);
    assert(!r.header.filmGrain.applyGrain);
    assert(parser.sequenceHeader().valid);

    // Inter frame (refresh slot 1) referencing AV1 ref slots 0..6 -> all map to keyframe.
    FrameBuildOpts interOpts;
    interOpts.seq = seq;
    interOpts.frame.inter = true;
    interOpts.frame.orderHint = 1;
    interOpts.frame.refreshFlags = 0x02;
    interOpts.frame.baseQ = 80;
    interOpts.frame.interpolationFilter = 2;
    interOpts.frame.loopFilter[0] = 5;
    interOpts.frame.loopFilter[1] = 6;
    interOpts.frame.loopFilter[2] = 7;
    interOpts.frame.loopFilter[3] = 8;
    interOpts.frame.sharpness = 3;
    interOpts.frame.reducedTxSet = true;
    std::vector<uint8_t> interSample = makeFrameObu(interOpts);
    r = parser.parseSample(interSample.data(), interSample.size());
    assert(r.ok && r.hasFrame);
    assert(r.header.frameType == 1 && r.header.showFrame);
    assert(r.header.refreshFrameFlags == 0x02);
    assert(r.header.orderHint == 1 && r.header.primaryRefFrame == 7);
    assert(r.header.upscaledWidth == 320 && r.header.frameHeight == 240);
    for (int i = 0; i < 7; i++) {
        assert(r.header.refFrameIdx[i] == 0);
        assert(r.header.refFrameSignBias[i] == 0);
    }
    assert(r.header.interpolationFilter == 2);
    assert(r.header.isMotionModeSwitchable == false);
    assert(r.header.baseQIdx == 80);
    assert(r.header.loopFilterLevel[0] == 5 && r.header.loopFilterLevel[1] == 6);
    assert(r.header.loopFilterLevel[2] == 7 && r.header.loopFilterLevel[3] == 8);
    assert(r.header.loopFilterSharpness == 3);
    assert(r.header.reducedTxSet == true);
    assert(r.header.tileDataSize == interOpts.frame.tileBytesCount);
    assert(r.header.tileOffsets[0] + r.header.tileSizes[0] == interSample.size());

    // show_existing mapIdx 0 returns the keyframe info, mapIdx 1 returns the inter frame.
    std::vector<uint8_t> exist0 = makeShowExistingObu(0);
    r = parser.parseSample(exist0.data(), exist0.size());
    assert(r.ok && r.hasFrame && r.header.showExisting);
    assert(r.header.frameToShowMapIdx == 0);
    assert(r.header.frameType == 0 && r.header.orderHint == 0);
    std::vector<uint8_t> exist1 = makeShowExistingObu(1);
    r = parser.parseSample(exist1.data(), exist1.size());
    assert(r.ok && r.hasFrame && r.header.showExisting);
    assert(r.header.frameType == 1 && r.header.orderHint == 1);
    assert(r.header.upscaledWidth == 320);

    // Fresh parser rejects show_existing for an unavailable map slot.
    Av1Parser fresh;
    std::vector<uint8_t> fs = concat(makeSeqObu(seq), makeShowExistingObu(0));
    assert(!fresh.parseSample(fs.data(), fs.size()).ok);
}

void testParser10BitAndFeatures() {
    // 10-bit sequence + keyframe.
    SeqSpec seq10;
    seq10.highBitdepth = true;
    Av1Parser p10;
    FrameBuildOpts k10;
    k10.seq = seq10;
    std::vector<uint8_t> s10 = concat(makeSeqObu(seq10), makeFrameObu(k10));
    Av1Parser::Result r = p10.parseSample(s10.data(), s10.size());
    assert(r.ok && r.hasFrame);
    assert(p10.sequenceHeader().highBitdepth && p10.sequenceHeader().bitDepth == 10);
    assert(!p10.sequenceHeader().monoChrome);

    // CDEF + loop restoration.
    SeqSpec seqFx;
    seqFx.enableCdef = true;
    seqFx.enableRestoration = true;
    Av1Parser pFx;
    FrameBuildOpts fx;
    fx.seq = seqFx;
    fx.frame.cdef = true;
    fx.frame.cdefDampingMinus3 = 2;
    fx.frame.cdefBits = 1;
    fx.frame.cdefY[0][0] = 5; fx.frame.cdefY[0][1] = 2;
    fx.frame.cdefY[1][0] = 1; fx.frame.cdefY[1][1] = 0;
    fx.frame.cdefUv[0][0] = 3; fx.frame.cdefUv[0][1] = 1;
    fx.frame.cdefUv[1][0] = 0; fx.frame.cdefUv[1][1] = 3;
    fx.frame.restoration = true;
    fx.frame.restorationType[0] = 1;  // WIENER on luma
    std::vector<uint8_t> sfx = concat(makeSeqObu(seqFx), makeFrameObu(fx));
    r = pFx.parseSample(sfx.data(), sfx.size());
    assert(r.ok && r.hasFrame);
    assert(r.header.cdefDampingMinus3 == 2 && r.header.cdefBits == 1);
    assert(r.header.cdefYPriStrength[0] == 5 && r.header.cdefYSecStrength[0] == 2);
    assert(r.header.cdefUvPriStrength[0] == 3 && r.header.cdefUvSecStrength[0] == 1);
    assert(r.header.cdefYPriStrength[1] == 1 && r.header.cdefUvSecStrength[1] == 3);
    assert(r.header.frameRestorationType[0] == 1 && r.header.frameRestorationType[1] == 0);
    assert(r.header.frameRestorationType[2] == 0);
    assert(r.header.lrUnitShift == 0 && r.header.lrUvShift == 0);
    assert(r.header.log2RestorationSizeMinus5[0] == 1);

    // Segmentation on an intra frame (PRIMARY_REF_NONE implies update_data).
    SeqSpec seqSeg;
    Av1Parser pSeg;
    FrameBuildOpts seg;
    seg.seq = seqSeg;
    seg.frame.segmentation = true;
    seg.frame.segAltQEnabled[2] = true;
    seg.frame.segAltQ[2] = -4;
    seg.frame.segGlobalMvRefEnabled[2] = true;
    seg.frame.segGlobalMvRef[2] = 2;
    std::vector<uint8_t> sseg = concat(makeSeqObu(seqSeg), makeFrameObu(seg));
    r = pSeg.parseSample(sseg.data(), sseg.size());
    assert(r.ok && r.hasFrame);
    assert(r.header.segmentationEnabled && r.header.segmentationUpdateMap &&
           r.header.segmentationTemporalUpdate == false && r.header.segmentationUpdateData);
    assert(r.header.featureMask[2] == ((1u << 0) | (1u << 5)));
    assert(r.header.featureEnabled[2][0] && r.header.featureValue[2][0] == -4);
    assert(r.header.featureEnabled[2][5] && r.header.featureValue[2][5] == 2);
    assert(r.header.featureMask[0] == 0 && r.header.featureMask[7] == 0);

    // Film grain.
    SeqSpec seqFg;
    seqFg.filmGrain = true;
    Av1Parser pFg;
    FrameBuildOpts fg;
    fg.seq = seqFg;
    fg.frame.filmGrain = true;
    fg.frame.grainSeed = 0x1234;
    fg.frame.numYPoints = 2;
    fg.frame.scalingPointsY[0][0] = 10; fg.frame.scalingPointsY[0][1] = 20;
    fg.frame.scalingPointsY[1][0] = 30; fg.frame.scalingPointsY[1][1] = 40;
    fg.frame.chromaFromLuma = true;
    fg.frame.grainScalingMinus8 = 1;
    fg.frame.arCoeffLag = 1;
    for (int i = 0; i < 4; i++)
        fg.frame.arCoeffY[i] = static_cast<int8_t>(-5 + i);
    for (int i = 0; i < 5; i++) {
        fg.frame.arCoeffCb[i] = static_cast<int8_t>(1 + i);
        fg.frame.arCoeffCr[i] = static_cast<int8_t>(-1 - i);
    }
    fg.frame.arCoeffShiftMinus6 = 0;
    fg.frame.grainScaleShift = 2;
    fg.frame.overlap = true;
    fg.frame.clip = true;
    std::vector<uint8_t> sfg = concat(makeSeqObu(seqFg), makeFrameObu(fg));
    r = pFg.parseSample(sfg.data(), sfg.size());
    assert(r.ok && r.hasFrame);
    assert(r.header.filmGrain.applyGrain);
    assert(r.header.filmGrain.grainSeed == 0x1234);
    assert(r.header.filmGrain.numYPoints == 2);
    assert(r.header.filmGrain.scalingPointsY[0][0] == 10);
    assert(r.header.filmGrain.scalingPointsY[1][1] == 40);
    assert(r.header.filmGrain.chromaScalingFromLuma);
    assert(r.header.filmGrain.numCbPoints == 0 && r.header.filmGrain.numCrPoints == 0);
    assert(r.header.filmGrain.grainScalingMinus8 == 1);
    assert(r.header.filmGrain.arCoeffLag == 1);
    assert(r.header.filmGrain.arCoeffsYPlus128[0] == -5 + 128);
    assert(r.header.filmGrain.arCoeffsCbPlus128[2] == 3 + 128);
    assert(r.header.filmGrain.arCoeffsCrPlus128[4] == -5 + 128);
    assert(r.header.filmGrain.arCoeffShiftMinus6 == 0);
    assert(r.header.filmGrain.grainScaleShift == 2);
    assert(r.header.filmGrain.overlapFlag && r.header.filmGrain.clipToRestrictedRange);
}

void testParserRejectsUnsupported() {
    // Profile 1 / 4:2:2 / 4:4:4 not supported by the Main-profile path.
    {
        BitWriter w;
        w.u(1, 3);  // profile 1
        w.bit(0); w.bit(0); w.bit(0); w.bit(0); w.u(0, 5); w.u(0, 12); w.u(5, 5);
        w.u(15, 4); w.u(15, 4); w.u(319, 16); w.u(239, 16);
        w.bit(0); w.bit(0); w.bit(0); w.bit(0);
        // parser reads interintra/masked/warped/dual order etc; enough to reach profile rejection
        w.byteAlign();
        std::vector<uint8_t> sample = obu(1, w.bytes);
        Av1Parser p;
        assert(!p.parseSample(sample.data(), sample.size()).ok);
        assert(!p.sequenceHeader().valid);
    }
    // Profile 2 (12-bit path) rejected.
    {
        BitWriter w;
        w.u(2, 3);
        w.bit(0); w.bit(0); w.bit(0); w.bit(0); w.u(0, 5); w.u(0, 12); w.u(5, 5);
        w.u(15, 4); w.u(15, 4); w.u(319, 16); w.u(239, 16);
        w.bit(0); w.bit(0); w.bit(0); w.bit(0);
        w.byteAlign();
        std::vector<uint8_t> sample = obu(1, w.bytes);
        Av1Parser p;
        assert(!p.parseSample(sample.data(), sample.size()).ok);
    }
    // Truncated OBU size / forbidden header bit / unknown OBU type.
    {
        uint8_t badForbidden[2] = {0x82, 0x00};
        Av1Parser p;
        assert(!p.parseSample(badForbidden, sizeof(badForbidden)).ok);
        uint8_t badReserved[2] = {0x03, 0x00};
        assert(!p.parseSample(badReserved, sizeof(badReserved)).ok);
        uint8_t badLen[2] = {0x0a, 0x7f};  // OBU_SEQUENCE_HEADER with size 127, no payload
        assert(!p.parseSample(badLen, sizeof(badLen)).ok);
        uint8_t badType[2] = {0x02, 0x00};  // type 0 reserved/unknown
        assert(!p.parseSample(badType, sizeof(badType)).ok);
    }
    // Non-identity global motion is rejected explicitly.
    {
        SeqSpec seq;
        Av1Parser p;
        FrameBuildOpts k;
        k.seq = seq;
        std::vector<uint8_t> key = concat(makeSeqObu(seq), makeFrameObu(k));
        assert(p.parseSample(key.data(), key.size()).ok);
        FrameBuildOpts inter;
        inter.seq = seq;
        inter.frame.inter = true;
        inter.frame.refreshFlags = 0x02;
        inter.frame.globalMotionFirst = true;
        std::vector<uint8_t> interSample = makeFrameObu(inter);
        assert(!p.parseSample(interSample.data(), interSample.size()).ok);
    }
    // Sequence header reset invalidates previously available reference slots.
    {
        SeqSpec seq;
        Av1Parser p;
        FrameBuildOpts k;
        k.seq = seq;
        std::vector<uint8_t> key = concat(makeSeqObu(seq), makeFrameObu(k));
        assert(p.parseSample(key.data(), key.size()).ok);
        std::vector<uint8_t> seqOnly = makeSeqObu(seq);
        Av1Parser::Result r = p.parseSample(seqOnly.data(), seqOnly.size());
        assert(r.ok && !r.hasFrame);
        std::vector<uint8_t> exist = makeShowExistingObu(0);
        assert(!p.parseSample(exist.data(), exist.size()).ok);
    }
}

void testMessageBuilder() {
    SeqSpec seq;
    Av1Parser parser;
    FrameBuildOpts k;
    k.seq = seq;
    k.frame.orderHint = 0;
    std::vector<uint8_t> sample = concat(makeSeqObu(seq), makeFrameObu(k));
    Av1Parser::Result r = parser.parseSample(sample.data(), sample.size());
    assert(r.ok && r.hasFrame);
    const Av1SequenceHeader &sh = parser.sequenceHeader();
    uint8_t map[8];
    memset(map, 0x7f, sizeof(map));
    MessageAv1 msg{};
    Av1SegmentFg segFg{};
    assert(buildAv1Message(sh, r.header, 0, map, Av1OutputFormat::Nv12, 1, msg, segFg));
    assert((msg.frameHeaderFlags & (1u << kAv1HdrShowFrameShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kAv1HdrDisableCdfUpdateShift)) == 0);
    assert((msg.frameHeaderFlags & (1u << kAv1HdrRefreshFrameContextShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kAv1HdrIntraOnlyShift)) == 0);
    assert((msg.frameHeaderFlags & (1u << kAv1HdrEnableOrderHintShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kAv1HdrAllowRefFrameMvsShift)) == 0);
    assert((msg.frameHeaderFlags & (1u << kAv1HdrSkipReferenceUpdateShift)) == 0);
    assert((msg.frameHeaderFlags & (1u << kAv1HdrDisableRefFrameMvsShift)) != 0);
    assert((msg.frameHeaderFlags & (1u << kAv1HdrSegmentationEnabledShift)) == 0);
    assert(msg.profile == 0 && msg.isAnnexb == 0 && msg.frameType == 0);
    assert(msg.primaryRefFrame == 7 && msg.currPicIdx == 0 && msg.sbSize == 0);
    assert(msg.interpFilter == 0);
    assert(msg.filterLevel[0] == 10 && msg.filterLevel[1] == 10);
    assert(msg.filterLevelU == 10 && msg.filterLevelV == 10);
    assert(msg.sharpnessLevel == 0);
    assert(msg.baseQindex == 100 && msg.yDcDeltaQ == 0 && msg.uDcDeltaQ == 0);
    assert(msg.uAcDeltaQ == 0 && msg.vDcDeltaQ == 0 && msg.vAcDeltaQ == 0);
    assert(msg.qmY == -1 && msg.qmU == -1 && msg.qmV == -1);
    assert(msg.deltaQRes == 1 && msg.deltaLfRes == 1);
    assert(msg.tileCols == 1 && msg.tileRows == 1 && msg.txMode == 1);
    assert(msg.referenceMode == 0 && msg.chromaFormat == 1);
    assert(msg.tileSizeBytes == 0xff && msg.contextUpdateTileId == 0);
    assert(msg.maxWidth == 320 && msg.maxHeight == 240);
    assert(msg.width == 320 && msg.height == 240);
    assert(msg.superresUpscaledWidth == 320 && msg.superresScaleDenominator == 8);
    assert(msg.orderHintBits == 3);
    assert(msg.bitDepthLumaMinus8 == 0 && msg.bitDepthChromaMinus8 == 0);
    assert(msg.p010Mode == 0 && msg.msbMode == 0);
    assert(msg.luma10to8 == 0 && msg.chroma10to8 == 0);
    assert(msg.codedLossless == 0);
    assert(msg.uncompressedHeaderSize == r.header.uncompressedHeaderSize);
    assert(msg.segLosslessFlag == 0 && msg.preskipSegid == 0 && msg.lastActiveSegid == 0);
    assert(msg.tileColStartSb[0] == 0 && msg.tileColStartSb[1] == 5);
    assert(msg.tileRowStartSb[0] == 0 && msg.tileRowStartSb[1] == 4);
    assert(msg.tileInfo[0].offset == r.header.tileOffsets[0]);
    assert(msg.tileInfo[0].size == r.header.tileSizes[0]);
    assert(msg.cdefDamping == 3 && msg.cdefBits == 0);
    assert(msg.frameRestorationType[0] == 0);
    for (int i = 0; i < 8; i++) {
        assert(msg.refFrameMap[i] == 0x7f);
        assert(msg.refFrameOffset[i] == 0);
        assert(msg.globalMotion[i].wmtype == 0);
    }
    for (int i = 0; i < 7; i++)
        assert(msg.frameRefs[i] == 0x7f);
    assert(msg.refDeltas[0] == 1 && msg.refDeltas[4] == -1 && msg.refDeltas[7] == -1);
    assert(msg.modeDeltas[0] == 0 && msg.modeDeltas[1] == 0);
    bool segFgZero = true;
    for (size_t i = 0; i < sizeof(segFg.segmentData); i++)
        if (segFg.segmentData[i] != 0)
            segFgZero = false;
    assert(segFgZero);

    // 10-bit P010 vs NV12 dither.
    SeqSpec seq10;
    seq10.highBitdepth = true;
    Av1Parser p10;
    FrameBuildOpts k10;
    k10.seq = seq10;
    std::vector<uint8_t> s10 = concat(makeSeqObu(seq10), makeFrameObu(k10));
    Av1Parser::Result r10 = p10.parseSample(s10.data(), s10.size());
    assert(r10.ok && r10.hasFrame);
    MessageAv1 mP{}, mN{};
    Av1SegmentFg fP{}, fN{};
    assert(buildAv1Message(p10.sequenceHeader(), r10.header, 2, map, Av1OutputFormat::P010, 1,
                           mP, fP));
    assert(mP.p010Mode == 1 && mP.msbMode == 1 && mP.luma10to8 == 0 && mP.chroma10to8 == 0);
    assert(mP.bitDepthLumaMinus8 == 2 && mP.bitDepthChromaMinus8 == 2);
    assert(mP.currPicIdx == 2);
    assert(buildAv1Message(p10.sequenceHeader(), r10.header, 2, map, Av1OutputFormat::Nv12, 1,
                           mN, fN));
    assert(mN.p010Mode == 0 && mN.msbMode == 0);
    assert(mN.luma10to8 == kDitheringRandom && mN.chroma10to8 == kDitheringRandom);

    // Invalid arguments / versions.
    MessageAv1 bad{};
    Av1SegmentFg badFg{};
    assert(!buildAv1Message(sh, r.header, 0, map, Av1OutputFormat::Nv12, 3, bad, badFg));
    Av1SequenceHeader badSeq = sh;
    badSeq.profile = 1;
    assert(!buildAv1Message(badSeq, r.header, 0, map, Av1OutputFormat::Nv12, 1, bad, badFg));
    Av1FrameHeader badHeader = r.header;
    badHeader.tileCols = 0;
    assert(!buildAv1Message(sh, badHeader, 0, map, Av1OutputFormat::Nv12, 1, bad, badFg));
}

void testMessageCdefRestorationSegFgFilmGrain() {
    // CDEF + LR packing.
    SeqSpec seqFx;
    seqFx.enableCdef = true;
    seqFx.enableRestoration = true;
    Av1Parser pFx;
    FrameBuildOpts fx;
    fx.seq = seqFx;
    fx.frame.cdefDampingMinus3 = 2;
    fx.frame.cdefBits = 1;
    fx.frame.cdefY[0][0] = 5; fx.frame.cdefY[0][1] = 2;
    fx.frame.cdefY[1][0] = 1; fx.frame.cdefY[1][1] = 0;
    fx.frame.cdefUv[0][0] = 3; fx.frame.cdefUv[0][1] = 1;
    fx.frame.cdefUv[1][0] = 0; fx.frame.cdefUv[1][1] = 3;
    fx.frame.restorationType[0] = 1;
    std::vector<uint8_t> sfx = concat(makeSeqObu(seqFx), makeFrameObu(fx));
    Av1Parser::Result r = pFx.parseSample(sfx.data(), sfx.size());
    assert(r.ok);
    uint8_t map[8];
    memset(map, 0x7f, sizeof(map));
    MessageAv1 msg{};
    Av1SegmentFg segFg{};
    assert(buildAv1Message(pFx.sequenceHeader(), r.header, 0, map, Av1OutputFormat::Nv12, 1,
                           msg, segFg));
    assert(msg.cdefDamping == 5 && msg.cdefBits == 1);
    assert(msg.cdefStrengths[0] == ((5 << 2) | 2));
    assert(msg.cdefStrengths[1] == ((1 << 2) | 0));
    assert(msg.cdefUvStrengths[0] == ((3 << 2) | 1));
    assert(msg.cdefUvStrengths[1] == ((0 << 2) | 3));
    assert(msg.frameRestorationType[0] == 1 && msg.frameRestorationType[1] == 0);
    assert(msg.log2RestorationUnitSizeMinus5[0] == 1);
    assert(msg.log2RestorationUnitSizeMinus5[2] == 1);

    // Segmentation packing into Av1SegmentFg.seg.
    SeqSpec seqSeg;
    Av1Parser pSeg;
    FrameBuildOpts seg;
    seg.seq = seqSeg;
    seg.frame.segmentation = true;
    seg.frame.segAltQEnabled[2] = true;
    seg.frame.segAltQ[2] = -4;
    seg.frame.segGlobalMvRefEnabled[2] = true;
    seg.frame.segGlobalMvRef[2] = 2;
    std::vector<uint8_t> sseg = concat(makeSeqObu(seqSeg), makeFrameObu(seg));
    r = pSeg.parseSample(sseg.data(), sseg.size());
    assert(r.ok);
    MessageAv1 msgSeg{};
    Av1SegmentFg fgSeg{};
    assert(buildAv1Message(pSeg.sequenceHeader(), r.header, 0, map, Av1OutputFormat::Nv12, 1,
                           msgSeg, fgSeg));
    assert((msgSeg.frameHeaderFlags & (1u << kAv1HdrSegmentationEnabledShift)) != 0);
    assert((msgSeg.frameHeaderFlags & (1u << kAv1HdrSegmentationUpdateMapShift)) != 0);
    assert((msgSeg.frameHeaderFlags & (1u << kAv1HdrSegmentationTemporalUpdateShift)) == 0);
    assert(msgSeg.featureMask[2] == ((1u << 0) | (1u << 5)));
    assert(msgSeg.featureData[2][0] == -4 && msgSeg.featureData[2][5] == 2);
    assert(msgSeg.lastActiveSegid == 2 && msgSeg.preskipSegid == 1);
    assert(fgSeg.seg.featureMask[2] == ((1u << 0) | (1u << 5)));
    const int16_t *fd = reinterpret_cast<const int16_t *>(fgSeg.seg.featureData);
    assert(fd[2 * 8 + 0] == -4 && fd[2 * 8 + 5] == 2);
    assert(fd[0 * 8 + 0] == 0);
    // baseQ=100, seg alt q=-4 -> q=96, not lossless.
    assert(msgSeg.segLosslessFlag == 0);
    // Make segment 7 lossless: alt_q = -100 -> q=0.
    FrameBuildOpts seg2;
    seg2.seq = seqSeg;
    seg2.frame.segmentation = true;
    seg2.frame.segAltQEnabled[7] = true;
    seg2.frame.segAltQ[7] = -100;
    Av1Parser pSeg2;
    std::vector<uint8_t> sseg2 = concat(makeSeqObu(seqSeg), makeFrameObu(seg2));
    r = pSeg2.parseSample(sseg2.data(), sseg2.size());
    assert(r.ok);
    MessageAv1 msgSeg2{};
    Av1SegmentFg fgSeg2{};
    assert(buildAv1Message(pSeg2.sequenceHeader(), r.header, 0, map, Av1OutputFormat::Nv12, 1,
                           msgSeg2, fgSeg2));
    assert(msgSeg2.segLosslessFlag == (1u << 7));
    assert(msgSeg2.lastActiveSegid == 7);

    // Film grain packing and FG init buffer parity.
    SeqSpec seqFg;
    seqFg.filmGrain = true;
    Av1Parser pFg;
    FrameBuildOpts fg;
    fg.seq = seqFg;
    fg.frame.filmGrain = true;
    fg.frame.grainSeed = 0x1234;
    fg.frame.numYPoints = 2;
    fg.frame.scalingPointsY[0][0] = 10; fg.frame.scalingPointsY[0][1] = 20;
    fg.frame.scalingPointsY[1][0] = 30; fg.frame.scalingPointsY[1][1] = 40;
    fg.frame.chromaFromLuma = true;
    fg.frame.grainScalingMinus8 = 1;
    fg.frame.arCoeffLag = 1;
    for (int i = 0; i < 4; i++)
        fg.frame.arCoeffY[i] = static_cast<int8_t>(-5 + i);
    for (int i = 0; i < 5; i++) {
        fg.frame.arCoeffCb[i] = static_cast<int8_t>(1 + i);
        fg.frame.arCoeffCr[i] = static_cast<int8_t>(-1 - i);
    }
    fg.frame.arCoeffShiftMinus6 = 0;
    fg.frame.grainScaleShift = 2;
    fg.frame.overlap = true;
    fg.frame.clip = true;
    std::vector<uint8_t> sfg = concat(makeSeqObu(seqFg), makeFrameObu(fg));
    r = pFg.parseSample(sfg.data(), sfg.size());
    assert(r.ok);
    MessageAv1 msgFg{};
    Av1SegmentFg segFgFg{};
    assert(buildAv1Message(pFg.sequenceHeader(), r.header, 0, map, Av1OutputFormat::Nv12, 1,
                           msgFg, segFgFg));
    const FilmGrainParams &g = msgFg.filmGrain;
    assert(g.applyGrain == 1 && g.randomSeed == 0x1234);
    assert(g.scalingShift == 9 && g.grainScaleShift == 2);
    assert(g.chromaScalingFromLuma == 1 && g.numYPoints == 2);
    assert(g.numCbPoints == 0 && g.numCrPoints == 0);
    assert(g.scalingPointsY[0][0] == 10 && g.scalingPointsY[1][1] == 40);
    assert(g.arCoeffLag == 1 && g.arCoeffShift == 6);
    assert(g.arCoeffsY[0] == -5 && g.arCoeffsCb[2] == 3 && g.arCoeffsCr[4] == -5);
    assert(g.bitDepthMinus8 == 0 && g.overlapFlag == 1 && g.clipToRestrictedRange == 1);
    Av1FgInitBuf expected{};
    initAv1FilmGrainBuffer(1, g, expected);
    assert(memcmp(&segFgFg.fgBuf, &expected, sizeof(expected)) == 0);
    assert(segFgFg.fgBuf.scalingLutY[0] != 0 || segFgFg.fgBuf.scalingLutCb[0] != 0 ||
           segFgFg.fgBuf.lumaGrainBlock[0][0] != 0);
    assert((msgFg.frameHeaderFlags & (1u << kAv1HdrShowFrameShift)) != 0);
}

void testSessionLayoutAndProbTable() {
    SessionParams p{};
    p.codec = Codec::Av1;
    p.maxWidth = 320;
    p.maxHeight = 240;
    p.maxNumRef = 8;
    p.streamHandle = 4;
    p.maxBitDepth = 8;
    p.av1Version = 1;
    assert(hwContextSize(p) == av1HwContextSize(1));
    assert(av1HwContextSize(1) == 36389888u);
    assert(av1HwContextSize(0) == 36416512u);
    assert(av1HwContextSize(2) == 36688896u);
    p.maxBitDepth = 10;
    assert(hwContextSize(p) == av1HwContextSize(1));
    p.maxBitDepth = 8;
    assert(embeddedCodecOffset() == 844u);
    assert(embeddedItOffset(p) == 4608u);
    assert(embeddedProbSize(p) == sizeof(Av1SegmentFg));
    assert(embeddedProbSize(p) == 20736u);
    assert(embeddedSize(p) == 25344u);

    std::vector<uint8_t> createEmb(4096, 0);
    std::vector<uint32_t> cib(kMaxCreateCmdDwords);
    assert(buildCreateCommand(p, 0x8000000000ull, 0x8000100000ull, createEmb.data(),
                              static_cast<uint32_t>(createEmb.size()), cib.data(),
                              kMaxCreateCmdDwords).status == 0);
    const MessageCreate &create =
        *reinterpret_cast<const MessageCreate *>(createEmb.data() + sizeof(MessageHeader));
    assert(create.streamType == kCodecAv1);

    Av1SequenceHeader seq{};
    seq.valid = true;
    seq.profile = 0;
    seq.maxFrameWidth = 320;
    seq.maxFrameHeight = 240;
    seq.bitDepth = 8;
    seq.enableOrderHint = true;
    seq.orderHintBits = 3;
    seq.subsamplingX = true;
    seq.subsamplingY = true;
    seq.numPlanes = 3;
    Av1FrameHeader hdr{};
    hdr.valid = true;
    hdr.frameType = 0;
    hdr.showFrame = true;
    hdr.refreshFrameFlags = 0xff;
    hdr.upscaledWidth = 320;
    hdr.frameWidth = 320;
    hdr.frameHeight = 240;
    hdr.renderWidth = 320;
    hdr.renderHeight = 240;
    hdr.superresDenom = 8;
    hdr.tileCols = 1;
    hdr.tileRows = 1;
    hdr.tileSizeBytes = 0xff;
    hdr.tileColStarts[0] = 0;
    hdr.tileColStarts[1] = 5;
    hdr.tileRowStarts[0] = 0;
    hdr.tileRowStarts[1] = 4;
    hdr.tileOffsets[0] = 0;
    hdr.tileSizes[0] = 16;
    hdr.baseQIdx = 100;
    hdr.txMode = 1;
    hdr.codedLossless = false;
    hdr.uncompressedHeaderSize = 12;
    uint8_t map[8];
    memset(map, 0x7f, sizeof(map));
    MessageAv1 av1msg{};
    Av1SegmentFg segFg{};
    segFg.seg.featureData[0] = 0x11;
    assert(buildAv1Message(seq, hdr, 0, map, Av1OutputFormat::Nv12, 1, av1msg, segFg));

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
    pic.av1 = &av1msg;
    pic.av1SegmentFg = &segFg;

    std::vector<uint8_t> demb(embeddedSize(p), 0);
    std::vector<uint32_t> dib(kMaxDecodeCmdDwords);
    const BuildResult r = buildDecodeCommand(p, pic, 0x8000000000ull, 0x8000100000ull,
                                             demb.data(), static_cast<uint32_t>(demb.size()),
                                             dib.data(), kMaxDecodeCmdDwords);
    assert(r.status == 0);
    const MessageHeader &hdrOut = *reinterpret_cast<const MessageHeader *>(demb.data());
    const MessageIndex &iCodec =
        *reinterpret_cast<const MessageIndex *>(demb.data() + sizeof(MessageHeader));
    const MessageIndex &iDpb =
        *reinterpret_cast<const MessageIndex *>(demb.data() + sizeof(MessageHeader) + 16);
    assert(hdrOut.msgType == kMsgDecode && hdrOut.numBuffers == 3);
    assert(iCodec.messageId == kMessageAv1 && iCodec.offset == 844u &&
           iCodec.size == sizeof(MessageAv1));
    assert(iDpb.messageId == kMessageDynamicDpb && iDpb.offset == embeddedDpbOffset());
    const MessageDecode &d =
        *reinterpret_cast<const MessageDecode *>(demb.data() + embeddedDecodeOffset());
    assert(d.streamType == kCodecAv1);
    assert(d.hwCtxtSize == av1HwContextSize(1));
    assert(d.hwCtxtSize == 36389888u);
    assert(memcmp(demb.data() + 844, &av1msg, sizeof(av1msg)) == 0);
    assert(memcmp(demb.data() + 4608, &segFg, sizeof(segFg)) == 0);
    const DecodeBuffer &db = *reinterpret_cast<const DecodeBuffer *>(&dib[6]);
    const uint64_t probVa = (static_cast<uint64_t>(db.probTblBufferAddressHi) << 32) |
                            db.probTblBufferAddressLo;
    assert(probVa == 0x8000100000ull + 4608u);
    assert((db.validBufFlag & kFlagProbTable) != 0);
    assert((db.validBufFlag & kFlagItScaling) == 0);
    assert(d.decodeBufferFlags == (db.validBufFlag & ~kFlagSessionContext));
    const MessageDynamicDpb &dpb =
        *reinterpret_cast<const MessageDynamicDpb *>(demb.data() + embeddedDpbOffset());
    assert(dpb.dpbArraySize == 8);
    assert(dpb.dpbCurrLo == static_cast<uint32_t>(dpbCur.lumaVa));
    assert(dpb.dpbAddrLo[0] == 0 && dpb.dpbAddrLo[7] == 0);
}

void testDecoderDpbAndOutput() {
    SeqSpec seq;
    FrameBuildOpts keyOpts;
    keyOpts.seq = seq;
    keyOpts.frame.orderHint = 0;
    std::vector<uint8_t> keySample = concat(makeSeqObu(seq), makeFrameObu(keyOpts));

    FakeTransport transport;
    Av1Decoder::Config cfg;
    cfg.lowLatency = true;
    Av1Decoder decoder(transport, cfg);
    assert(decoder.dpbAlignment() == 64);
    assert(decoder.av1Version() == 1);

    // Sequence-only OBU opens nothing and consumes no PTS.
    decoder.queuePts(9);
    std::vector<uint8_t> seqOnly = makeSeqObu(seq);
    assert(decoder.feedFrame(seqOnly.data(), seqOnly.size()) == 0);
    assert(!decoder.isOpen());
    assert(decoder.pendingPts() == 1);
    assert(decoder.picturesDecoded() == 0);

    assert(decoder.feedFrame(keySample.data(), keySample.size()) == 0);
    assert(decoder.isOpen());
    assert(decoder.picturesDecoded() == 1);
    assert(decoder.framesOutput() == 1);
    assert(decoder.dpbAlignment() == 64);
    assert(decoder.outputFormat() == Av1OutputFormat::Nv12);
    assert(decoder.bitDepth() == 8);
    const SessionParams &sp = decoder.sessionParams();
    assert(sp.codec == Codec::Av1 && sp.maxNumRef == 8 && sp.streamHandle == 4);
    assert(sp.maxWidth == 320 && sp.maxHeight == 240);
    assert(sp.maxBitDepth == 8 && sp.av1Version == 1);
    assert(decoder.sequenceHeader().valid && decoder.sequenceHeader().profile == 0);
    assert(transport.decodes.size() == 1);
    {
        const CapturedDecode &c = transport.decodes.back();
        assert(c.header.msgType == kMsgDecode);
        assert(c.indexCodec.messageId == kMessageAv1);
        assert(c.indexCodec.offset == 844u && c.indexCodec.size == sizeof(MessageAv1));
        assert(c.decode.streamType == kCodecAv1);
        assert(c.decode.widthInSamples == 320 && c.decode.heightInSamples == 240);
        assert(c.decode.hwCtxtSize == av1HwContextSize(1));
        assert(c.dpb.dpbArraySize == 8);
        assert((c.validBufFlag & kFlagProbTable) != 0);
        assert(c.probOffset == 4608u && c.probSize == sizeof(Av1SegmentFg));
        MessageAv1 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.currentFrameId == 0 && m.profile == 0 && m.frameType == 0);
        assert(m.currPicIdx == 0 && m.width == 320 && m.height == 240);
        assert(m.maxWidth == 320 && m.maxHeight == 240);
        assert(m.uncompressedHeaderSize != 0);
        for (int i = 0; i < 8; i++)
            assert(m.refFrameMap[i] == 0x7f);
        assert(m.tileInfo[0].offset != 0 && m.tileInfo[0].size == keyOpts.frame.tileBytesCount);
        for (int i = 1; i < 8; i++)
            assert(m.tileInfo[i].offset == 0 && m.tileInfo[i].size == 0);
        for (int i = 0; i < 7; i++)
            assert(m.frameRefs[i] == 0x7f);
        assert(c.dpb.dpbCurrLo != 0 || c.dpb.dpbCurrHi != 0);
        for (int i = 0; i < 8; i++)
            assert(c.dpb.dpbAddrLo[i] == 0 && c.dpb.dpbAddrHi[i] == 0);
    }
    DecodedFrame frame{};
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 0);
    assert(frame.pts == 9);  // sequence-only sample kept the queued PTS
    assert(frame.idr && frame.isReference);
    assert(frame.crop.width == 320 && frame.crop.height == 240);
    assert(frame.bufferHandle != 0 && frame.cpu != nullptr);
    assert(decoder.releaseFrame(frame.slotIndex));
    assert(!decoder.releaseFrame(frame.slotIndex));

    // Inter frame, refresh slot 1, refs all map to keyframe slot 0.
    FrameBuildOpts interOpts;
    interOpts.seq = seq;
    interOpts.frame.inter = true;
    interOpts.frame.orderHint = 1;
    interOpts.frame.refreshFlags = 0x02;
    std::vector<uint8_t> interSample = makeFrameObu(interOpts);
    decoder.queuePts(10);
    assert(decoder.feedFrame(interSample.data(), interSample.size()) == 0);
    assert(decoder.picturesDecoded() == 2);
    assert(transport.decodes.size() == 2);
    {
        const CapturedDecode &c = transport.decodes.back();
        MessageAv1 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.currPicIdx == 1 && m.frameType == 1);
        assert(m.primaryRefFrame == 7 && m.primaryRefFrame == 7);
        assert(m.orderHintBits == 3);
        for (int i = 0; i < 8; i++)
            assert(m.refFrameMap[i] == 0);
        for (int i = 0; i < 7; i++)
            assert(m.frameRefs[i] == 0);
        assert((m.frameHeaderFlags & (1u << kAv1HdrShowFrameShift)) != 0);
        assert((m.frameHeaderFlags & (1u << kAv1HdrRefreshFrameContextShift)) != 0);
        assert((m.frameHeaderFlags & (1u << kAv1HdrSkipReferenceUpdateShift)) == 0);
        for (int i = 0; i < 8; i++)
            assert(c.dpb.dpbAddrLo[i] == c.dpb.dpbAddrLo[0] &&
                   c.dpb.dpbAddrHi[i] == c.dpb.dpbAddrHi[0]);
        assert(c.dpb.dpbCurrLo != c.dpb.dpbAddrLo[0] ||
               c.dpb.dpbCurrHi != c.dpb.dpbAddrHi[0]);
    }
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 1 && frame.pts == 10);
    assert(!frame.idr && frame.isReference);
    assert(frame.poc == 1);
    assert(decoder.releaseFrame(frame.slotIndex));

    // show_existing mapIdx 0 -> keyframe slot 0; mapIdx 1 -> inter slot 1.
    std::vector<uint8_t> exist0 = makeShowExistingObu(0);
    decoder.queuePts(11);
    assert(decoder.feedFrame(exist0.data(), exist0.size()) == 0);
    assert(decoder.picturesDecoded() == 2);  // no decode submission
    assert(transport.decodes.size() == 2);
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 0 && frame.pts == 11);
    assert(decoder.releaseFrame(frame.slotIndex));
    std::vector<uint8_t> exist1 = makeShowExistingObu(1);
    decoder.queuePts(12);
    assert(decoder.feedFrame(exist1.data(), exist1.size()) == 0);
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 1 && frame.pts == 12);
    assert(decoder.releaseFrame(frame.slotIndex));

    // Hidden inter frame (show_frame=0, refresh slot 2) updates references without output.
    FrameBuildOpts hiddenOpts;
    hiddenOpts.seq = seq;
    hiddenOpts.frame.inter = true;
    hiddenOpts.frame.showFrame = false;
    hiddenOpts.frame.orderHint = 2;
    hiddenOpts.frame.refreshFlags = 0x04;
    std::vector<uint8_t> hiddenSample = makeFrameObu(hiddenOpts);
    const uint32_t outBefore = decoder.framesOutput();
    assert(decoder.feedFrame(hiddenSample.data(), hiddenSample.size()) == 0);
    assert(decoder.framesOutput() == outBefore);
    assert(!decoder.popFrame(frame));
    assert(decoder.picturesDecoded() == 3);
    std::vector<uint8_t> exist2 = makeShowExistingObu(2);
    decoder.queuePts(13);
    assert(decoder.feedFrame(exist2.data(), exist2.size()) == 0);
    assert(decoder.popFrame(frame));
    assert(frame.slotIndex == 2 && frame.pts == 13);
    assert(decoder.releaseFrame(frame.slotIndex));

    // Malformed sample is rejected without faulting the decoder.
    uint8_t bad[3] = {0x82, 0x01, 0x00};
    assert(decoder.feedFrame(bad, sizeof(bad)) == -EINVAL);
    assert(!decoder.isFaulted());

    assert(decoder.close() == 0);
    assert(decoder.close() == 0);
    assert(transport.liveCount == 0);
    assert(decoder.feedFrame(keySample.data(), keySample.size()) == -EINVAL);
}

void testDecoder10BitP010AndNv12Dither() {
    SeqSpec seq;
    seq.highBitdepth = true;
    FrameBuildOpts keyOpts;
    keyOpts.seq = seq;
    std::vector<uint8_t> sample = concat(makeSeqObu(seq), makeFrameObu(keyOpts));

    {
        FakeTransport transport;
        Av1Decoder::Config cfg;
        cfg.lowLatency = true;
        cfg.preferP010For10Bit = true;
        Av1Decoder decoder(transport, cfg);
        decoder.queuePts(1);
        assert(decoder.feedFrame(sample.data(), sample.size()) == 0);
        assert(decoder.outputFormat() == Av1OutputFormat::P010);
        assert(decoder.bitDepth() == 10);
        assert(decoder.sessionParams().maxBitDepth == 10);
        assert(transport.decodes.size() == 1);
        const CapturedDecode &c = transport.decodes.back();
        assert(c.decode.hwCtxtSize == av1HwContextSize(1));
        assert(c.decode.dtPitch == 384u && c.decode.dtUvPitch == 192u);
        assert(c.dpb.dpbLumaPitch == 384u && c.dpb.dpbChromaPitch == 192u);
        assert(c.decode.dtSize == 768u * 256u * 3u / 2u);
        MessageAv1 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.p010Mode == 1 && m.msbMode == 1);
        assert(m.luma10to8 == 0 && m.chroma10to8 == 0);
        assert(m.bitDepthLumaMinus8 == 2 && m.bitDepthChromaMinus8 == 2);
        DecodedFrame frame{};
        assert(decoder.popFrame(frame));
        assert(frame.crop.width == 320 && frame.crop.height == 240);
        assert(decoder.releaseFrame(frame.slotIndex));
        assert(decoder.close() == 0);
        assert(transport.liveCount == 0);
    }
    {
        FakeTransport transport;
        Av1Decoder::Config cfg;
        cfg.lowLatency = true;
        cfg.preferP010For10Bit = false;
        Av1Decoder decoder(transport, cfg);
        assert(decoder.feedFrame(sample.data(), sample.size()) == 0);
        assert(decoder.outputFormat() == Av1OutputFormat::Nv12);
        const CapturedDecode &c = transport.decodes.back();
        MessageAv1 m{};
        memcpy(&m, c.codecBytes.data(), sizeof(m));
        assert(m.p010Mode == 0 && m.msbMode == 0);
        assert(m.luma10to8 == kDitheringRandom && m.chroma10to8 == kDitheringRandom);
        assert(decoder.close() == 0);
        assert(transport.liveCount == 0);
    }
}

} // namespace

int main() {
    testParserSequenceAndKeyInter();
    testParser10BitAndFeatures();
    testParserRejectsUnsupported();
    testMessageBuilder();
    testMessageCdefRestorationSegFgFilmGrain();
    testSessionLayoutAndProbTable();
    testDecoderDpbAndOutput();
    testDecoder10BitP010AndNv12Dither();
    printf("test_phx_av1: all checks passed\n");
    return 0;
}
