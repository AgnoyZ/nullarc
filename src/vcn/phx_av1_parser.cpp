#include "phx_av1_parser.h"

#include <string.h>

#include "phx_bitstream.h"

namespace phx_vcn {
namespace {

constexpr uint32_t kAv1MaxTileCols = 64;
constexpr uint32_t kAv1MaxTileRows = 64;
constexpr uint32_t kAv1MaxTiles = 256;
constexpr uint32_t kAv1MaxTileWidth = 4096;
constexpr uint32_t kAv1MaxTileArea = 4096u * 2304u;

uint32_t tileLog2(uint32_t blkSize, uint32_t target) {
    uint32_t k = 0;
    while ((blkSize << k) < target)
        k++;
    return k;
}

int32_t readSu(BitReader &br, uint32_t totalBits) {
    if (totalBits == 0)
        return 0;
    const uint32_t sign = br.bit();
    const uint32_t mag = totalBits > 1 ? br.bits(totalBits - 1u) : 0u;
    return sign ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag);
}

uint32_t readUvlc(BitReader &br) {
    uint32_t zeros = 0;
    while (br.bit() == 0) {
        if (br.overflowed())
            return 0;
        if (++zeros > 31) {
            // Force overflow by consuming past the end: uvlc values > 2^32 are rejected.
            (void)br.bits(64);
            return 0;
        }
    }
    if (zeros == 0)
        return 0;
    return ((1u << zeros) - 1u) + br.bits(zeros);
}

uint32_t readNS(BitReader &br, uint32_t n) {
    if (n <= 1)
        return 0;
    uint32_t w = 0;
    while ((1u << w) < n)
        w++;
    const uint32_t m = (1u << w) - n;
    const uint32_t v = br.bits(w - 1u);
    if (v < m)
        return v;
    return (v << 1) - m + br.bit();
}

uint32_t readIncrement(BitReader &br, uint32_t minValue, uint32_t maxValue) {
    uint32_t v = minValue;
    while (v < maxValue && br.bit() != 0)
        v++;
    return v;
}

int32_t relativeDist(const Av1SequenceHeader &seq, uint32_t a, uint32_t b) {
    if (!seq.enableOrderHint || seq.orderHintBits == 0)
        return 0;
    const int32_t bits = seq.orderHintBits;
    const int32_t m = 1 << (bits - 1);
    const int32_t full = 1 << bits;
    int32_t diff = static_cast<int32_t>(a) - static_cast<int32_t>(b);
    if (diff > m)
        diff -= full;
    else if (diff < -m)
        diff += full;
    return diff;
}

// AV1 byte_alignment(): zero bits up to the next byte boundary. Returns false when a pad bit is
// non-zero or the payload ends before the boundary.
bool byteAlignZeros(BitReader &br) {
    const size_t rem = br.bitOffset() & 7u;
    if (rem == 0)
        return !br.overflowed();
    const size_t pad = 8u - rem;
    if (br.bitsRemaining() < pad)
        return false;
    for (size_t i = 0; i < pad; i++) {
        if (br.bit() != 0)
            return false;
    }
    return !br.overflowed();
}

// Tail of a sequence header / frame-header-only OBU: either all remaining bits are zero
// byte-alignment padding, or (when allowed) a single trailing 1 bit followed by zeros. Rejects
// missing padding (> 1 byte of trailing data), overflow, or non-zero garbage bits.
bool checkHeaderTail(BitReader &br, size_t payloadSize, bool allowTrailingOne) {
    if (br.overflowed())
        return false;
    const size_t totalBits = payloadSize * 8u;
    const size_t off = br.bitOffset();
    if (off > totalBits || totalBits - off > 8u)
        return false;
    if (off == totalBits)
        return true;
    const uint32_t first = br.bit();
    if (first == 1 && !allowTrailingOne)
        return false;
    while (br.bitOffset() < totalBits) {
        if (br.bit() != 0)
            return false;
    }
    return !br.overflowed();
}

// A completed frame's tile table must cover every tile exactly once, with non-empty, ordered,
// non-overlapping tile payloads inside the sample. This rejects truncated/overlapping tile tables
// before any VCN submission.
bool validateCompleteTileTable(const Av1FrameHeader &h, size_t sampleSize) {
    const uint32_t numTiles = static_cast<uint32_t>(h.tileCols) * h.tileRows;
    if (numTiles == 0 || numTiles > kAv1MaxTiles || h.nextTileIdx != numTiles)
        return false;
    if (h.tileDataOffset > sampleSize || h.tileDataSize == 0 ||
        h.tileDataSize > sampleSize - h.tileDataOffset)
        return false;
    uint64_t prevEnd = 0;
    for (uint32_t t = 0; t < numTiles; t++) {
        const uint64_t off = h.tileOffsets[t];
        const uint64_t len = h.tileSizes[t];
        if (len == 0 || off < prevEnd || off > sampleSize || len > sampleSize - off)
            return false;
        prevEnd = off + len;
    }
    return true;
}

bool readDeltaQ(BitReader &br, int8_t &out) {
    out = 0;
    if (br.bit() == 0)
        return !br.overflowed();
    out = static_cast<int8_t>(readSu(br, 1u + 6u));
    return !br.overflowed();
}

bool colorConfig(Av1SequenceHeader &seq, BitReader &br) {
    seq.highBitdepth = br.bit() != 0;
    if (seq.profile == 2 && seq.highBitdepth) {
        seq.twelveBit = br.bit() != 0;
        seq.bitDepth = seq.twelveBit ? 12 : 10;
    } else {
        seq.twelveBit = false;
        seq.bitDepth = seq.highBitdepth ? 10 : 8;
    }
    if (seq.profile == 1)
        seq.monoChrome = false;
    else
        seq.monoChrome = br.bit() != 0;
    seq.numPlanes = seq.monoChrome ? 1 : 3;
    seq.colorDescriptionPresent = br.bit() != 0;
    if (seq.colorDescriptionPresent) {
        seq.colorPrimaries = static_cast<uint8_t>(br.bits(8));
        seq.transferCharacteristics = static_cast<uint8_t>(br.bits(8));
        seq.matrixCoefficients = static_cast<uint8_t>(br.bits(8));
    } else {
        seq.colorPrimaries = 2;             // UNSPECIFIED
        seq.transferCharacteristics = 2;
        seq.matrixCoefficients = 2;
    }
    if (seq.monoChrome) {
        seq.colorRange = br.bit() != 0;
        seq.subsamplingX = true;
        seq.subsamplingY = true;
        seq.chromaSamplePosition = 0;
        seq.separateUvDeltaQ = false;
    } else if (seq.colorPrimaries == 1 && seq.transferCharacteristics == 13 &&
               seq.matrixCoefficients == 0) {
        seq.colorRange = true;
        seq.subsamplingX = false;
        seq.subsamplingY = false;
        seq.separateUvDeltaQ = br.bit() != 0;
    } else {
        seq.colorRange = br.bit() != 0;
        if (seq.profile == 0) {
            seq.subsamplingX = true;
            seq.subsamplingY = true;
        } else if (seq.profile == 1) {
            seq.subsamplingX = false;
            seq.subsamplingY = false;
        } else {
            if (seq.bitDepth == 12) {
                seq.subsamplingX = br.bit() != 0;
                seq.subsamplingY = seq.subsamplingX ? (br.bit() != 0) : false;
            } else {
                seq.subsamplingX = true;
                seq.subsamplingY = false;
            }
        }
        if (seq.subsamplingX && seq.subsamplingY)
            seq.chromaSamplePosition = static_cast<uint8_t>(br.bits(2));
        seq.separateUvDeltaQ = br.bit() != 0;
    }
    return !br.overflowed();
}

void resetRefDefaults(Av1Parser::RefState &r) {
    r = Av1Parser::RefState{};
}

} // namespace

bool av1IsKnownObuType(uint8_t type) {
    // Defined AV1 OBU types are 1..8 (sequence header, temporal delimiter, frame header, tile
    // group, metadata, frame, redundant frame header, tile list) and 15 (padding). Types 0 and
    // 9..14 are reserved and must be rejected rather than skipped.
    return (type >= 1 && type <= 8) || type == 15;
}

