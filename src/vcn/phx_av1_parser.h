//
//  phx_av1_parser.h — bounded AV1 OBU / sequence-header / frame-header parser.
//
//  Covers AV1 Main profile (Profile 0), 8/10-bit 4:2:0 streams, OBU headers and LEB128 sizes,
//  sequence headers, uncompressed frame headers (key, inter, intra-only, switch, show_existing),
//  tile info, quantization, segmentation, loop filter, CDEF, loop restoration, film grain and
//  tile-group / frame OBU payloads.  Global-motion warped parameters are parsed for the identity
//  case; non-identity global motion is rejected explicitly (no silent mis-parse).
//
//  Pure CPU and bounded by the input buffer; no heap allocation while parsing a header.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace phx_vcn {

struct Av1SequenceHeader {
    bool valid = false;
    uint8_t profile = 0;
    bool stillPicture = false;
    bool reducedStillPictureHeader = false;
    bool timingInfoPresent = false;
    bool decoderModelInfoPresent = false;
    bool initialDisplayDelayPresent = false;
    bool equalPictureInterval = false;
    uint8_t bufferDelayLengthMinus1 = 0;
    uint8_t bufferRemovalTimeLengthMinus1 = 0;
    uint8_t framePresentationTimeLengthMinus1 = 0;
    uint8_t operatingPointsCntMinus1 = 0;
    uint16_t operatingPointIdc[32] = {};
    uint8_t seqLevelIdx[32] = {};
    bool decoderModelPresentForThisOp[32] = {};
    bool initialDisplayDelayPresentForThisOp[32] = {};
    uint8_t initialDisplayDelayMinus1[32] = {};

    uint8_t frameWidthBitsMinus1 = 0;
    uint8_t frameHeightBitsMinus1 = 0;
    uint32_t maxFrameWidth = 0;
    uint32_t maxFrameHeight = 0;
    bool frameIdNumbersPresent = false;
    uint8_t deltaFrameIdLengthMinus2 = 0;
    uint8_t additionalFrameIdLengthMinus1 = 0;
    bool use128x128Superblock = false;
    bool enableFilterIntra = false;
    bool enableIntraEdgeFilter = false;
    bool enableInterintraCompound = false;
    bool enableMaskedCompound = false;
    bool enableWarpedMotion = false;
    bool enableDualFilter = false;
    bool enableOrderHint = false;
    bool enableJntComp = false;
    bool enableRefFrameMvs = false;
    uint8_t seqForceScreenContentTools = 0;   // 2 = SELECT
    uint8_t seqForceIntegerMv = 2;            // 2 = SELECT
    uint8_t orderHintBits = 0;

    bool enableSuperres = false;
    bool enableCdef = false;
    bool enableRestoration = false;

    bool highBitdepth = false;
    bool twelveBit = false;
    bool monoChrome = false;
    bool colorDescriptionPresent = false;
    uint8_t colorPrimaries = 2;
    uint8_t transferCharacteristics = 2;
    uint8_t matrixCoefficients = 2;
    bool colorRange = false;
    bool subsamplingX = true;
    bool subsamplingY = true;
    uint8_t chromaSamplePosition = 0;
    bool separateUvDeltaQ = false;
    uint8_t bitDepth = 8;
    uint8_t numPlanes = 3;
    bool filmGrainParamsPresent = false;
};

