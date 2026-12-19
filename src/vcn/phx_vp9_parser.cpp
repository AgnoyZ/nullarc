#include "phx_vp9_parser.h"

#include <string.h>

#include "phx_bitstream.h"

namespace phx_vcn {
namespace {

constexpr uint32_t kVp9SyncCode = 0x498342u;
constexpr uint32_t kVp9MaxDim = 8192u;

int32_t readSignedInv(BitReader &br, uint32_t bits) {
    const uint32_t mag = br.bits(bits);
    const uint32_t sign = br.bit();
    return sign ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag);
}

uint32_t readDecode012(BitReader &br) {
    if (br.bit() == 0)
        return 0;
    if (br.bit() == 0)
        return 1;
    return 2;
}

bool readColorConfig(BitReader &br, Vp9FrameHeader &h, bool keyframeOrIntra) {
    // profile is already parsed: 0 (8-bit 4:2:0), 1, 2 (10/12-bit 4:2:0), 3.
    if (h.profile > 3)
        return false;
    if (h.profile <= 1) {
        h.bitDepth = 8;
    } else {
        const uint32_t b = br.bit();
        h.bitDepth = static_cast<uint8_t>(10 + 2u * b);
        if (h.bitDepth == 12)
            return false;   // VCN 4.0.2 VP9 supports 8/10-bit only
    }
    h.colorSpace = static_cast<uint8_t>(br.bits(3));
    if (h.colorSpace == 7) {   // RGB, only profile 1/3
        if ((h.profile & 1u) == 0)
            return false;
        if (h.profile & 1u) {
            if (br.bit() != 0)
                return false;
        }
        h.subsamplingX = 0;
        h.subsamplingY = 0;
        h.fullRange = true;
        h.chromaFormat = 1;   // not supported as a VCN 4:2:0 decode
        return false;
    }
    h.fullRange = br.bit() != 0;
    if (h.profile & 1u) {
        h.subsamplingX = static_cast<uint8_t>(br.bit());
        h.subsamplingY = static_cast<uint8_t>(br.bit());
        if (h.subsamplingX == 0 || h.subsamplingY == 0)
            return false;   // 4:2:2 / 4:4:4 / 4:4:0 not supported by this path
        if (br.bit() != 0)
            return false;   // reserved
    } else {
        h.subsamplingX = 1;
        h.subsamplingY = 1;
    }
    (void)keyframeOrIntra;
    return h.subsamplingX == 1 && h.subsamplingY == 1 && h.chromaFormat == 1;
}

} // namespace

bool isVp9SyncCode(uint32_t value) {
    return value == kVp9SyncCode;
}

bool parseVp9SuperframeIndex(const uint8_t *data, size_t size, Vp9SuperframeSlice slicesOut[8],
                             uint32_t &sliceCountOut) {
    sliceCountOut = 0;
    if (!data || size == 0 || !slicesOut)
        return false;
    const uint8_t marker = data[size - 1];
    if ((marker & 0xe0u) != 0xc0u) {
        slicesOut[0] = Vp9SuperframeSlice{0, size};
        sliceCountOut = 1;
        return true;
    }
    const uint32_t bytesPerFrameSize = ((marker >> 3) & 0x3u) + 1u;
    const uint32_t framesInSuperframe = (marker & 0x7u) + 1u;
    const size_t indexSize = 2u + static_cast<size_t>(bytesPerFrameSize) * framesInSuperframe;
    if (indexSize > size)
        return false;
    const size_t indexStart = size - indexSize;
    if (data[indexStart] != marker)
        return false;
    size_t pos = 0;
    for (uint32_t i = 0; i < framesInSuperframe; i++) {
        uint64_t frameSize = 0;
        const size_t szOff = indexStart + 1u + static_cast<size_t>(i) * bytesPerFrameSize;
        for (uint32_t b = 0; b < bytesPerFrameSize; b++)
            frameSize |= static_cast<uint64_t>(data[szOff + b]) << (8u * b);
        if (frameSize == 0 || frameSize > indexStart - pos)
            return false;
        slicesOut[i] = Vp9SuperframeSlice{pos, static_cast<size_t>(frameSize)};
        pos += static_cast<size_t>(frameSize);
    }
    if (pos != indexStart)
        return false;
    sliceCountOut = framesInSuperframe;
    return true;
}

