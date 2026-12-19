//
//  phx_vp9_parser.h — minimal, bounded VP9 frame-header parser (VP9 bitstream spec 6.2).
//
//  Supports Profiles 0 (8-bit 4:2:0) and 2 (10-bit 4:2:0), key/inter/intra-only and
//  show_existing frames.  It parses the complete uncompressed header into a Vp9FrameHeader and
//  keeps the eight reference-frame metadata slots needed to resolve reference frame sizes and
//  availability for inter frames.  Pure CPU, no allocation during parsing.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace phx_vcn {

struct Vp9FrameHeader {
    bool valid = false;
    bool showExisting = false;
    bool keyFrame = false;
    bool showFrame = true;
    bool invisible = false;
    bool errorResilient = false;
    bool intraOnly = false;
    bool usePrevFrameMvs = false;
    bool allowHighPrecisionMv = false;
    bool refreshFrameContext = false;
    bool frameParallelDecoding = false;
    bool segmentationEnabled = false;
    bool segmentationUpdateMap = false;
    bool segmentationTemporalUpdate = false;
    bool segmentationUpdateData = false;
    bool segmentationAbsDelta = false;
    bool modeRefDeltaEnabled = false;
    bool modeRefDeltaUpdate = false;
    bool lossless = false;
    bool reservedBitSet = false;

    uint8_t profile = 0;
    uint8_t bitDepth = 8;
    uint8_t chromaFormat = 1;       // 1 = 4:2:0
    uint8_t colorSpace = 0;
    bool fullRange = false;
    uint8_t subsamplingX = 1;
    uint8_t subsamplingY = 1;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;

    uint8_t refreshFrameFlags = 0;
    uint8_t frameToShow = 0;
    uint8_t resetFrameContext = 0;
    uint8_t frameContextIdx = 0;
    uint8_t refFrameIdx[3] = {0, 0, 0};
    uint8_t refFrameSignBias[3] = {0, 0, 0};
    uint8_t interpFilter = 0;

    uint8_t loopFilterLevel = 0;
    uint8_t sharpnessLevel = 0;
    int8_t loopFilterRefDeltas[4] = {1, 0, -1, -1};
    int8_t loopFilterModeDeltas[2] = {0, 0};

    uint8_t baseQindex = 0;
    int8_t yDcDeltaQ = 0;
    int8_t uvDcDeltaQ = 0;
    int8_t uvAcDeltaQ = 0;

    // Segmentation state, kept across frames when update_data/update_map are clear.
    uint8_t treeProbs[7] = {255, 255, 255, 255, 255, 255, 255};
    uint8_t predProbs[3] = {255, 255, 255};
    int16_t featureData[8][4] = {};
    uint8_t featureMask[8] = {};

    uint8_t log2TileCols = 0;
    uint8_t log2TileRows = 0;

    uint32_t compressedHeaderSize = 0;
    uint32_t uncompressedHeaderSize = 0;
    uint32_t uncompressedHeaderOffset = 0;

    struct RefState {
        bool valid = false;
        uint32_t width = 0;
        uint32_t height = 0;
        uint8_t bitDepth = 8;
    } refs[8];
};

class Vp9Parser {
public:
    struct Result {
        bool ok = false;
        Vp9FrameHeader header{};
    };

    // Parse one complete VP9 frame starting at data[0] (uncompressed header, compressed header and
    // tile data).  Only the uncompressed header is consumed.  On success internal reference state
    // is refreshed according to refresh_frame_flags.
    Result parseFrame(const uint8_t *data, size_t size);

    const Vp9FrameHeader &lastHeader() const { return last_; }
    const Vp9FrameHeader::RefState *refState() const { return refs_; }
    void reset();

private:
    Vp9FrameHeader last_{};
    Vp9FrameHeader::RefState refs_[8]{};
};

// True for VP9 sync code (0x49 0x83 0x42) parsed from three bytes.
bool isVp9SyncCode(uint32_t value);

// One frame inside a VP9 Annex B superframe (up to 8 frames per superframe).
struct Vp9SuperframeSlice {
    size_t offset = 0;
    size_t size = 0;
};

// Parses a VP9 sample into 1..8 individual frame slices per VP9 Annex B superframe syntax.
// If the sample does not carry a valid superframe marker (0xC0..0xDF), returns 1 slice covering
// the entire input. If the trailing byte carries the 0b110xxxxx superframe marker, validates the
// matching leading marker, frame count (1..8), frame-size byte width (1..4), non-zero slice sizes,
// and exact total byte accounting; returns false on any malformed or truncated superframe index.
bool parseVp9SuperframeIndex(const uint8_t *data, size_t size, Vp9SuperframeSlice slicesOut[8],
                             uint32_t &sliceCountOut);

} // namespace phx_vcn