void Av1Parser::reset() {
    seq_ = Av1SequenceHeader{};
    for (int i = 0; i < 8; i++)
        resetRefDefaults(refs_[i]);
    pending_ = Av1FrameHeader{};
    pendingValid_ = false;
    pendingTemporalId_ = 0;
    pendingSpatialId_ = 0;
    tileList_ = TileListHeader{};
}

bool Av1Parser::parseSequenceHeader(const uint8_t *payload, size_t payloadSize) {
    Av1SequenceHeader s{};
    BitReader br(payload, payloadSize);
    s.profile = static_cast<uint8_t>(br.bits(3));
    s.stillPicture = br.bit() != 0;
    s.reducedStillPictureHeader = br.bit() != 0;
    if (s.reducedStillPictureHeader) {
        s.seqLevelIdx[0] = static_cast<uint8_t>(br.bits(5));
    } else {
        s.timingInfoPresent = br.bit() != 0;
        if (s.timingInfoPresent) {
            (void)br.bits(32);   // num_units_in_display_tick
            (void)br.bits(32);   // time_scale
            s.equalPictureInterval = br.bit() != 0;
            if (s.equalPictureInterval)
                (void)readUvlc(br);
            s.decoderModelInfoPresent = br.bit() != 0;
            if (s.decoderModelInfoPresent) {
                s.bufferDelayLengthMinus1 = static_cast<uint8_t>(br.bits(5));
                (void)br.bits(32);   // num_units_in_decoding_tick
                s.bufferRemovalTimeLengthMinus1 = static_cast<uint8_t>(br.bits(5));
                s.framePresentationTimeLengthMinus1 = static_cast<uint8_t>(br.bits(5));
            }
        }
        s.initialDisplayDelayPresent = br.bit() != 0;
        s.operatingPointsCntMinus1 = static_cast<uint8_t>(br.bits(5));
        if (s.operatingPointsCntMinus1 >= 32)
            return false;
        for (uint32_t i = 0; i <= s.operatingPointsCntMinus1; i++) {
            s.operatingPointIdc[i] = static_cast<uint16_t>(br.bits(12));
            s.seqLevelIdx[i] = static_cast<uint8_t>(br.bits(5));
            if (s.seqLevelIdx[i] > 7)
                (void)br.bit();   // seq_tier
            if (s.decoderModelInfoPresent) {
                s.decoderModelPresentForThisOp[i] = br.bit() != 0;
                if (s.decoderModelPresentForThisOp[i]) {
                    const uint32_t n = s.bufferDelayLengthMinus1 + 1u;
                    (void)br.bits(n);   // decoder_buffer_delay
                    (void)br.bits(n);   // encoder_buffer_delay
                    (void)br.bit();     // low_delay_mode_flag
                }
            }
            if (s.initialDisplayDelayPresent) {
                s.initialDisplayDelayPresentForThisOp[i] = br.bit() != 0;
                if (s.initialDisplayDelayPresentForThisOp[i])
                    s.initialDisplayDelayMinus1[i] = static_cast<uint8_t>(br.bits(4));
            }
        }
    }

    s.frameWidthBitsMinus1 = static_cast<uint8_t>(br.bits(4));
    s.frameHeightBitsMinus1 = static_cast<uint8_t>(br.bits(4));
    s.maxFrameWidth = br.bits(s.frameWidthBitsMinus1 + 1u) + 1u;
    s.maxFrameHeight = br.bits(s.frameHeightBitsMinus1 + 1u) + 1u;
    if (!s.reducedStillPictureHeader) {
        s.frameIdNumbersPresent = br.bit() != 0;
        if (s.frameIdNumbersPresent) {
            s.deltaFrameIdLengthMinus2 = static_cast<uint8_t>(br.bits(4));
            s.additionalFrameIdLengthMinus1 = static_cast<uint8_t>(br.bits(3));
        }
    }
    s.use128x128Superblock = br.bit() != 0;
    s.enableFilterIntra = br.bit() != 0;
    s.enableIntraEdgeFilter = br.bit() != 0;

    if (s.reducedStillPictureHeader) {
        s.seqForceScreenContentTools = 2;
        s.seqForceIntegerMv = 2;
    } else {
        s.enableInterintraCompound = br.bit() != 0;
        s.enableMaskedCompound = br.bit() != 0;
        s.enableWarpedMotion = br.bit() != 0;
        s.enableDualFilter = br.bit() != 0;
        s.enableOrderHint = br.bit() != 0;
        if (s.enableOrderHint) {
            s.enableJntComp = br.bit() != 0;
            s.enableRefFrameMvs = br.bit() != 0;
        }
        const bool chooseScreen = br.bit() != 0;
        if (chooseScreen)
            s.seqForceScreenContentTools = 2;
        else
            s.seqForceScreenContentTools = static_cast<uint8_t>(br.bit());
        if (s.seqForceScreenContentTools > 0) {
            const bool chooseInteger = br.bit() != 0;
            if (chooseInteger)
                s.seqForceIntegerMv = 2;
            else
                s.seqForceIntegerMv = static_cast<uint8_t>(br.bit());
        } else {
            s.seqForceIntegerMv = 2;
        }
        if (s.enableOrderHint)
            s.orderHintBits = static_cast<uint8_t>(br.bits(3) + 1u);
    }
    s.enableSuperres = br.bit() != 0;
    s.enableCdef = br.bit() != 0;
    s.enableRestoration = br.bit() != 0;
    if (!colorConfig(s, br))
        return false;
    s.filmGrainParamsPresent = br.bit() != 0;
    if (br.overflowed())
        return false;
    // sequence_header_obu() ends with trailing_bits(): one 1 bit followed by zero bits to the
    // byte boundary. Reject missing or non-zero trailing bits (the old synthetic probe sample
    // consumed exactly 96/96 bits with no trailing bit, which is not a valid sequence header).
    const size_t trailingBits = br.bitsRemaining();
    if (trailingBits == 0 || trailingBits > 8u || !br.trailingBitsHere())
        return false;
    // VCN 4.0.2 AV1 path supports Main profile (0), 4:2:0, 8 or 10 bit.
    if (s.profile != 0 || s.monoChrome || !s.subsamplingX || !s.subsamplingY ||
        (s.bitDepth != 8 && s.bitDepth != 10))
        return false;
    if (s.maxFrameWidth == 0 || s.maxFrameHeight == 0 || s.maxFrameWidth > 8192 ||
        s.maxFrameHeight > 8192)
        return false;
    s.valid = true;
    seq_ = s;
    pendingValid_ = false;
    for (int i = 0; i < 8; i++)
        resetRefDefaults(refs_[i]);
    return true;
}

bool Av1Parser::updateRefsAndCommit(const Av1FrameHeader &h) {
    for (uint32_t i = 0; i < 8; i++) {
        if ((h.refreshFrameFlags & (1u << i)) == 0)
            continue;
        RefState &r = refs_[i];
        r.valid = true;
        r.frameType = h.frameType;
        r.upscaledWidth = h.upscaledWidth;
        r.frameWidth = h.frameWidth;
        r.frameHeight = h.frameHeight;
        r.renderWidth = h.renderWidth;
        r.renderHeight = h.renderHeight;
        r.bitDepth = seq_.bitDepth;
        r.orderHint = h.orderHint;
        r.frameId = h.currentFrameId;
        memcpy(r.loopFilterRefDeltas, h.loopFilterRefDeltas, sizeof(r.loopFilterRefDeltas));
        memcpy(r.loopFilterModeDeltas, h.loopFilterModeDeltas, sizeof(r.loopFilterModeDeltas));
        for (uint32_t s = 0; s < 8; s++) {
            for (uint32_t j = 0; j < 8; j++) {
                r.featureEnabled[s][j] = h.featureEnabled[s][j] ? 1u : 0u;
                r.featureValue[s][j] = h.featureValue[s][j];
            }
        }
    }
    return true;
}