void Vp9Parser::reset() {
    last_ = Vp9FrameHeader{};
    memset(refs_, 0, sizeof(refs_));
}

Vp9Parser::Result Vp9Parser::parseFrame(const uint8_t *data, size_t size) {
    Result out{};
    out.header.valid = false;
    if (!data || size < 1)
        return out;

    BitReader br(data, size);
    Vp9FrameHeader h{};

    // Frame marker == 0b10.
    if (br.bits(2) != 2)
        return out;

    h.profile = static_cast<uint8_t>(br.bit());
    h.profile |= static_cast<uint8_t>(br.bit() << 1);
    if (h.profile == 3)
        h.profile = static_cast<uint8_t>(h.profile + br.bit());
    if (h.profile != 0 && h.profile != 2)
        return out;   // only 4:2:0 profiles 0 and 2 are supported

    h.showExisting = br.bit() != 0;
    if (h.showExisting) {
        h.frameToShow = static_cast<uint8_t>(br.bits(3));
        if (!refs_[h.frameToShow].valid)
            return out;
        const uint8_t expectedDepth = (h.profile == 2) ? 10u : 8u;
        if (refs_[h.frameToShow].bitDepth != expectedDepth)
            return out;
        h.keyFrame = false;
        h.width = refs_[h.frameToShow].width;
        h.height = refs_[h.frameToShow].height;
        h.displayWidth = h.width;
        h.displayHeight = h.height;
        h.bitDepth = refs_[h.frameToShow].bitDepth;
        h.uncompressedHeaderSize = static_cast<uint32_t>((br.bitOffset() + 7u) / 8u);
        if (br.overflowed())
            return out;
        h.valid = true;
        last_ = h;
        out.ok = true;
        out.header = h;
        return out;
    }

    h.keyFrame = br.bit() == 0;             // inverted key frame flag
    const bool show = br.bit() != 0;
    h.showFrame = show;
    h.invisible = !show;
    h.errorResilient = br.bit() != 0;
    h.usePrevFrameMvs = !h.errorResilient && !h.invisible;

    if (h.keyFrame) {
        if (br.bits(24) != kVp9SyncCode)
            return out;
        if (!readColorConfig(br, h, true))
            return out;
        h.refreshFrameFlags = 0xff;
        h.width = br.bits(16) + 1u;
        h.height = br.bits(16) + 1u;
        if (br.bit()) {
            h.displayWidth = br.bits(16) + 1u;
            h.displayHeight = br.bits(16) + 1u;
        } else {
            h.displayWidth = h.width;
            h.displayHeight = h.height;
        }
    } else {
        h.intraOnly = h.invisible ? (br.bit() != 0) : false;
        h.resetFrameContext = h.errorResilient ? 0 : br.bits(2);

        if (h.intraOnly) {
            if (br.bits(24) != kVp9SyncCode)
                return out;
            if (h.profile >= 2) {
                if (!readColorConfig(br, h, true))
                    return out;
            } else {
                h.bitDepth = 8;
                h.subsamplingX = 1;
                h.subsamplingY = 1;
                h.colorSpace = 2;
                h.fullRange = false;
            }
            h.refreshFrameFlags = static_cast<uint8_t>(br.bits(8));
            h.width = br.bits(16) + 1u;
            h.height = br.bits(16) + 1u;
            if (br.bit()) {
                h.displayWidth = br.bits(16) + 1u;
                h.displayHeight = br.bits(16) + 1u;
            } else {
                h.displayWidth = h.width;
                h.displayHeight = h.height;
            }
        } else {
            // Inter frames inherit bit depth from the profile (Profile 0 -> 8-bit, Profile 2 -> 10-bit)
            // and require every referenced slot to match.
            h.bitDepth = (h.profile == 2) ? 10u : 8u;
            h.subsamplingX = 1;
            h.subsamplingY = 1;
            h.refreshFrameFlags = static_cast<uint8_t>(br.bits(8));
            for (int i = 0; i < 3; i++) {
                h.refFrameIdx[i] = static_cast<uint8_t>(br.bits(3));
                const uint32_t sb = br.bit();
                h.refFrameSignBias[i] = (sb && !h.errorResilient) ? 1 : 0;
            }
            for (int i = 0; i < 3; i++) {
                if (!refs_[h.refFrameIdx[i]].valid ||
                    refs_[h.refFrameIdx[i]].bitDepth != h.bitDepth)
                    return out;   // missing or mismatched-depth reference
            }
            const bool useRef0 = br.bit() != 0;
            const bool useRef1 = !useRef0 && br.bit() != 0;
            const bool useRef2 = !useRef0 && !useRef1 && br.bit() != 0;
            if (useRef0) {
                h.width = refs_[h.refFrameIdx[0]].width;
                h.height = refs_[h.refFrameIdx[0]].height;
            } else if (useRef1) {
                h.width = refs_[h.refFrameIdx[1]].width;
                h.height = refs_[h.refFrameIdx[1]].height;
            } else if (useRef2) {
                h.width = refs_[h.refFrameIdx[2]].width;
                h.height = refs_[h.refFrameIdx[2]].height;
            } else {
                h.width = br.bits(16) + 1u;
                h.height = br.bits(16) + 1u;
            }
            h.usePrevFrameMvs = h.usePrevFrameMvs && refs_[h.refFrameIdx[0]].valid &&
                                refs_[h.refFrameIdx[0]].width == h.width &&
                                refs_[h.refFrameIdx[0]].height == h.height;
            if (br.bit()) {
                h.displayWidth = br.bits(16) + 1u;
                h.displayHeight = br.bits(16) + 1u;
            } else {
                h.displayWidth = h.width;
                h.displayHeight = h.height;
            }
            h.allowHighPrecisionMv = br.bit() != 0;
            if (br.bit()) {
                h.interpFilter = 4;   // switchable
            } else {
                h.interpFilter = static_cast<uint8_t>(br.bits(2));
            }
        }
    }

    h.refreshFrameContext = h.errorResilient ? false : (br.bit() != 0);
    h.frameParallelDecoding = h.errorResilient ? true : (br.bit() != 0);
    h.frameContextIdx = static_cast<uint8_t>(br.bits(2));
    if (h.keyFrame || h.intraOnly)
        h.frameContextIdx = 0;

    if (h.keyFrame || h.errorResilient || h.intraOnly) {
        h.loopFilterRefDeltas[0] = 1;
        h.loopFilterRefDeltas[1] = 0;
        h.loopFilterRefDeltas[2] = -1;
        h.loopFilterRefDeltas[3] = -1;
        h.loopFilterModeDeltas[0] = 0;
        h.loopFilterModeDeltas[1] = 0;
        memset(h.featureData, 0, sizeof(h.featureData));
        memset(h.featureMask, 0, sizeof(h.featureMask));
    } else {
        // Inherit persistent segmentation state from the previous frame.
        memcpy(h.featureData, last_.featureData, sizeof(h.featureData));
        memcpy(h.featureMask, last_.featureMask, sizeof(h.featureMask));
        memcpy(h.treeProbs, last_.treeProbs, sizeof(h.treeProbs));
        memcpy(h.predProbs, last_.predProbs, sizeof(h.predProbs));
        memcpy(h.loopFilterRefDeltas, last_.loopFilterRefDeltas, sizeof(h.loopFilterRefDeltas));
        memcpy(h.loopFilterModeDeltas, last_.loopFilterModeDeltas, sizeof(h.loopFilterModeDeltas));
    }

    h.loopFilterLevel = static_cast<uint8_t>(br.bits(6));
    h.sharpnessLevel = static_cast<uint8_t>(br.bits(3));
    h.modeRefDeltaEnabled = br.bit() != 0;
    if (h.modeRefDeltaEnabled) {
        h.modeRefDeltaUpdate = br.bit() != 0;
        if (h.modeRefDeltaUpdate) {
            for (int i = 0; i < 4; i++) {
                if (br.bit())
                    h.loopFilterRefDeltas[i] = static_cast<int8_t>(readSignedInv(br, 6));
            }
            for (int i = 0; i < 2; i++) {
                if (br.bit())
                    h.loopFilterModeDeltas[i] = static_cast<int8_t>(readSignedInv(br, 6));
            }
        }
    }

    h.baseQindex = static_cast<uint8_t>(br.bits(8));
    h.yDcDeltaQ = br.bit() ? static_cast<int8_t>(readSignedInv(br, 4)) : 0;
    h.uvDcDeltaQ = br.bit() ? static_cast<int8_t>(readSignedInv(br, 4)) : 0;
    h.uvAcDeltaQ = br.bit() ? static_cast<int8_t>(readSignedInv(br, 4)) : 0;
    h.lossless = h.baseQindex == 0 && h.yDcDeltaQ == 0 && h.uvDcDeltaQ == 0 && h.uvAcDeltaQ == 0;

    h.segmentationEnabled = br.bit() != 0;
    if (h.segmentationEnabled) {
        h.segmentationUpdateMap = br.bit() != 0;
        if (h.segmentationUpdateMap) {
            for (int i = 0; i < 7; i++)
                h.treeProbs[i] = br.bit() ? static_cast<uint8_t>(br.bits(8)) : 255;
            h.segmentationTemporalUpdate = br.bit() != 0;
            if (h.segmentationTemporalUpdate) {
                for (int i = 0; i < 3; i++)
                    h.predProbs[i] = br.bit() ? static_cast<uint8_t>(br.bits(8)) : 255;
            }
        }
        h.segmentationUpdateData = br.bit() != 0;
        if (h.segmentationUpdateData) {
            h.segmentationAbsDelta = br.bit() != 0;
            for (int i = 0; i < 8; i++) {
                uint8_t mask = 0;
                if (br.bit()) {
                    mask |= 1u << 0;
                    h.featureData[i][0] = static_cast<int16_t>(readSignedInv(br, 8));
                } else {
                    h.featureData[i][0] = 0;
                }
                if (br.bit()) {
                    mask |= 1u << 1;
                    h.featureData[i][1] = static_cast<int16_t>(readSignedInv(br, 6));
                } else {
                    h.featureData[i][1] = 0;
                }
                if (br.bit()) {
                    mask |= 1u << 2;
                    h.featureData[i][2] = static_cast<int16_t>(br.bits(2));
                } else {
                    h.featureData[i][2] = 0;
                }
                if (br.bit())
                    mask |= 1u << 3;
                h.featureMask[i] = mask;
            }
        }
    } else {
        h.segmentationUpdateMap = false;
        h.segmentationTemporalUpdate = false;
        h.segmentationUpdateData = false;
    }

    // Tiling.
    const uint32_t sbCols = (h.width + 63u) / 64u;
    uint32_t minLog2 = 0;
    while (sbCols > (64u << minLog2))
        minLog2++;
    uint32_t maxLog2 = 0;
    while ((sbCols >> maxLog2) >= 4u)
        maxLog2++;
    maxLog2 = maxLog2 > 0 ? maxLog2 - 1u : 0u;
    h.log2TileCols = static_cast<uint8_t>(minLog2);
    while (maxLog2 > h.log2TileCols) {
        if (br.bit())
            h.log2TileCols++;
        else
            break;
    }
    h.log2TileRows = static_cast<uint8_t>(readDecode012(br));

    h.compressedHeaderSize = br.bits(16);
    h.uncompressedHeaderSize = static_cast<uint32_t>((br.bitOffset() + 7u) / 8u);
    if (br.overflowed())
        return out;
    if (static_cast<uint64_t>(h.uncompressedHeaderSize) + h.compressedHeaderSize > size)
        return out;
    if (h.width == 0 || h.height == 0 || h.width > kVp9MaxDim || h.height > kVp9MaxDim ||
        h.displayWidth == 0 || h.displayHeight == 0 || h.displayWidth > h.width ||
        h.displayHeight > h.height)
        return out;

    // Refresh reference slots on success.
    for (int i = 0; i < 8; i++) {
        if (h.refreshFrameFlags & (1u << i)) {
            refs_[i].valid = true;
            refs_[i].width = h.width;
            refs_[i].height = h.height;
            refs_[i].bitDepth = h.bitDepth;
        }
    }
    h.valid = true;
    last_ = h;
    out.ok = true;
    out.header = h;
    return out;
}

} // namespace phx_vcn