struct Av1FilmGrain {
    bool applyGrain = false;
    uint16_t grainSeed = 0;
    bool updateGrain = false;
    uint8_t filmGrainParamsRefIdx = 0;
    uint8_t numYPoints = 0;
    uint8_t scalingPointsY[14][2] = {};
    uint8_t numCbPoints = 0;
    uint8_t scalingPointsCb[10][2] = {};
    uint8_t numCrPoints = 0;
    uint8_t scalingPointsCr[10][2] = {};
    bool chromaScalingFromLuma = false;
    uint8_t grainScalingMinus8 = 0;
    uint8_t arCoeffLag = 0;
    int16_t arCoeffsYPlus128[24] = {};
    int16_t arCoeffsCbPlus128[25] = {};
    int16_t arCoeffsCrPlus128[25] = {};
    uint8_t arCoeffShiftMinus6 = 0;
    uint8_t grainScaleShift = 0;
    uint8_t cbMult = 0;
    uint8_t cbLumaMult = 0;
    uint16_t cbOffset = 0;
    uint8_t crMult = 0;
    uint8_t crLumaMult = 0;
    uint16_t crOffset = 0;
    bool overlapFlag = false;
    bool clipToRestrictedRange = false;
};

struct Av1FrameHeader {
    bool valid = false;
    bool showExisting = false;
    uint8_t frameToShowMapIdx = 0;

    uint8_t frameType = 0;      // 0 KEY, 1 INTER, 2 INTRA_ONLY, 3 SWITCH
    bool showFrame = false;
    bool showableFrame = false;
    bool errorResilient = false;
    bool disableCdfUpdate = false;
    bool allowScreenContentTools = false;
    bool forceIntegerMv = false;
    bool frameSizeOverride = false;
    bool allowIntrabc = false;

    uint32_t currentFrameId = 0;
    uint8_t orderHint = 0;
    uint8_t primaryRefFrame = 7;
    uint8_t refreshFrameFlags = 0;

    uint32_t upscaledWidth = 0;
    uint32_t frameWidth = 0;    // after superres downscale
    uint32_t frameHeight = 0;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint8_t superresDenom = 8;
    bool useSuperres = false;

    uint8_t refFrameIdx[7] = {};
    uint8_t refFrameSignBias[7] = {};
    uint8_t frameRefsShortSignaling = 0;
    uint8_t lastFrameIdx = 0;
    uint8_t goldenFrameIdx = 0;

    bool allowHighPrecisionMv = false;
    uint8_t interpolationFilter = 0;
    bool isMotionModeSwitchable = false;
    bool useRefFrameMvs = false;
    bool disableFrameEndUpdateCdf = false;

    // Tile info.
    uint8_t tileCols = 1;
    uint8_t tileRows = 1;
    uint8_t tileColsLog2 = 0;
    uint8_t tileRowsLog2 = 0;
    bool uniformTileSpacing = true;
    uint32_t tileColStarts[65] = {};
    uint32_t tileRowStarts[65] = {};
    uint16_t contextUpdateTileId = 0;
    uint8_t tileSizeBytes = 0xff;
    uint32_t tileOffsets[256] = {};
    uint32_t tileSizes[256] = {};
    uint32_t tileDataOffset = 0;
    uint32_t tileDataSize = 0;
    uint32_t nextTileIdx = 0;

    // Quantization.
    uint8_t baseQIdx = 0;
    int8_t deltaQYDc = 0;
    int8_t deltaQUDc = 0;
    int8_t deltaQUAc = 0;
    int8_t deltaQVDc = 0;
    int8_t deltaQVAc = 0;
    bool usingQmatrix = false;
    uint8_t qmY = 0xff;
    uint8_t qmU = 0xff;
    uint8_t qmV = 0xff;

    // Segmentation.
    bool segmentationEnabled = false;
    bool segmentationUpdateMap = false;
    bool segmentationTemporalUpdate = false;
    bool segmentationUpdateData = false;
    bool featureEnabled[8][8] = {};
    int32_t featureValue[8][8] = {};
    uint8_t featureMask[8] = {};

    bool deltaQPresent = false;
    uint8_t deltaQRes = 0;   // raw exponent (0..3), message stores 1<<exp
    bool deltaLfPresent = false;
    uint8_t deltaLfRes = 0;
    bool deltaLfMulti = false;

    // Loop filter.
    uint8_t loopFilterLevel[4] = {};
    uint8_t loopFilterSharpness = 0;
    bool loopFilterDeltaEnabled = false;
    bool loopFilterDeltaUpdate = false;
    int8_t loopFilterRefDeltas[8] = {1, 0, 0, 0, -1, 0, -1, -1};
    int8_t loopFilterModeDeltas[2] = {0, 0};

