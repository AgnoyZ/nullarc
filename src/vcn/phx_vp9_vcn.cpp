#include "phx_vp9_vcn.h"

#include <string.h>

namespace phx_vcn {

using namespace phx_vcn_msg;

namespace {

int32_t clampLevel(int32_t v) {
    if (v < 0)
        return 0;
    if (v > static_cast<int32_t>(kVp9MaxLoopFilter))
        return static_cast<int32_t>(kVp9MaxLoopFilter);
    return v;
}

uint32_t flag(uint32_t shift, bool value) {
    return value ? (1u << shift) : 0u;
}

} // namespace

bool buildVp9Message(const Vp9FrameHeader &h, uint8_t currPicIdx,
                     const uint8_t refFrameMap[kVp9NumRefFrames],
                     const uint8_t frameRefs[kVp9TotalRefsPerFrame],
                     Vp9OutputFormat outputFormat, MessageVp9 &msg, Vp9ProbsSegment &probs) {
    msg = MessageVp9{};
    memset(&probs.seg, 0, sizeof(probs.seg));
    if (!h.valid)
        return false;
    if ((h.profile != 0 && h.profile != 2) || (h.bitDepth != 8 && h.bitDepth != 10))
        return false;
    if (h.profile == 0 && h.bitDepth != 8)
        return false;
    if (h.profile == 2 && h.bitDepth != 10)
        return false;
    if (h.width == 0 || h.height == 0 || h.width > 8192u || h.height > 8192u)
        return false;
    if (h.log2TileCols > 6u || h.log2TileRows > 2u)
        return false;
    if (currPicIdx >= 16u)
        return false;

    uint32_t flags = 0;
    flags |= flag(kVp9HdrShowExistingShift, h.showExisting);
    flags |= flag(kVp9HdrFrameTypeShift, !h.keyFrame);
    flags |= flag(kVp9HdrErrorResilientShift, h.errorResilient);
    flags |= flag(kVp9HdrIntraOnlyShift, h.intraOnly);
    flags |= flag(kVp9HdrAllowHighPrecisionMvShift, h.allowHighPrecisionMv);
    flags |= flag(kVp9HdrRefreshFrameContextShift, h.refreshFrameContext);
    flags |= flag(kVp9HdrFrameParallelDecodingShift, h.frameParallelDecoding);
    flags |= flag(kVp9HdrSegmentationEnabledShift, h.segmentationEnabled);
    flags |= flag(kVp9HdrSegmentationUpdateMapShift, h.segmentationEnabled && h.segmentationUpdateMap);
    flags |= flag(kVp9HdrSegmentationTemporalUpdateShift, h.segmentationEnabled && h.segmentationUpdateMap && h.segmentationTemporalUpdate);
    flags |= flag(kVp9HdrSegmentationUpdateDataShift, h.segmentationEnabled && h.segmentationUpdateData);
    flags |= flag(kVp9HdrModeRefDeltaEnabledShift, h.modeRefDeltaEnabled);
    flags |= flag(kVp9HdrModeRefDeltaUpdateShift, h.modeRefDeltaEnabled && h.modeRefDeltaUpdate);
    flags |= flag(kVp9HdrUsePrevInFindMvRefsShift, h.usePrevFrameMvs);
    flags |= flag(kVp9HdrUseUncompressedHeaderShift, false);
    flags |= flag(kVp9HdrUseFrameSizeAsOffsetShift, h.uncompressedHeaderOffset != 0);
    msg.frameHeaderFlags = flags;

    msg.frameContextIdx = h.frameContextIdx;
    msg.resetFrameContext = h.resetFrameContext;
    msg.currPicIdx = currPicIdx;
    msg.interpFilter = h.interpFilter;
    msg.filterLevel = h.loopFilterLevel;
    msg.sharpnessLevel = h.sharpnessLevel;
    msg.baseQindex = h.baseQindex;
    msg.yDcDeltaQ = h.yDcDeltaQ;
    msg.uvAcDeltaQ = h.uvAcDeltaQ;
    msg.uvDcDeltaQ = h.uvDcDeltaQ;
    msg.log2TileCols = h.log2TileCols;
    msg.log2TileRows = h.log2TileRows;
    msg.chromaFormat = 1;
    msg.bitDepthLumaMinus8 = static_cast<uint8_t>(h.bitDepth - 8);
    msg.bitDepthChromaMinus8 = static_cast<uint8_t>(h.bitDepth - 8);
    msg.vp9FrameSize = h.uncompressedHeaderOffset;
    msg.compressedHeaderSize = h.compressedHeaderSize;
    msg.uncompressedHeaderSize = h.uncompressedHeaderSize;

    if (h.bitDepth == 10) {
        if (outputFormat == Vp9OutputFormat::P010) {
            msg.p010Mode = 1;
            msg.msbMode = 1;
        } else {
            msg.luma10to8 = kDitheringRandom;
            msg.chroma10to8 = kDitheringRandom;
        }
    }

    const int32_t scale = 1 << (h.loopFilterLevel >> 5);
    for (uint32_t seg = 0; seg < kVp9MaxSegments; seg++) {
        int32_t baseLevel = h.loopFilterLevel;
        if (h.segmentationEnabled && (h.featureMask[seg] & (1u << kVp9SegLvlAltLf))) {
            int32_t data = h.featureData[seg][kVp9SegLvlAltLf];
            if (!h.segmentationAbsDelta)
                data += baseLevel;
            baseLevel = clampLevel(data);
        }
        if (!h.modeRefDeltaEnabled) {
            msg.lfAdjLevel[seg][0][0] = static_cast<uint8_t>(baseLevel);
        } else {
            const int32_t intra = baseLevel + h.loopFilterRefDeltas[0] * scale;
            msg.lfAdjLevel[seg][0][0] = static_cast<uint8_t>(clampLevel(intra));
        }
        for (uint32_t refType = 1; refType < 4; refType++) {
            for (uint32_t modeType = 0; modeType < 2; modeType++) {
                if (!h.modeRefDeltaEnabled) {
                    msg.lfAdjLevel[seg][refType][modeType] = static_cast<uint8_t>(baseLevel);
                } else {
                    const int32_t inter = baseLevel +
                        (h.loopFilterRefDeltas[refType] + h.loopFilterModeDeltas[modeType]) * scale;
                    msg.lfAdjLevel[seg][refType][modeType] =
                        static_cast<uint8_t>(clampLevel(inter));
                }
            }
        }
    }

    for (uint32_t i = 0; i < kVp9NumRefFrames; i++)
        msg.refFrameMap[i] = refFrameMap ? refFrameMap[i] : 0x7fu;
    for (uint32_t i = 0; i < kVp9TotalRefsPerFrame; i++) {
        msg.frameRefs[i] = frameRefs ? frameRefs[i] : 0x7fu;
        msg.refFrameSignBias[i] = h.refFrameSignBias[i];
    }
    msg.frameToShow = h.frameToShow;

    if (h.segmentationEnabled) {
        for (uint32_t i = 0; i < kVp9MaxSegments; i++) {
            const uint32_t d0 = static_cast<uint16_t>(h.featureData[i][0]) & 0xFFFFu;
            const uint32_t d1 = static_cast<uint8_t>(h.featureData[i][1]) & 0xFFu;
            const uint32_t d2 = static_cast<uint8_t>(h.featureData[i][2]) & 0xFu;
            const uint32_t d3 = static_cast<uint8_t>(h.featureData[i][3]) & 0xFu;
            probs.seg.featureData[i] = d0 | (d1 << 16) | (d2 << 24) | (d3 << 28);
            probs.seg.featureMask[i] = h.featureMask[i];
        }
        memcpy(probs.seg.treeProbs, h.treeProbs, sizeof(probs.seg.treeProbs));
        memcpy(probs.seg.predProbs, h.predProbs, sizeof(probs.seg.predProbs));
        probs.seg.absDelta = h.segmentationAbsDelta ? 1u : 0u;
    }
    return true;
}

} // namespace phx_vcn