Av1Parser::Result Av1Parser::parseFrameHeaderPayload(const uint8_t *payload, size_t payloadSize,
                                                     uint32_t payloadAbsOffset, bool frameObu,
                                                     uint8_t temporalId, uint8_t spatialId) {
    Result out{};
    if (!seq_.valid || !payload || payloadSize == 0)
        return out;

    BitReader br(payload, payloadSize);
    Av1FrameHeader h{};
    RefState refs[8];
    memcpy(refs, refs_, sizeof(refs));

    bool frameIsIntra = false;
    if (seq_.reducedStillPictureHeader) {
        h.frameType = 0;
        h.showFrame = true;
        h.showableFrame = false;
        frameIsIntra = true;
    } else {
        h.showExisting = br.bit() != 0;
        if (h.showExisting) {
            h.frameToShowMapIdx = static_cast<uint8_t>(br.bits(3));
            const RefState &r = refs[h.frameToShowMapIdx];
            if (!r.valid)
                return out;
            if (seq_.frameIdNumbersPresent) {
                const uint32_t idLen = seq_.deltaFrameIdLengthMinus2 +
                                       seq_.additionalFrameIdLengthMinus1 + 3u;
                (void)br.bits(idLen);
            }
            if (seq_.decoderModelInfoPresent && !seq_.equalPictureInterval)
                (void)br.bits(seq_.framePresentationTimeLengthMinus1 + 1u);
            h.frameType = r.frameType;
            h.refreshFrameFlags = h.frameType == 0 ? 0xff : 0;
            h.currentFrameId = r.frameId;
            h.upscaledWidth = r.upscaledWidth;
            h.frameWidth = r.frameWidth;
            h.frameHeight = r.frameHeight;
            h.renderWidth = r.renderWidth;
            h.renderHeight = r.renderHeight;
            h.orderHint = r.orderHint;
            if (br.overflowed())
                return out;
            h.headerBitSize = static_cast<uint32_t>(br.bitOffset());
            h.uncompressedHeaderSize = static_cast<uint32_t>((br.bitOffset() + 7u) / 8u);
            if (!checkHeaderTail(br, payloadSize, true))
                return out;
            h.valid = true;
            out.ok = true;
            out.hasFrame = true;
            out.header = h;
            return out;
        }
        h.frameType = static_cast<uint8_t>(br.bits(2));
        frameIsIntra = (h.frameType == 0 || h.frameType == 2);
        h.showFrame = br.bit() != 0;
        if (seq_.decoderModelInfoPresent && !seq_.equalPictureInterval && h.showFrame)
            (void)br.bits(seq_.framePresentationTimeLengthMinus1 + 1u);
        if (h.showFrame)
            h.showableFrame = h.frameType != 0;
        else
            h.showableFrame = br.bit() != 0;
        if (h.frameType == 3 || (h.frameType == 0 && h.showFrame))
            h.errorResilient = true;
        else
            h.errorResilient = br.bit() != 0;
    }

    if (h.frameType == 0 && h.showFrame) {
        for (int i = 0; i < 8; i++) {
            refs[i].valid = false;
            refs[i].orderHint = 0;
        }
    }

    h.disableCdfUpdate = br.bit() != 0;
    if (seq_.seqForceScreenContentTools == 2)
        h.allowScreenContentTools = br.bit() != 0;
    else
        h.allowScreenContentTools = seq_.seqForceScreenContentTools != 0;
    if (h.allowScreenContentTools) {
        if (seq_.seqForceIntegerMv == 2)
            h.forceIntegerMv = br.bit() != 0;
        else
            h.forceIntegerMv = seq_.seqForceIntegerMv != 0;
    } else {
        h.forceIntegerMv = false;
    }

    const uint32_t idLen = seq_.frameIdNumbersPresent
                               ? (seq_.deltaFrameIdLengthMinus2 +
                                  seq_.additionalFrameIdLengthMinus1 + 3u)
                               : 0u;
    if (seq_.frameIdNumbersPresent) {
        if (idLen == 0 || idLen > 31u)
            return out;
        h.currentFrameId = br.bits(idLen);
        const uint32_t diffLen = seq_.deltaFrameIdLengthMinus2 + 2u;
        if (diffLen == 0 || diffLen >= idLen)
            return out;
        const uint32_t diffWindow = 1u << diffLen;
        const uint32_t idRange = 1u << idLen;
        for (int i = 0; i < 8; i++) {
            if (h.currentFrameId > diffWindow) {
                if (refs[i].frameId > h.currentFrameId ||
                    refs[i].frameId < h.currentFrameId - diffWindow)
                    refs[i].valid = false;
            } else {
                if (refs[i].frameId > h.currentFrameId &&
                    refs[i].frameId < (idRange + h.currentFrameId - diffWindow))
                    refs[i].valid = false;
            }
        }
    } else {
        h.currentFrameId = 0;
    }

    if (h.frameType == 3)
        h.frameSizeOverride = true;
    else if (seq_.reducedStillPictureHeader)
        h.frameSizeOverride = false;
    else
        h.frameSizeOverride = br.bit() != 0;

    if (seq_.enableOrderHint && seq_.orderHintBits > 0)
        h.orderHint = static_cast<uint8_t>(br.bits(seq_.orderHintBits));
    else
        h.orderHint = 0;

    if (frameIsIntra || h.errorResilient)
        h.primaryRefFrame = 7;
    else
        h.primaryRefFrame = static_cast<uint8_t>(br.bits(3));

    if (seq_.decoderModelInfoPresent) {
        const bool bufferRemovalPresent = br.bit() != 0;
        if (bufferRemovalPresent) {
            for (uint32_t i = 0; i <= seq_.operatingPointsCntMinus1; i++) {
                if (!seq_.decoderModelPresentForThisOp[i])
                    continue;
                const uint16_t op = seq_.operatingPointIdc[i];
                const bool inTemporal = ((op >> temporalId) & 1u) != 0;
                const bool inSpatial = ((op >> (spatialId + 8u)) & 1u) != 0;
                if (op == 0 || (inTemporal && inSpatial))
                    (void)br.bits(seq_.bufferRemovalTimeLengthMinus1 + 1u);
            }
        }
    }

    if (h.frameType == 3 || (h.frameType == 0 && h.showFrame))
        h.refreshFrameFlags = 0xff;
    else
        h.refreshFrameFlags = static_cast<uint8_t>(br.bits(8));

    if ((!frameIsIntra || h.refreshFrameFlags != 0xff) && seq_.enableOrderHint) {
        for (int i = 0; i < 8; i++) {
            uint8_t ro = refs[i].orderHint;
            if (h.errorResilient)
                ro = static_cast<uint8_t>(br.bits(seq_.orderHintBits));
            if (ro != refs[i].orderHint)
                refs[i].valid = false;
        }
    }

    auto parseFrameSize = [&]() -> bool {
        uint32_t wMinus = seq_.maxFrameWidth - 1u;
        uint32_t hMinus = seq_.maxFrameHeight - 1u;
        if (h.frameSizeOverride) {
            wMinus = br.bits(seq_.frameWidthBitsMinus1 + 1u);
            hMinus = br.bits(seq_.frameHeightBitsMinus1 + 1u);
        }
        h.upscaledWidth = wMinus + 1u;
        h.frameHeight = hMinus + 1u;
        if (seq_.enableSuperres)
            h.useSuperres = br.bit() != 0;
        else
            h.useSuperres = false;
        uint32_t denom = 8;
        if (h.useSuperres)
            denom = br.bits(3) + 9u;
        h.superresDenom = static_cast<uint8_t>(denom);
        if (h.upscaledWidth > seq_.maxFrameWidth || h.frameHeight > seq_.maxFrameHeight)
            return false;
        h.frameWidth = (h.upscaledWidth * 8u + denom / 2u) / denom;
        return h.frameWidth > 0 && h.frameHeight > 0 && !br.overflowed();
    };

    auto parseRenderSize = [&]() -> bool {
        const bool different = br.bit() != 0;
        if (different) {
            h.renderWidth = br.bits(16) + 1u;
            h.renderHeight = br.bits(16) + 1u;
        } else {
            h.renderWidth = h.upscaledWidth;
            h.renderHeight = h.frameHeight;
        }
        return h.renderWidth > 0 && h.renderHeight > 0 && !br.overflowed();
    };

    if (h.frameType == 0 || h.frameType == 2) {
        if (!parseFrameSize())
            return out;
        if (!parseRenderSize())
            return out;
        if (h.allowScreenContentTools && h.upscaledWidth == h.frameWidth)
            h.allowIntrabc = br.bit() != 0;
        else
            h.allowIntrabc = false;
    } else {
        if (!seq_.enableOrderHint)
            h.frameRefsShortSignaling = 0;
        else
            h.frameRefsShortSignaling = br.bit() != 0;
        if (h.frameRefsShortSignaling) {
            h.lastFrameIdx = static_cast<uint8_t>(br.bits(3));
            h.goldenFrameIdx = static_cast<uint8_t>(br.bits(3));
            int8_t refIdx[7] = {-1, -1, -1, -1, -1, -1, -1};
            refIdx[0] = static_cast<int8_t>(h.lastFrameIdx);
            refIdx[3] = static_cast<int8_t>(h.goldenFrameIdx);
            uint8_t used[8] = {};
            used[h.lastFrameIdx] = 1;
            used[h.goldenFrameIdx] = 1;
            const int32_t curHint = 1 << (seq_.orderHintBits - 1u);
            int32_t shifted[8] = {};
            for (int i = 0; i < 8; i++)
                shifted[i] = curHint + relativeDist(seq_, refs[i].orderHint, h.orderHint);
            int32_t latest = shifted[h.lastFrameIdx];
            int32_t earliest = shifted[h.goldenFrameIdx];
            int ref = -1;
            for (int i = 0; i < 8; i++) {
                const int32_t hint = shifted[i];
                if (!used[i] && hint >= curHint && (ref < 0 || hint >= latest)) {
                    ref = i;
                    latest = hint;
                }
            }
            if (ref >= 0) {
                refIdx[6] = static_cast<int8_t>(ref);
                used[ref] = 1;
            }
            ref = -1;
            for (int i = 0; i < 8; i++) {
                const int32_t hint = shifted[i];
                if (!used[i] && hint >= curHint && (ref < 0 || hint < earliest)) {
                    ref = i;
                    earliest = hint;
                }
            }
            if (ref >= 0) {
                refIdx[4] = static_cast<int8_t>(ref);
                used[ref] = 1;
            }
            ref = -1;
            for (int i = 0; i < 8; i++) {
                const int32_t hint = shifted[i];
                if (!used[i] && hint >= curHint && (ref < 0 || hint < earliest)) {
                    ref = i;
                    earliest = hint;
                }
            }
            if (ref >= 0) {
                refIdx[5] = static_cast<int8_t>(ref);
                used[ref] = 1;
            }
            static const int kFallbackOrder[5] = {1, 2, 4, 5, 6};
            for (int k = 0; k < 5; k++) {
                const int idx = kFallbackOrder[k];
                if (refIdx[idx] < 0) {
                    ref = -1;
                    for (int j = 0; j < 8; j++) {
                        const int32_t hint = shifted[j];
                        if (!used[j] && hint < curHint && (ref < 0 || hint >= latest)) {
                            ref = j;
                            latest = hint;
                        }
                    }
                    if (ref >= 0) {
                        refIdx[idx] = static_cast<int8_t>(ref);
                        used[ref] = 1;
                    }
                }
            }
            ref = -1;
            for (int i = 0; i < 8; i++) {
                if (ref < 0 || shifted[i] < earliest) {
                    ref = i;
                    earliest = shifted[i];
                }
            }
            for (int i = 0; i < 7; i++) {
                if (refIdx[i] < 0)
                    refIdx[i] = static_cast<int8_t>(ref);
                h.refFrameIdx[i] = static_cast<uint8_t>(refIdx[i]);
            }
        }
        for (int i = 0; i < 7; i++) {
            if (!h.frameRefsShortSignaling)
                h.refFrameIdx[i] = static_cast<uint8_t>(br.bits(3));
            if (seq_.frameIdNumbersPresent)
                (void)br.bits(seq_.deltaFrameIdLengthMinus2 + 2u);
            if (!refs[h.refFrameIdx[i]].valid)
                return out;
        }
        if (h.frameSizeOverride && !h.errorResilient) {
            bool found = false;
            for (int i = 0; i < 7; i++) {
                const bool foundRef = br.bit() != 0;
                if (foundRef && !found) {
                    const RefState &r = refs[h.refFrameIdx[i]];
                    if (!r.valid)
                        return out;
                    h.upscaledWidth = r.upscaledWidth;
                    h.frameWidth = r.upscaledWidth;
                    h.frameHeight = r.frameHeight;
                    h.renderWidth = r.renderWidth;
                    h.renderHeight = r.renderHeight;
                    found = true;
                }
            }
            if (!found) {
                if (!parseFrameSize())
                    return out;
                if (!parseRenderSize())
                    return out;
            } else {
                if (seq_.enableSuperres)
                    h.useSuperres = br.bit() != 0;
                else
                    h.useSuperres = false;
                uint32_t denom = 8;
                if (h.useSuperres)
                    denom = br.bits(3) + 9u;
                h.superresDenom = static_cast<uint8_t>(denom);
                if (h.upscaledWidth > seq_.maxFrameWidth || h.frameHeight > seq_.maxFrameHeight)
                    return out;
                h.frameWidth = (h.upscaledWidth * 8u + denom / 2u) / denom;
                if (h.frameWidth == 0 || h.frameHeight == 0)
                    return out;
            }
        } else {
            if (!parseFrameSize())
                return out;
            if (!parseRenderSize())
                return out;
        }
        if (h.forceIntegerMv)
            h.allowHighPrecisionMv = false;
        else
            h.allowHighPrecisionMv = br.bit() != 0;
        if (br.bit()) {
            h.interpolationFilter = 4;   // SWITCHABLE
        } else {
            h.interpolationFilter = static_cast<uint8_t>(br.bits(2));
        }
        h.isMotionModeSwitchable = br.bit() != 0;
        if (h.errorResilient || !seq_.enableRefFrameMvs)
            h.useRefFrameMvs = false;
        else
            h.useRefFrameMvs = br.bit() != 0;
        for (int i = 0; i < 7; i++) {
            const uint8_t hint = refs[h.refFrameIdx[i]].orderHint;
            h.refFrameSignBias[i] =
                seq_.enableOrderHint ? (relativeDist(seq_, hint, h.orderHint) > 0 ? 1u : 0u) : 0u;
        }
        h.allowIntrabc = false;
    }

    if (seq_.reducedStillPictureHeader || h.disableCdfUpdate)
        h.disableFrameEndUpdateCdf = true;
    else
        h.disableFrameEndUpdateCdf = br.bit() != 0;

    // ---- tile_info() ----
    {
        const uint32_t miCols = 2u * ((h.frameWidth + 7u) >> 3);
        const uint32_t miRows = 2u * ((h.frameHeight + 7u) >> 3);
        const uint32_t sbCols = seq_.use128x128Superblock ? ((miCols + 31u) >> 5) : ((miCols + 15u) >> 4);
        const uint32_t sbRows = seq_.use128x128Superblock ? ((miRows + 31u) >> 5) : ((miRows + 15u) >> 4);
        const uint32_t sbShift = seq_.use128x128Superblock ? 5u : 4u;
        const uint32_t sbSize = sbShift + 2u;
        uint32_t maxTileWidthSb = kAv1MaxTileWidth >> sbSize;
        uint32_t maxTileAreaSb = kAv1MaxTileArea >> (2u * sbSize);
        const uint32_t minLog2TileCols = tileLog2(maxTileWidthSb, sbCols);
        const uint32_t maxLog2TileCols = tileLog2(1, sbCols < kAv1MaxTileCols ? sbCols : kAv1MaxTileCols);
        const uint32_t maxLog2TileRows = tileLog2(1, sbRows < kAv1MaxTileRows ? sbRows : kAv1MaxTileRows);
        const uint32_t minLog2Tiles =
            minLog2TileCols > tileLog2(maxTileAreaSb, sbRows * sbCols)
                ? minLog2TileCols
                : tileLog2(maxTileAreaSb, sbRows * sbCols);
        if (sbCols == 0 || sbRows == 0)
            return out;
        h.uniformTileSpacing = br.bit() != 0;
        uint32_t tileColsLog2 = 0, tileRowsLog2 = 0;
        if (h.uniformTileSpacing) {
            tileColsLog2 = readIncrement(br, minLog2TileCols, maxLog2TileCols);
            const uint32_t tileWidthSb = (sbCols + (1u << tileColsLog2) - 1u) >> tileColsLog2;
            uint32_t off = 0, j = 0;
            while (off < sbCols && j < kAv1MaxTileCols + 1) {
                h.tileColStarts[j++] = off;
                off += tileWidthSb;
            }
            h.tileCols = static_cast<uint8_t>((sbCols + tileWidthSb - 1u) / tileWidthSb);
            if (h.tileCols == 0 || h.tileCols > kAv1MaxTileCols)
                return out;
            const uint32_t minLog2TileRows = minLog2Tiles > tileColsLog2 ? minLog2Tiles - tileColsLog2 : 0u;
            tileRowsLog2 = readIncrement(br, minLog2TileRows, maxLog2TileRows);
            const uint32_t tileHeightSb = (sbRows + (1u << tileRowsLog2) - 1u) >> tileRowsLog2;
            off = 0;
            j = 0;
            while (off < sbRows && j < kAv1MaxTileRows + 1) {
                h.tileRowStarts[j++] = off;
                off += tileHeightSb;
            }
            h.tileRows = static_cast<uint8_t>((sbRows + tileHeightSb - 1u) / tileHeightSb);
            if (h.tileRows == 0 || h.tileRows > kAv1MaxTileRows)
                return out;
            h.tileColsLog2 = static_cast<uint8_t>(tileColsLog2);
            h.tileRowsLog2 = static_cast<uint8_t>(tileRowsLog2);
        } else {
            uint32_t widest = 0;
            uint32_t startSb = 0;
            int i = 0;
            while (startSb < sbCols && i < static_cast<int>(kAv1MaxTileCols)) {
                h.tileColStarts[i] = startSb;
                const uint32_t maxWidth = (sbCols - startSb) < maxTileWidthSb ? (sbCols - startSb) : maxTileWidthSb;
                const uint32_t widthMinus1 = readNS(br, maxWidth);
                const uint32_t sizeSb = widthMinus1 + 1u;
                if (sizeSb > widest)
                    widest = sizeSb;
                startSb += sizeSb;
                i++;
            }
            if (startSb != sbCols || i == 0)
                return out;
            h.tileCols = static_cast<uint8_t>(i);
            h.tileColsLog2 = static_cast<uint8_t>(tileLog2(1, i));
            if (minLog2Tiles > 0)
                maxTileAreaSb = (sbRows * sbCols) >> (minLog2Tiles + 1u);
            else
                maxTileAreaSb = sbRows * sbCols;
            const uint32_t maxTileHeightSb = (maxTileAreaSb / widest) > 1 ? (maxTileAreaSb / widest) : 1u;
            startSb = 0;
            i = 0;
            while (startSb < sbRows && i < static_cast<int>(kAv1MaxTileRows)) {
                h.tileRowStarts[i] = startSb;
                const uint32_t maxHeight = (sbRows - startSb) < maxTileHeightSb ? (sbRows - startSb) : maxTileHeightSb;
                const uint32_t heightMinus1 = readNS(br, maxHeight);
                startSb += heightMinus1 + 1u;
                i++;
            }
            if (startSb != sbRows || i == 0)
                return out;
            h.tileRows = static_cast<uint8_t>(i);
            h.tileRowsLog2 = static_cast<uint8_t>(tileLog2(1, i));
        }
        if (h.tileCols == 0 || h.tileRows == 0 ||
            static_cast<uint32_t>(h.tileCols) * h.tileRows > kAv1MaxTiles ||
            h.tileCols > kAv1MaxTileCols || h.tileRows > kAv1MaxTileRows)
            return out;
        h.tileColStarts[h.tileCols] = sbCols;
        h.tileRowStarts[h.tileRows] = sbRows;
        if (h.tileColsLog2 > 0 || h.tileRowsLog2 > 0) {
            h.contextUpdateTileId = static_cast<uint16_t>(
                br.bits(static_cast<uint32_t>(h.tileColsLog2) + h.tileRowsLog2));
            if (h.contextUpdateTileId >= static_cast<uint32_t>(h.tileCols) * h.tileRows)
                return out;
            h.tileSizeBytes = static_cast<uint8_t>(br.bits(2) + 1u);
        } else {
            h.contextUpdateTileId = 0;
            h.tileSizeBytes = 0xff;
        }
    }

    // ---- quantization_params() ----
    h.baseQIdx = static_cast<uint8_t>(br.bits(8));
    if (!readDeltaQ(br, h.deltaQYDc))
        return out;
    if (seq_.numPlanes > 1) {
        bool diffUv = false;
        if (seq_.separateUvDeltaQ)
            diffUv = br.bit() != 0;
        if (!readDeltaQ(br, h.deltaQUDc) || !readDeltaQ(br, h.deltaQUAc))
            return out;
        if (diffUv) {
            if (!readDeltaQ(br, h.deltaQVDc) || !readDeltaQ(br, h.deltaQVAc))
                return out;
        } else {
            h.deltaQVDc = h.deltaQUDc;
            h.deltaQVAc = h.deltaQUAc;
        }
    } else {
        h.deltaQUDc = h.deltaQUAc = h.deltaQVDc = h.deltaQVAc = 0;
    }
    h.usingQmatrix = br.bit() != 0;
    if (h.usingQmatrix) {
        h.qmY = static_cast<uint8_t>(br.bits(4));
        h.qmU = static_cast<uint8_t>(br.bits(4));
        if (seq_.separateUvDeltaQ)
            h.qmV = static_cast<uint8_t>(br.bits(4));
        else
            h.qmV = h.qmU;
    } else {
        h.qmY = h.qmU = h.qmV = 0xff;
    }

    // ---- segmentation_params() ----
    h.segmentationEnabled = br.bit() != 0;
    if (h.segmentationEnabled) {
        if (h.primaryRefFrame == 7) {
            h.segmentationUpdateMap = true;
            h.segmentationTemporalUpdate = false;
            h.segmentationUpdateData = true;
        } else {
            h.segmentationUpdateMap = br.bit() != 0;
            if (h.segmentationUpdateMap)
                h.segmentationTemporalUpdate = br.bit() != 0;
            else
                h.segmentationTemporalUpdate = false;
            h.segmentationUpdateData = br.bit() != 0;
        }
        static const uint8_t kBits[8] = {8, 6, 6, 6, 6, 3, 0, 0};
        static const uint8_t kSign[8] = {1, 1, 1, 1, 1, 0, 0, 0};
        const RefState *pref = nullptr;
        if (h.primaryRefFrame != 7 && h.primaryRefFrame < 7) {
            const RefState &pr = refs[h.refFrameIdx[h.primaryRefFrame]];
            if (pr.valid)
                pref = &pr;
        }
        for (int i = 0; i < 8; i++) {
            uint8_t mask = 0;
            for (int j = 0; j < 8; j++) {
                bool en = false;
                int32_t val = 0;
                if (h.segmentationUpdateData) {
                    en = br.bit() != 0;
                    if (en && kBits[j] > 0) {
                        if (kSign[j])
                            val = readSu(br, 1u + kBits[j]);
                        else
                            val = static_cast<int32_t>(br.bits(kBits[j]));
                    }
                } else if (pref) {
                    en = pref->featureEnabled[i][j] != 0;
                    val = pref->featureValue[i][j];
                }
                h.featureEnabled[i][j] = en;
                h.featureValue[i][j] = val;
                if (en)
                    mask |= static_cast<uint8_t>(1u << j);
            }
            h.featureMask[i] = mask;
        }
    } else {
        h.segmentationUpdateMap = false;
        h.segmentationTemporalUpdate = false;
        h.segmentationUpdateData = false;
    }

    // ---- delta_q_params(), delta_lf_params() ----
    h.deltaQPresent = h.baseQIdx > 0 ? (br.bit() != 0) : false;
    if (h.deltaQPresent)
        h.deltaQRes = static_cast<uint8_t>(br.bits(2));
    if (h.deltaQPresent) {
        if (!h.allowIntrabc)
            h.deltaLfPresent = br.bit() != 0;
        else
            h.deltaLfPresent = false;
        if (h.deltaLfPresent) {
            h.deltaLfRes = static_cast<uint8_t>(br.bits(2));
            h.deltaLfMulti = br.bit() != 0;
        }
    }

    // coded_lossless / all_lossless
    h.codedLossless = true;
    for (int i = 0; i < 8; i++) {
        int32_t qindex = h.baseQIdx;
        if (h.featureEnabled[i][0]) {
            qindex = static_cast<int32_t>(h.baseQIdx) + h.featureValue[i][0];
            if (qindex < 0)
                qindex = 0;
            if (qindex > 255)
                qindex = 255;
        }
        if (qindex != 0 || h.deltaQYDc != 0 || h.deltaQUDc != 0 || h.deltaQUAc != 0 ||
            h.deltaQVDc != 0 || h.deltaQVAc != 0)
            h.codedLossless = false;
    }
    h.allLossless = h.codedLossless && h.frameWidth == h.upscaledWidth;

    // ---- loop_filter_params() ----
    if (h.codedLossless || h.allowIntrabc) {
        h.loopFilterLevel[0] = h.loopFilterLevel[1] = 0;
        h.loopFilterLevel[2] = h.loopFilterLevel[3] = 0;
        static const int8_t kDefRef[8] = {1, 0, 0, 0, -1, 0, -1, -1};
        memcpy(h.loopFilterRefDeltas, kDefRef, sizeof(h.loopFilterRefDeltas));
        h.loopFilterModeDeltas[0] = h.loopFilterModeDeltas[1] = 0;
    } else {
        h.loopFilterLevel[0] = static_cast<uint8_t>(br.bits(6));
        h.loopFilterLevel[1] = static_cast<uint8_t>(br.bits(6));
        if (seq_.numPlanes > 1 &&
            (h.loopFilterLevel[0] != 0 || h.loopFilterLevel[1] != 0)) {
            h.loopFilterLevel[2] = static_cast<uint8_t>(br.bits(6));
            h.loopFilterLevel[3] = static_cast<uint8_t>(br.bits(6));
        }
        h.loopFilterSharpness = static_cast<uint8_t>(br.bits(3));
        h.loopFilterDeltaEnabled = br.bit() != 0;
        static const int8_t kDefRef[8] = {1, 0, 0, 0, -1, 0, -1, -1};
        static const int8_t kDefMode[2] = {0, 0};
        if (h.loopFilterDeltaEnabled) {
            const int8_t *refRef = kDefRef;
            const int8_t *refMode = kDefMode;
            const RefState *pref = nullptr;
            if (h.primaryRefFrame != 7 && h.primaryRefFrame < 7) {
                const RefState &pr = refs[h.refFrameIdx[h.primaryRefFrame]];
                if (pr.valid)
                    pref = &pr;
            }
            if (pref) {
                refRef = pref->loopFilterRefDeltas;
                refMode = pref->loopFilterModeDeltas;
            }
            h.loopFilterDeltaUpdate = br.bit() != 0;
            for (int i = 0; i < 8; i++) {
                bool update = false;
                if (h.loopFilterDeltaUpdate)
                    update = br.bit() != 0;
                if (update)
                    h.loopFilterRefDeltas[i] = static_cast<int8_t>(readSu(br, 1u + 6u));
                else
                    h.loopFilterRefDeltas[i] = refRef[i];
            }
            for (int i = 0; i < 2; i++) {
                bool update = false;
                if (h.loopFilterDeltaUpdate)
                    update = br.bit() != 0;
                if (update)
                    h.loopFilterModeDeltas[i] = static_cast<int8_t>(readSu(br, 1u + 6u));
                else
                    h.loopFilterModeDeltas[i] = refMode[i];
            }
        } else {
            memcpy(h.loopFilterRefDeltas, kDefRef, sizeof(h.loopFilterRefDeltas));
            memcpy(h.loopFilterModeDeltas, kDefMode, sizeof(h.loopFilterModeDeltas));
        }
    }

    // ---- cdef_params() ----
    if (h.codedLossless || h.allowIntrabc || !seq_.enableCdef) {
        h.cdefDampingMinus3 = 0;
        h.cdefBits = 0;
    } else {
        h.cdefDampingMinus3 = static_cast<uint8_t>(br.bits(2));
        h.cdefBits = static_cast<uint8_t>(br.bits(2));
        const uint32_t count = 1u << h.cdefBits;
        if (count > 8)
            return out;
        for (uint32_t i = 0; i < count; i++) {
            h.cdefYPriStrength[i] = static_cast<uint8_t>(br.bits(4));
            h.cdefYSecStrength[i] = static_cast<uint8_t>(br.bits(2));
            if (seq_.numPlanes > 1) {
                h.cdefUvPriStrength[i] = static_cast<uint8_t>(br.bits(4));
                h.cdefUvSecStrength[i] = static_cast<uint8_t>(br.bits(2));
            }
        }
    }

    // ---- lr_params() ----
    if (!(h.allLossless || h.allowIntrabc || !seq_.enableRestoration)) {
        bool usesLr = false;
        bool usesChroma = false;
        for (uint32_t plane = 0; plane < seq_.numPlanes; plane++) {
            h.frameRestorationType[plane] = static_cast<uint8_t>(br.bits(2));
            if (h.frameRestorationType[plane] != 0) {
                usesLr = true;
                if (plane > 0)
                    usesChroma = true;
            }
        }
        if (usesLr) {
            const uint32_t minShift = seq_.use128x128Superblock ? 1u : 0u;
            h.lrUnitShift = static_cast<uint8_t>(readIncrement(br, minShift, 2u));
            if (seq_.subsamplingX && seq_.subsamplingY && usesChroma)
                h.lrUvShift = static_cast<uint8_t>(br.bit());
            else
                h.lrUvShift = 0;
            for (uint32_t plane = 0; plane < 3; plane++) {
                int32_t v = 1 + h.lrUnitShift - (plane > 0 ? h.lrUvShift : 0);
                if (v < 0)
                    v = 0;
                if (v > 7)
                    v = 7;
                h.log2RestorationSizeMinus5[plane] = static_cast<uint8_t>(v);
            }
        }
    }

    // ---- read_tx_mode(), frame_reference_mode() ----
    if (h.codedLossless)
        h.txMode = 0;
    else
        h.txMode = static_cast<uint8_t>(readIncrement(br, 1u, 2u));
    if (h.frameType == 0 || h.frameType == 2)
        h.referenceSelect = false;
    else
        h.referenceSelect = br.bit() != 0;

    // ---- skip_mode_params() ----
    {
        bool skipAllowed = false;
        if (!(h.frameType == 0 || h.frameType == 2 || !h.referenceSelect ||
              !seq_.enableOrderHint)) {
            int forwardIdx = -1, backwardIdx = -1;
            int forwardHint = 0, backwardHint = 0;
            for (int i = 0; i < 7; i++) {
                const int refHint = refs[h.refFrameIdx[i]].orderHint;
                const int dist = relativeDist(seq_, static_cast<uint32_t>(refHint), h.orderHint);
                if (dist < 0) {
                    if (forwardIdx < 0 ||
                        relativeDist(seq_, static_cast<uint32_t>(refHint),
                                     static_cast<uint32_t>(forwardHint)) > 0) {
                        forwardIdx = i;
                        forwardHint = refHint;
                    }
                } else if (dist > 0) {
                    if (backwardIdx < 0 ||
                        relativeDist(seq_, static_cast<uint32_t>(refHint),
                                     static_cast<uint32_t>(backwardHint)) < 0) {
                        backwardIdx = i;
                        backwardHint = refHint;
                    }
                }
            }
            if (forwardIdx >= 0) {
                if (backwardIdx >= 0) {
                    skipAllowed = true;
                } else {
                    int secondForwardIdx = -1;
                    int secondForwardHint = 0;
                    for (int i = 0; i < 7; i++) {
                        const int refHint = refs[h.refFrameIdx[i]].orderHint;
                        if (relativeDist(seq_, static_cast<uint32_t>(refHint),
                                         static_cast<uint32_t>(forwardHint)) < 0) {
                            if (secondForwardIdx < 0 ||
                                relativeDist(seq_, static_cast<uint32_t>(refHint),
                                             static_cast<uint32_t>(secondForwardHint)) > 0) {
                                secondForwardIdx = i;
                                secondForwardHint = refHint;
                            }
                        }
                    }
                    if (secondForwardIdx >= 0)
                        skipAllowed = true;
                }
            }
        }
        if (skipAllowed)
            h.skipModePresent = br.bit() != 0;
        else
            h.skipModePresent = false;
    }

    if (frameIsIntra || h.errorResilient || !seq_.enableWarpedMotion)
        h.allowWarpedMotion = false;
    else
        h.allowWarpedMotion = br.bit() != 0;
    h.reducedTxSet = br.bit() != 0;

    // ---- global_motion_params() ----
    if (h.frameType != 0 && h.frameType != 2) {
        for (int ref = 0; ref < 7; ref++) {
            const bool isGlobal = br.bit() != 0;
            h.gmType[ref] = 0;
            if (isGlobal) {
                // Non-identity global motion (rotzoom/translation/affine) is not implemented by
                // this offline parser stage; reject explicitly instead of mis-parsing.
                return out;
            }
        }
    }

    // ---- film_grain_params() ----
    if (seq_.filmGrainParamsPresent && (h.showFrame || h.showableFrame)) {
        Av1FilmGrain &fg = h.filmGrain;
        fg.applyGrain = br.bit() != 0;
        if (fg.applyGrain) {
            fg.grainSeed = static_cast<uint16_t>(br.bits(16));
            if (h.frameType == 1)
                fg.updateGrain = br.bit() != 0;
            else
                fg.updateGrain = true;
            if (!fg.updateGrain) {
                fg.filmGrainParamsRefIdx = static_cast<uint8_t>(br.bits(3));
            } else {
                fg.numYPoints = static_cast<uint8_t>(br.bits(4));
                if (fg.numYPoints > 14)
                    return out;
                for (uint32_t i = 0; i < fg.numYPoints; i++) {
                    fg.scalingPointsY[i][0] = static_cast<uint8_t>(br.bits(8));
                    fg.scalingPointsY[i][1] = static_cast<uint8_t>(br.bits(8));
                    if (i > 0 && fg.scalingPointsY[i][0] <= fg.scalingPointsY[i - 1][0])
                        return out;
                }
                if (seq_.monoChrome)
                    fg.chromaScalingFromLuma = false;
                else
                    fg.chromaScalingFromLuma = br.bit() != 0;
                if (seq_.monoChrome || fg.chromaScalingFromLuma ||
                    (seq_.subsamplingX && seq_.subsamplingY && fg.numYPoints == 0)) {
                    fg.numCbPoints = 0;
                    fg.numCrPoints = 0;
                } else {
                    fg.numCbPoints = static_cast<uint8_t>(br.bits(4));
                    if (fg.numCbPoints > 10)
                        return out;
                    for (uint32_t i = 0; i < fg.numCbPoints; i++) {
                        fg.scalingPointsCb[i][0] = static_cast<uint8_t>(br.bits(8));
                        fg.scalingPointsCb[i][1] = static_cast<uint8_t>(br.bits(8));
                        if (i > 0 && fg.scalingPointsCb[i][0] <= fg.scalingPointsCb[i - 1][0])
                            return out;
                    }
                    fg.numCrPoints = static_cast<uint8_t>(br.bits(4));
                    if (fg.numCrPoints > 10)
                        return out;
                    for (uint32_t i = 0; i < fg.numCrPoints; i++) {
                        fg.scalingPointsCr[i][0] = static_cast<uint8_t>(br.bits(8));
                        fg.scalingPointsCr[i][1] = static_cast<uint8_t>(br.bits(8));
                        if (i > 0 && fg.scalingPointsCr[i][0] <= fg.scalingPointsCr[i - 1][0])
                            return out;
                    }
                }
                fg.grainScalingMinus8 = static_cast<uint8_t>(br.bits(2));
                fg.arCoeffLag = static_cast<uint8_t>(br.bits(2));
                const uint32_t numPosLuma = 2u * fg.arCoeffLag * (fg.arCoeffLag + 1u);
                uint32_t numPosChroma = numPosLuma;
                if (fg.numYPoints > 0) {
                    numPosChroma = numPosLuma + 1u;
                    for (uint32_t i = 0; i < numPosLuma; i++)
                        fg.arCoeffsYPlus128[i] = static_cast<int16_t>(br.bits(8));
                }
                if (fg.chromaScalingFromLuma || fg.numCbPoints > 0) {
                    for (uint32_t i = 0; i < numPosChroma; i++)
                        fg.arCoeffsCbPlus128[i] = static_cast<int16_t>(br.bits(8));
                }
                if (fg.chromaScalingFromLuma || fg.numCrPoints > 0) {
                    for (uint32_t i = 0; i < numPosChroma; i++)
                        fg.arCoeffsCrPlus128[i] = static_cast<int16_t>(br.bits(8));
                }
                fg.arCoeffShiftMinus6 = static_cast<uint8_t>(br.bits(2));
                fg.grainScaleShift = static_cast<uint8_t>(br.bits(2));
                if (fg.numCbPoints > 0) {
                    fg.cbMult = static_cast<uint8_t>(br.bits(8));
                    fg.cbLumaMult = static_cast<uint8_t>(br.bits(8));
                    fg.cbOffset = static_cast<uint16_t>(br.bits(9));
                }
                if (fg.numCrPoints > 0) {
                    fg.crMult = static_cast<uint8_t>(br.bits(8));
                    fg.crLumaMult = static_cast<uint8_t>(br.bits(8));
                    fg.crOffset = static_cast<uint16_t>(br.bits(9));
                }
                fg.overlapFlag = br.bit() != 0;
                fg.clipToRestrictedRange = br.bit() != 0;
            }
        }
    }

    if (br.overflowed())
        return out;
    if (payloadSize > 0xffffffffu || payloadAbsOffset > 0xffffffffu - payloadSize)
        return out;
    h.headerBitSize = static_cast<uint32_t>(br.bitOffset());
    h.uncompressedHeaderSize = static_cast<uint32_t>((br.bitOffset() + 7u) / 8u);
    if (h.frameWidth == 0 || h.frameHeight == 0 || h.upscaledWidth == 0)
        return out;
    if (!frameObu && !checkHeaderTail(br, payloadSize, true))
        return out;
    h.valid = true;

    if (frameObu) {
        const uint32_t consumed = h.uncompressedHeaderSize;
        if (consumed > payloadSize)
            return out;
        // OBU_FRAME byte_alignment(): every pad bit between the frame header and tile_group_obu
        // must be zero.
        while (br.bitOffset() < static_cast<size_t>(consumed) * 8u) {
            if (br.bit() != 0)
                return out;
        }
        if (br.overflowed())
            return out;
        h.tileDataOffset = payloadAbsOffset + consumed;
        h.tileDataSize = static_cast<uint32_t>(payloadSize - consumed);
        const uint32_t numTiles = static_cast<uint32_t>(h.tileCols) * h.tileRows;
        if (numTiles == 0 || numTiles > kAv1MaxTiles || h.tileDataSize == 0)
            return out;
        if (numTiles == 1) {
            h.tileOffsets[0] = h.tileDataOffset;
            h.tileSizes[0] = h.tileDataSize;
            h.nextTileIdx = 1;
        } else {
            // OBU_FRAME carries tile_group_obu(sz) right after byte_alignment().
            pending_ = h;
            pendingValid_ = true;
            pendingTemporalId_ = temporalId;
            pendingSpatialId_ = spatialId;
            Result tg = parseTileGroupPayload(payload + consumed, payloadSize - consumed,
                                              payloadAbsOffset + consumed);
            if (!tg.ok || !tg.hasFrame) {
                pendingValid_ = false;
                return out;
            }
            // Every tile must lie inside this OBU_FRAME payload, in order and non-overlapping.
            if (tg.header.nextTileIdx != numTiles ||
                tg.header.tileOffsets[0] < payloadAbsOffset + consumed ||
                static_cast<uint64_t>(tg.header.tileOffsets[numTiles - 1u]) +
                        tg.header.tileSizes[numTiles - 1u] >
                    static_cast<uint64_t>(payloadAbsOffset) + payloadSize)
                return out;
            return tg;
        }
        updateRefsAndCommit(h);
        out.ok = true;
        out.hasFrame = true;
        out.header = h;
        return out;
    }

    pending_ = h;
    pendingValid_ = true;
    pendingTemporalId_ = temporalId;
    pendingSpatialId_ = spatialId;
    out.ok = true;
    out.needsTileGroup = true;
    out.header = h;
    return out;
}