    // CDEF.
    uint8_t cdefDampingMinus3 = 0;
    uint8_t cdefBits = 0;
    uint8_t cdefYPriStrength[8] = {};
    uint8_t cdefYSecStrength[8] = {};
    uint8_t cdefUvPriStrength[8] = {};
    uint8_t cdefUvSecStrength[8] = {};

    // Loop restoration.
    uint8_t frameRestorationType[3] = {};
    uint8_t lrUnitShift = 0;
    uint8_t lrUvShift = 0;
    uint8_t log2RestorationSizeMinus5[3] = {};

    uint8_t txMode = 0;          // 0 ONLY_4X4, 1 LARGEST, 2 SELECT
    bool referenceSelect = false;
    bool skipModePresent = false;
    bool allowWarpedMotion = false;
    bool reducedTxSet = false;

    uint8_t gmType[8] = {};
    int32_t gmParams[8][6] = {};

    Av1FilmGrain filmGrain{};

    bool codedLossless = false;
    bool allLossless = false;
    uint32_t uncompressedHeaderSize = 0;   // bytes consumed by the frame header syntax
    uint32_t headerBitSize = 0;
};

class Av1Parser {
public:
    struct Result {
        bool ok = false;
        bool hasFrame = false;       // a complete frame header (and tile data when not show_existing)
        bool needsTileGroup = false; // header OBU parsed, waiting for a later tile-group OBU
        Av1FrameHeader header{};
    };

    struct TileListHeader {
        bool valid = false;
        uint8_t outputFrameWidthInTilesMinus1 = 0;
        uint8_t outputFrameHeightInTilesMinus1 = 0;
        uint16_t tileCountMinus1 = 0;
    };

    // Parses the OBUs in one temporal unit / sample.  The sequence header and frame header OBUs
    // are consumed and update internal state; tile-group OBUs complete the pending frame.
    Result parseSample(const uint8_t *data, size_t size);

    const Av1SequenceHeader &sequenceHeader() const { return seq_; }
    const TileListHeader &lastTileList() const { return tileList_; }

    struct RefState {
        bool valid = false;
        uint8_t frameType = 0;
        uint32_t upscaledWidth = 0;
        uint32_t frameWidth = 0;
        uint32_t frameHeight = 0;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        uint8_t bitDepth = 8;
        uint8_t orderHint = 0;
        uint32_t frameId = 0;
        int8_t loopFilterRefDeltas[8] = {1, 0, 0, 0, -1, 0, -1, -1};
        int8_t loopFilterModeDeltas[2] = {0, 0};
        uint8_t featureEnabled[8][8] = {};
        int32_t featureValue[8][8] = {};
    };
    const RefState *refs() const { return refs_; }

    void reset();

private:
    Result parseFrameHeaderPayload(const uint8_t *payload, size_t payloadSize,
                                   uint32_t payloadAbsOffset, bool frameObu,
                                   uint8_t temporalId, uint8_t spatialId);
    Result parseTileGroupPayload(const uint8_t *payload, size_t payloadSize, uint32_t absOffset);
    bool parseSequenceHeader(const uint8_t *payload, size_t payloadSize);
    bool finishFrame(const Av1FrameHeader &header, RefState *refs);
    bool updateRefsAndCommit(const Av1FrameHeader &header);

    Av1SequenceHeader seq_{};
    RefState refs_[8]{};
    Av1FrameHeader pending_{};
    bool pendingValid_ = false;
    uint8_t pendingTemporalId_ = 0;
    uint8_t pendingSpatialId_ = 0;
    TileListHeader tileList_{};
};

// True when an OBU header byte carries a valid forbidden=0 reserved=0 and known type <=15.
bool av1IsKnownObuType(uint8_t type);

} // namespace phx_vcn
