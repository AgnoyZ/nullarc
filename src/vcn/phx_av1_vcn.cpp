#include "phx_av1_vcn.h"

#include <string.h>

#include "phx_av1_probs.h"

namespace phx_vcn {

using namespace phx_vcn_msg;

namespace {

uint32_t flag(uint32_t shift, bool value) {
    return value ? (1u << shift) : 0u;
}

int32_t clamp255(int32_t v) {
    if (v < 0)
        return 0;
    if (v > 255)
        return 255;
    return v;
}

} // namespace

bool buildAv1Message(const Av1SequenceHeader &seq, const Av1FrameHeader &h,
                     uint8_t currPicIdx, const uint8_t refFrameMap[kAv1NumRefFrames],
                     Av1OutputFormat outputFormat, uint32_t av1Version, MessageAv1 &msg,
                     Av1SegmentFg &segFg) {
    msg = MessageAv1{};
    memset(&segFg, 0, sizeof(segFg));
    if (!seq.valid || !h.valid)
        return false;
    if (seq.profile != 0 || seq.monoChrome || !seq.subsamplingX || !seq.subsamplingY)
        return false;
    if (seq.bitDepth != 8 && seq.bitDepth != 10)
        return false;
    if (h.frameWidth == 0 || h.frameHeight == 0 || h.upscaledWidth == 0 ||
        h.upscaledWidth > seq.maxFrameWidth || h.frameHeight > seq.maxFrameHeight ||
        seq.maxFrameWidth > 8192u || seq.maxFrameHeight > 8192u)
        return false;
    if (h.tileCols == 0 || h.tileRows == 0 ||
        h.tileCols > kAv1MaxTileCols || h.tileRows > kAv1MaxTileRows ||
        static_cast<uint32_t>(h.tileCols) * h.tileRows > kAv1MaxNumTiles)
        return false;
    if (av1Version != kAv1Ver0 && av1Version != kAv1Ver1 && av1Version != kAv1Ver2)
        return false;
    for (uint32_t i = 0; i < kAv1TotalRefsPerFrame; i++) {
        if (h.refFrameIdx[i] >= kAv1NumRefFrames)
            return false;
    }

    const bool orderHint = seq.enableOrderHint && seq.orderHintBits > 0;
    const bool refreshFrameUpdate = h.refreshFrameFlags != 0;

    uint32_t flags = 0;
    flags |= flag(kAv1HdrShowFrameShift, h.showFrame);
    flags |= flag(kAv1HdrDisableCdfUpdateShift, h.disableCdfUpdate);
    flags |= flag(kAv1HdrRefreshFrameContextShift, !h.disableFrameEndUpdateCdf);
    flags |= flag(kAv1HdrIntraOnlyShift, h.frameType == 2);
    flags |= flag(kAv1HdrAllowIntrabcShift, h.allowIntrabc);
    flags |= flag(kAv1HdrAllowHighPrecisionMvShift, h.allowHighPrecisionMv);
    flags |= flag(kAv1HdrMonochromeShift, seq.monoChrome);
    flags |= flag(kAv1HdrSkipModeFlagShift, h.skipModePresent);
    flags |= flag(kAv1HdrUsingQmatrixShift, h.usingQmatrix && h.qmY != 0xff);
    flags |= flag(kAv1HdrEnableFilterIntraShift, seq.enableFilterIntra);
    flags |= flag(kAv1HdrEnableIntraEdgeFilterShift, seq.enableIntraEdgeFilter);
    flags |= flag(kAv1HdrEnableInterintraCompoundShift, seq.enableInterintraCompound);
    flags |= flag(kAv1HdrEnableMaskedCompoundShift, seq.enableMaskedCompound);
    flags |= flag(kAv1HdrAllowWarpedMotionShift, h.allowWarpedMotion);
    flags |= flag(kAv1HdrEnableDualFilterShift, seq.enableDualFilter);
    flags |= flag(kAv1HdrEnableOrderHintShift, orderHint);
    flags |= flag(kAv1HdrEnableJntCompShift, seq.enableJntComp);
    flags |= flag(kAv1HdrAllowRefFrameMvsShift, h.useRefFrameMvs);
    flags |= flag(kAv1HdrAllowScreenContentToolsShift, h.allowScreenContentTools);
    flags |= flag(kAv1HdrCurFrameForceIntegerMvShift, h.forceIntegerMv);
    flags |= flag(kAv1HdrModeRefDeltaEnabledShift, h.loopFilterDeltaEnabled);
    flags |= flag(kAv1HdrModeRefDeltaUpdateShift, h.loopFilterDeltaUpdate);
    flags |= flag(kAv1HdrDeltaQPresentShift, h.deltaQPresent);
    flags |= flag(kAv1HdrDeltaLfPresentShift, h.deltaLfPresent);
    flags |= flag(kAv1HdrReducedTxSetShift, h.reducedTxSet);
    flags |= flag(kAv1HdrSegmentationEnabledShift, h.segmentationEnabled);
    flags |= flag(kAv1HdrSegmentationUpdateMapShift, h.segmentationEnabled && h.segmentationUpdateMap);
    flags |= flag(kAv1HdrSegmentationTemporalUpdateShift,
                  h.segmentationEnabled && h.segmentationUpdateMap && h.segmentationTemporalUpdate);
    flags |= flag(kAv1HdrDeltaLfMultiShift, h.deltaLfMulti);
    flags |= flag(kAv1HdrSwitchableSkipModeShift, h.isMotionModeSwitchable);
    flags |= flag(kAv1HdrSkipReferenceUpdateShift, !refreshFrameUpdate);
    flags |= flag(kAv1HdrDisableRefFrameMvsShift, !seq.enableRefFrameMvs);
    msg.frameHeaderFlags = flags;

    msg.currentFrameId = h.currentFrameId;
    msg.frameOffset = h.orderHint;
    msg.profile = seq.profile;
    msg.isAnnexb = 0;
    msg.frameType = h.frameType;
    msg.primaryRefFrame = h.primaryRefFrame;
    msg.currPicIdx = currPicIdx;
    msg.sbSize = seq.use128x128Superblock ? 1u : 0u;
    msg.interpFilter = h.interpolationFilter;
    msg.filterLevel[0] = h.loopFilterLevel[0];
    msg.filterLevel[1] = h.loopFilterLevel[1];
    msg.filterLevelU = h.loopFilterLevel[2];
    msg.filterLevelV = h.loopFilterLevel[3];
    msg.sharpnessLevel = h.loopFilterSharpness;
    memcpy(msg.refDeltas, h.loopFilterRefDeltas, sizeof(msg.refDeltas));
    msg.modeDeltas[0] = h.loopFilterModeDeltas[0];
    msg.modeDeltas[1] = h.loopFilterModeDeltas[1];
    msg.baseQindex = h.baseQIdx;
    msg.yDcDeltaQ = h.deltaQYDc;
    msg.uDcDeltaQ = h.deltaQUDc;
    msg.vDcDeltaQ = h.deltaQVDc;
    msg.uAcDeltaQ = h.deltaQUAc;
    msg.vAcDeltaQ = h.deltaQVAc;
    msg.qmY = static_cast<int8_t>(h.qmY);
    msg.qmU = static_cast<int8_t>(h.qmU);
    msg.qmV = static_cast<int8_t>(h.qmV);
    msg.deltaQRes = static_cast<int8_t>(1 << h.deltaQRes);
    msg.deltaLfRes = static_cast<int8_t>(1 << h.deltaLfRes);
    msg.tileCols = h.tileCols;
    msg.tileRows = h.tileRows;
    msg.txMode = h.txMode;
    msg.referenceMode = h.referenceSelect ? 2u : 0u;
    msg.chromaFormat = seq.monoChrome ? 0u : 1u;
    msg.tileSizeBytes = 0xff;
    msg.contextUpdateTileId = h.contextUpdateTileId;
    msg.maxWidth = seq.maxFrameWidth;
    msg.maxHeight = seq.maxFrameHeight;
    msg.width = h.frameWidth;
    msg.height = h.frameHeight;
    msg.superresUpscaledWidth = h.upscaledWidth;
    msg.superresScaleDenominator = h.superresDenom;
    msg.orderHintBits = orderHint ? seq.orderHintBits : 0;
    msg.bitDepthLumaMinus8 = static_cast<uint8_t>(seq.bitDepth - 8);
    msg.bitDepthChromaMinus8 = static_cast<uint8_t>(seq.bitDepth - 8);
    msg.codedLossless = h.codedLossless ? 1u : 0u;
    msg.uncompressedHeaderSize = h.uncompressedHeaderSize;

    if (seq.bitDepth > 8) {
        if (outputFormat == Av1OutputFormat::P010) {
            msg.p010Mode = 1;
            msg.msbMode = 1;
        } else {
            msg.luma10to8 = kDitheringRandom;
            msg.chroma10to8 = kDitheringRandom;
        }
    }

    for (uint32_t i = 0; i < kAv1MaxTileCols + 1; i++)
        msg.tileColStartSb[i] = h.tileColStarts[i];
    for (uint32_t i = 0; i < kAv1MaxTileRows + 1; i++)
        msg.tileRowStartSb[i] = h.tileRowStarts[i];

    for (uint32_t i = 0; i < kAv1NumRefFrames; i++) {
        msg.refFrameMap[i] = refFrameMap ? refFrameMap[i] : 0x7fu;
        msg.refFrameOffset[i] = 0;
        msg.globalMotion[i].wmtype = h.gmType[i];
        for (uint32_t j = 0; j < 6; j++)
            msg.globalMotion[i].wmmat[j] = h.gmParams[i][j];
    }
    for (uint32_t i = 0; i < kAv1TotalRefsPerFrame; i++) {
        const uint8_t slot = h.refFrameIdx[i];
        msg.frameRefs[i] = refFrameMap ? refFrameMap[slot] : slot;
        msg.refFrameSignBias[i] = h.refFrameSignBias[i];
    }

    for (uint32_t i = 0; i < kAv1MaxSegments; i++) {
        int32_t qindex = h.baseQIdx;
        if (h.featureEnabled[i][0]) {
            qindex = clamp255(static_cast<int32_t>(h.baseQIdx) + h.featureValue[i][0]);
        }
        const int32_t useQ = h.segmentationEnabled ? qindex : static_cast<int32_t>(h.baseQIdx);
        const bool lossless = useQ == 0 && h.deltaQYDc == 0 && h.deltaQUDc == 0 &&
                              h.deltaQVDc == 0 && h.deltaQUAc == 0 && h.deltaQVAc == 0;
        if (lossless)
            msg.segLosslessFlag |= static_cast<uint8_t>(1u << i);
        msg.featureMask[i] = h.featureMask[i];
        for (uint32_t j = 0; j < kAv1SegLvlMax; j++) {
            msg.featureData[i][j] = h.featureValue[i][j];
            if (h.featureMask[i] & (1u << j)) {
                msg.lastActiveSegid = static_cast<uint8_t>(i);
                if (j >= 5)
                    msg.preskipSegid = 1;
            }
        }
    }

    msg.cdefDamping = static_cast<uint8_t>(h.cdefDampingMinus3 + 3u);
    msg.cdefBits = h.cdefBits;
    for (uint32_t i = 0; i < kAv1MaxCdefStrengths; i++) {
        msg.cdefStrengths[i] = static_cast<uint16_t>(
            (h.cdefYPriStrength[i] << 2) | (h.cdefYSecStrength[i] & 0x3u));
        msg.cdefUvStrengths[i] = static_cast<uint16_t>(
            (h.cdefUvPriStrength[i] << 2) | (h.cdefUvSecStrength[i] & 0x3u));
    }

    for (uint32_t i = 0; i < 3; i++) {
        msg.frameRestorationType[i] = h.frameRestorationType[i];
        msg.log2RestorationUnitSizeMinus5[i] = h.log2RestorationSizeMinus5[i];
    }

    for (uint32_t i = 0; i < kAv1MaxNumTiles; i++) {
        msg.tileInfo[i].offset = h.tileOffsets[i];
        msg.tileInfo[i].size = h.tileSizes[i];
    }

    if (h.filmGrain.applyGrain) {
        const Av1FilmGrain &src = h.filmGrain;
        FilmGrainParams &fg = msg.filmGrain;
        fg.applyGrain = 1;
        fg.randomSeed = src.grainSeed;
        fg.grainScaleShift = src.grainScaleShift;
        fg.scalingShift = static_cast<uint8_t>(src.grainScalingMinus8 + 8u);
        fg.chromaScalingFromLuma = src.chromaScalingFromLuma ? 1u : 0u;
        fg.numYPoints = src.numYPoints > 14 ? 14u : src.numYPoints;
        fg.numCbPoints = src.numCbPoints > 10 ? 10u : src.numCbPoints;
        fg.numCrPoints = src.numCrPoints > 10 ? 10u : src.numCrPoints;
        fg.cbMult = src.cbMult;
        fg.cbLumaMult = src.cbLumaMult;
        fg.cbOffset = src.cbOffset;
        fg.crMult = src.crMult;
        fg.crLumaMult = src.crLumaMult;
        fg.crOffset = src.crOffset;
        fg.bitDepthMinus8 = static_cast<uint8_t>(seq.bitDepth - 8);
        for (uint32_t i = 0; i < fg.numYPoints; i++) {
            if (i > 0 && src.scalingPointsY[i][0] <= src.scalingPointsY[i - 1][0])
                return false;
            fg.scalingPointsY[i][0] = src.scalingPointsY[i][0];
            fg.scalingPointsY[i][1] = src.scalingPointsY[i][1];
        }
        for (uint32_t i = 0; i < fg.numCbPoints; i++) {
            if (i > 0 && src.scalingPointsCb[i][0] <= src.scalingPointsCb[i - 1][0])
                return false;
            fg.scalingPointsCb[i][0] = src.scalingPointsCb[i][0];
            fg.scalingPointsCb[i][1] = src.scalingPointsCb[i][1];
        }
        for (uint32_t i = 0; i < fg.numCrPoints; i++) {
            if (i > 0 && src.scalingPointsCr[i][0] <= src.scalingPointsCr[i - 1][0])
                return false;
            fg.scalingPointsCr[i][0] = src.scalingPointsCr[i][0];
            fg.scalingPointsCr[i][1] = src.scalingPointsCr[i][1];
        }
        fg.arCoeffLag = src.arCoeffLag > 3 ? 3u : src.arCoeffLag;
        fg.arCoeffShift = static_cast<uint8_t>(src.arCoeffShiftMinus6 + 6u);
        for (uint32_t i = 0; i < 24; i++)
            fg.arCoeffsY[i] = static_cast<int8_t>(src.arCoeffsYPlus128[i] - 128);
        for (uint32_t i = 0; i < 25; i++) {
            fg.arCoeffsCb[i] = static_cast<int8_t>(src.arCoeffsCbPlus128[i] - 128);
            fg.arCoeffsCr[i] = static_cast<int8_t>(src.arCoeffsCrPlus128[i] - 128);
        }
        fg.clipToRestrictedRange = src.clipToRestrictedRange ? 1u : 0u;
        fg.overlapFlag = src.overlapFlag ? 1u : 0u;
        initAv1FilmGrainBuffer(av1Version, fg, segFg.fgBuf);
    }

    int16_t featureData16[8][8];
    for (uint32_t i = 0; i < 8; i++) {
        for (uint32_t j = 0; j < 8; j++)
            featureData16[i][j] = static_cast<int16_t>(h.featureValue[i][j]);
    }
    memcpy(segFg.seg.featureData, featureData16, sizeof(featureData16));
    memcpy(segFg.seg.featureMask, h.featureMask, sizeof(segFg.seg.featureMask));
    return true;
}

} // namespace phx_vcn