Av1Parser::Result Av1Parser::parseTileGroupPayload(const uint8_t *payload, size_t payloadSize,
                                                   uint32_t absOffset) {
    Result out{};
    if (!pendingValid_ || !payload || payloadSize == 0)
        return out;
    if (payloadSize > 0xffffffffu || absOffset > 0xffffffffu - payloadSize)
        return out;
    BitReader br(payload, payloadSize);
    Av1FrameHeader h = pending_;
    const uint32_t numTiles = static_cast<uint32_t>(h.tileCols) * h.tileRows;
    if (numTiles == 0 || numTiles > kAv1MaxTiles)
        return out;
    bool present = false;
    if (numTiles > 1)
        present = br.bit() != 0;
    uint32_t tgStart = 0, tgEnd = numTiles - 1;
    if (numTiles > 1 && present) {
        const uint32_t tileBits = tileLog2(1, h.tileCols) + tileLog2(1, h.tileRows);
        tgStart = br.bits(tileBits);
        tgEnd = br.bits(tileBits);
        if (tgStart > tgEnd || tgEnd >= numTiles)
            return out;
    }
    if (tgStart != h.nextTileIdx)
        return out;
    if (!byteAlignZeros(br))
        return out;
    const uint32_t headerBytes = static_cast<uint32_t>((br.bitOffset() + 7u) / 8u);
    if (headerBytes > payloadSize || br.overflowed())
        return out;
    const uint32_t tileBytes = static_cast<uint32_t>(payloadSize - headerBytes);
    if (tileBytes == 0)
        return out;
    const uint32_t tileAbs = absOffset + headerBytes;
    h.tileDataOffset = tileAbs;
    h.tileDataSize = tileBytes;

    if (numTiles == 1) {
        h.tileOffsets[0] = tileAbs;
        h.tileSizes[0] = tileBytes;
    } else if (tgStart == tgEnd) {
        h.tileOffsets[tgStart] = tileAbs;
        h.tileSizes[tgStart] = tileBytes;
    } else {
        // Parse tile_size_minus_1 for every tile in [tgStart, tgEnd); the final tile in the group
        // consumes the remaining bytes. Fail closed on truncated or zero-sized tile payloads.
        if (h.tileSizeBytes < 1 || h.tileSizeBytes > 4)
            return out;
        const uint32_t tsb = h.tileSizeBytes;
        uint32_t pos = 0;
        for (uint32_t t = tgStart; t <= tgEnd; t++) {
            uint32_t tileSz = 0;
            if (t < tgEnd) {
                if (pos > tileBytes || tsb > tileBytes - pos)
                    return out;
                uint32_t v = 0;
                for (uint32_t b = 0; b < tsb; b++)
                    v |= static_cast<uint32_t>(payload[headerBytes + pos + b]) << (8u * b);
                pos += tsb;
                if (v == 0xffffffffu)
                    return out;
                tileSz = v + 1u;
                if (tileSz > tileBytes - pos)
                    return out;
            } else {
                tileSz = tileBytes - pos;
                if (tileSz == 0)
                    return out;
            }
            h.tileOffsets[t] = tileAbs + pos;
            h.tileSizes[t] = tileSz;
            pos += tileSz;
        }
        if (pos != tileBytes)
            return out;
    }

    const bool complete = tgEnd == numTiles - 1u;
    h.nextTileIdx = tgEnd + 1u;
    if (complete) {
        updateRefsAndCommit(h);
        pendingValid_ = false;
        out.ok = true;
        out.hasFrame = true;
        out.header = h;
    } else {
        pending_ = h;
        out.ok = true;
        out.hasFrame = false;
        out.needsTileGroup = true;
        out.header = h;
    }
    return out;
}

Av1Parser::Result Av1Parser::parseSample(const uint8_t *data, size_t size) {
    Result out{};
    if (!data || size == 0 || size > 0xffffffffu)
        return out;
    size_t pos = 0;
    const size_t startSize = size;
    bool sawSequence = false;
    const auto completeResult = [&](const Result &r) -> bool {
        if (!r.ok || !r.hasFrame)
            return false;
        if (r.header.showExisting)
            return true;
        return validateCompleteTileTable(r.header, startSize);
    };
    while (pos < startSize) {
        const uint8_t hdr = data[pos++];
        if (hdr & 0x80u)
            return out;   // forbidden bit
        const uint8_t type = static_cast<uint8_t>((hdr >> 3) & 0x0fu);
        const bool extension = (hdr & 0x04u) != 0;
        const bool hasSize = (hdr & 0x02u) != 0;
        if (hdr & 0x01u)
            return out;   // reserved bit
        uint8_t temporalId = 0, spatialId = 0;
        if (extension) {
            if (pos >= startSize)
                return out;
            const uint8_t eb = data[pos++];
            temporalId = static_cast<uint8_t>((eb >> 5) & 7u);
            spatialId = static_cast<uint8_t>((eb >> 3) & 3u);
            if ((eb & 7u) != 0)
                return out;
        }
        uint64_t payloadSize = 0;
        if (hasSize) {
            uint32_t shift = 0;
            bool done = false;
            for (int i = 0; i < 8; i++) {
                if (pos >= startSize)
                    return out;
                const uint8_t b = data[pos++];
                payloadSize |= static_cast<uint64_t>(b & 0x7fu) << shift;
                if ((b & 0x80u) == 0) {
                    done = true;
                    break;
                }
                shift += 7;
            }
            if (!done)
                return out;
        } else {
            payloadSize = startSize - pos;
        }
        if (payloadSize > startSize - pos)
            return out;
        const uint8_t *payload = data + pos;
        const uint32_t payloadAbs = static_cast<uint32_t>(pos);
        pos += static_cast<size_t>(payloadSize);

        if (type == 1) {
            if (!parseSequenceHeader(payload, static_cast<size_t>(payloadSize)))
                return out;
            sawSequence = true;
        } else if (type == 2) {
            if (payloadSize != 0)
                return out;   // OBU_TEMPORAL_DELIMITER carries no payload
            pendingValid_ = false;
        } else if (type == 3) {
            Result r = parseFrameHeaderPayload(payload, static_cast<size_t>(payloadSize),
                                               payloadAbs, false, temporalId, spatialId);
            if (!r.ok)
                return out;
            if (r.hasFrame) {
                if (pos != startSize || !completeResult(r))
                    return out;
                return r;   // show_existing_frame completes without a tile group
            }
            out.ok = true;
            out.needsTileGroup = true;
            out.header = r.header;
        } else if (type == 4) {
            if (!pendingValid_)
                return out;
            Result r = parseTileGroupPayload(payload, static_cast<size_t>(payloadSize), payloadAbs);
            if (!r.ok)
                return out;
            if (r.hasFrame) {
                if (pos != startSize || !completeResult(r))
                    return out;
                return r;
            }
            out.ok = true;
            out.needsTileGroup = true;
            out.header = r.header;
        } else if (type == 6) {
            Result r = parseFrameHeaderPayload(payload, static_cast<size_t>(payloadSize),
                                               payloadAbs, true, temporalId, spatialId);
            if (!r.ok)
                return out;
            if (r.hasFrame) {
                if (pos != startSize || !completeResult(r))
                    return out;
                return r;
            }
        } else if (type == 7) {
            // Redundant frame header OBU: ignored (the primary frame header carries the frame).
        } else if (type == 8) {
            if (payloadSize < 4)
                return out;
            tileList_.valid = true;
            tileList_.outputFrameWidthInTilesMinus1 = payload[0];
            tileList_.outputFrameHeightInTilesMinus1 = payload[1];
            tileList_.tileCountMinus1 = static_cast<uint16_t>(payload[2] | (payload[3] << 8));
        } else if (type == 5 || type == 15) {
            // metadata / padding acceptable
        } else {
            // Reserved or unsupported OBU type: fail closed.
            return out;
        }
    }
    if (out.ok)
        return out;
    // A sample containing only a sequence header, or only a frame-header OBU (tile group follows
    // in another call), is accepted-but-incomplete rather than a decode error.
    if (sawSequence) {
        out.ok = true;
        out.hasFrame = false;
        out.needsTileGroup = pendingValid_;
        if (pendingValid_)
            out.header = pending_;
        return out;
    }
    if (pendingValid_) {
        out.ok = true;
        out.needsTileGroup = true;
        out.header = pending_;
    }
    return out;
}

} // namespace phx_vcn
