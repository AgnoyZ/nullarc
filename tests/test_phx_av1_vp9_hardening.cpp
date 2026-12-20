// SPDX-License-Identifier: MIT
//
//  test_phx_av1_vp9_hardening.cpp — ASan/UBSan hardening tests for VCN 4.0.2 AV1 & VP9 decode.
//
//  Pure offline CPU tests over synthetic bitstreams and FakeKernel (zero live GPU/VCN hardware
//  submissions). Covers:
//    1. AV1 4K (3840x2160 & 4096x2160) 8-bit NV12 & 10-bit P010 parsing, VCN 4.0.2 message
//       packing, DPB stride/height alignment, dynamic GPUVM BO budget, and full end-to-end
//       PhxBringupVcnTransport dynamic GPUVM decode with >32 MiB session BO chunked selector-131
//       transfer and BO drain=0 verification.
//    2. AV1 9-frame DPB rotation (8 distinct live refs + 9th decode target), multi-tile OBU_FRAME
//       and split OBU_TILE_GROUP parsing, frame_size_override + superres, CDEF/LR/film-grain.
//    3. AV1 malformed/fuzzed/unsupported rejection (Profile 1/2, 12-bit, monochrome, 4:2:2/4:4:4,
//       oversized/zero dims, truncated OBUs/tiles, out-of-order tile groups, non-monotonic film
//       grain points, missing ref slots, frame_id shift edge cases, deterministic byte fuzzing).
//    4. VP9 Profile 0 (8-bit NV12) & Profile 2 (10-bit P010) 4K (3840x2160 & 4096x2160), Profile 2
//       inter-frame bit-depth inheritance, Annex B superframe index parsing & end-to-end decoder
//       unwrapping (hidden alt-ref + visible show_existing with PTS preservation), 9-frame DPB
//       rotation, signed 9-bit ALT_Q segmentation packing (-200 / +200), and full end-to-end
//       PhxBringupVcnTransport dynamic GPUVM decode with BO drain=0 verification.
//    5. VP9 malformed/fuzzed/unsupported rejection (Profile 1/3, 12-bit, RGB color space, missing
//       or mismatched-bit-depth reference, >8192 dims, compressedHeaderSize overflow, malformed
//       superframe indices, deterministic byte fuzzing).
//    6. av1C / vpcC extradata parsing, VideoToolbox routing & PixelBufferPlan alignment, and
//       coherent-128 MiB vs dynamic GPUVM budget gating.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "amd/phx_vcn_msg.h"
#include "fixtures/av1/av1_keyframes_1080p.inc"
#include "phx_vcn_fake_kernel.h"
#include "vcn/phx_av1_decoder.h"
#include "vcn/phx_av1_parser.h"
#include "vcn/phx_av1_probs.h"
#include "vcn/phx_av1_vcn.h"
#include "vcn/phx_hevc_vcn.h"
#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_gpuvm_budget.h"
#include "vcn/phx_vcn_session.h"
#include "vcn/phx_vcn_userclient_transport.h"
#include "vcn/phx_vp9_decoder.h"
#include "vcn/phx_vp9_parser.h"
#include "vcn/phx_vp9_probs.h"
#include "vcn/phx_vp9_vcn.h"
#include "vcn/phx_vt_routing.h"

using namespace phx_vcn;
using namespace phx_vcn_msg;
using namespace phx_vcn_fake;

namespace {

// ---- Synthetic bitstream writer ------------------------------------------------------------

class BitWriter {
public:
    void bit(uint32_t v) {
        if ((bitCount_ & 7u) == 0)
            bytes_.push_back(0);
        if (v & 1u)
            bytes_.back() |= static_cast<uint8_t>(1u << (7u - (bitCount_ & 7u)));
        bitCount_++;
    }
    void bits(uint32_t v, uint32_t n) {
        for (uint32_t i = n; i > 0; i--)
            bit((v >> (i - 1u)) & 1u);
    }
    void su(int32_t v, uint32_t n) {
        const uint32_t mask = (1u << n) - 1u;
        bits(static_cast<uint32_t>(v) & mask, n);
    }
    void uvlc(uint32_t v) {
        uint32_t val = v + 1u;
        uint32_t leading = 0;
        while ((val >> leading) > 1u)
            leading++;
        for (uint32_t i = 0; i < leading; i++)
            bit(0);
        bit(1);
        if (leading > 0)
            bits(val - (1u << leading), leading);
    }
    void ns(uint32_t v, uint32_t n) {
        uint32_t w = 0;
        uint32_t t = n;
        while (t > 0) {
            w++;
            t >>= 1;
        }
        const uint32_t m = (1u << w) - n;
        if (v < m) {
            bits(v, w - 1u);
        } else {
            bits(v + m, w);
        }
    }
    void signedInv(int32_t v, uint32_t n) {
        if (v < 0) {
            bits(static_cast<uint32_t>(-v), n);
            bit(1);
        } else {
            bits(static_cast<uint32_t>(v), n);
            bit(0);
        }
    }
    void byteAlign() {
        while ((bitCount_ & 7u) != 0)
            bit(0);
    }
    void appendByte(uint8_t b) {
        byteAlign();
        bytes_.push_back(b);
        bitCount_ += 8u;
    }
    void appendBytes(const uint8_t *p, size_t n) {
        byteAlign();
        bytes_.insert(bytes_.end(), p, p + n);
        bitCount_ += static_cast<uint32_t>(n * 8u);
    }
    const std::vector<uint8_t> &bytes() const { return bytes_; }

private:
    std::vector<uint8_t> bytes_;
    uint32_t bitCount_ = 0;
};

uint32_t tileLog2(uint32_t blkSize, uint32_t target) {
    uint32_t k = 0;
    for (; (blkSize << k) < target; k++) {
    }
    return k;
}

std::vector<uint8_t> wrapObu(uint8_t type, const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> out;
    out.push_back(static_cast<uint8_t>((type << 3) | 0x02u)); // obu_has_size_field = 1
    size_t n = payload.size();
    do {
        uint8_t byte = static_cast<uint8_t>(n & 0x7fu);
        n >>= 7;
        if (n > 0)
            byte |= 0x80u;
        out.push_back(byte);
    } while (n > 0);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// ---- Synthetic AV1 builders ----------------------------------------------------------------

struct Av1SeqSpec {
    uint8_t profile = 0;
    uint32_t maxWidth = 3840;
    uint32_t maxHeight = 2160;
    uint8_t bitDepth = 10;
    bool monoChrome = false;
    uint8_t subsamplingX = 1;
    uint8_t subsamplingY = 1;
    bool enableSuperres = false;
    bool enableCdef = true;
    bool enableRestoration = true;
    bool filmGrainParamsPresent = false;
    bool frameIdNumbersPresent = false;
    uint8_t deltaFrameIdLenMinus2 = 13;
    uint8_t additionalFrameIdLenMinus1 = 0;
    bool enableOrderHint = true;
    uint8_t orderHintBitsMinus1 = 7;
    bool use128x128Sb = false;
};

std::vector<uint8_t> makeAv1SeqObu(const Av1SeqSpec &s) {
    BitWriter bw;
    bw.bits(s.profile, 3);
    bw.bit(0); // still_picture
    bw.bit(0); // reduced_still_picture_header
    bw.bit(0); // timing_info_present_flag
    bw.bit(0); // initial_display_delay_present_flag
    bw.bits(0, 5); // operating_points_cnt_minus_1
    bw.bits(0, 12); // operating_point_idc[0]
    bw.bits(13, 5); // seq_level_idx[0] (Level 5.1)
    bw.bit(0); // seq_tier[0]

    const uint32_t wBits = 16;
    const uint32_t hBits = 16;
    bw.bits(wBits - 1u, 4);
    bw.bits(hBits - 1u, 4);
    bw.bits(s.maxWidth - 1u, wBits);
    bw.bits(s.maxHeight - 1u, hBits);

    bw.bit(s.frameIdNumbersPresent ? 1u : 0u);
    if (s.frameIdNumbersPresent) {
        bw.bits(s.deltaFrameIdLenMinus2, 4);
        bw.bits(s.additionalFrameIdLenMinus1, 3);
    }
    bw.bit(s.use128x128Sb ? 1u : 0u);
    bw.bit(1); // enable_filter_intra
    bw.bit(1); // enable_intra_edge_filter
    bw.bit(1); // enable_interintra_compound
    bw.bit(1); // enable_masked_compound
    bw.bit(1); // enable_warped_motion
    bw.bit(1); // enable_dual_filter
    bw.bit(s.enableOrderHint ? 1u : 0u);
    if (s.enableOrderHint) {
        bw.bit(1); // enable_jnt_comp
        bw.bit(1); // enable_ref_frame_mvs
    }
    bw.bit(1); // seq_choose_screen_content_tools
    bw.bit(1); // seq_choose_integer_mv
    if (s.enableOrderHint)
        bw.bits(s.orderHintBitsMinus1, 3);
    bw.bit(s.enableSuperres ? 1u : 0u);
    bw.bit(s.enableCdef ? 1u : 0u);
    bw.bit(s.enableRestoration ? 1u : 0u);

    // color_config
    const bool highBd = s.bitDepth >= 10;
    bw.bit(highBd ? 1u : 0u);
    if (s.profile == 2 && highBd)
        bw.bit(s.bitDepth == 12 ? 1u : 0u);
    if (s.profile != 1)
        bw.bit(s.monoChrome ? 1u : 0u);
    bw.bit(0); // color_description_present_flag
    if (s.monoChrome) {
        bw.bit(0); // color_range
    } else {
        bw.bit(0); // color_range
        if (s.profile == 0) {
            // 4:2:0 implicit
        } else if (s.profile == 1) {
            // 4:4:4 implicit
        } else {
            if (s.bitDepth == 12) {
                bw.bit(s.subsamplingX);
                if (s.subsamplingX)
                    bw.bit(s.subsamplingY);
            }
        }
        if (s.subsamplingX && s.subsamplingY)
            bw.bits(0, 2); // chroma_sample_position
        bw.bit(0); // separate_uv_delta_q
    }
    bw.bit(s.filmGrainParamsPresent ? 1u : 0u);
    bw.bit(1); // trailing bit
    return wrapObu(1, bw.bytes());
}

struct Av1FrameSpec {
    uint8_t frameType = 0; // 0=key, 1=inter, 2=intra_only
    bool showFrame = true;
    bool showExisting = false;
    uint8_t frameToShowMapIdx = 0;
    bool errorResilient = false;
    uint8_t refreshFlags = 0xff;
    uint8_t refIdx[7] = {0, 0, 0, 0, 0, 0, 0};
    uint32_t orderHint = 0;
    uint32_t currentFrameId = 0;
    bool frameSizeOverride = false;
    uint32_t width = 0;
    uint32_t height = 0;
    bool useSuperres = false;
    uint8_t superresDenom = 8; // 9..16 when useSuperres=true
    uint8_t baseQIdx = 48;
    uint32_t tileColsLog2 = 0;
    uint32_t tileRowsLog2 = 0;
    bool useSeparateTileGroups = false;
    bool addFilmGrain = false;
    bool nonMonotonicFilmGrain = false;
    bool addCdef = false;
    bool addLoopRestoration = false;
};

void writeAv1FrameHeaderBits(BitWriter &bw, const Av1SeqSpec &seq, const Av1FrameSpec &f) {
    bw.bit(f.showExisting ? 1u : 0u);
    if (f.showExisting) {
        bw.bits(f.frameToShowMapIdx, 3);
        if (seq.frameIdNumbersPresent) {
            const uint32_t idLen =
                static_cast<uint32_t>(seq.additionalFrameIdLenMinus1) + 1u +
                static_cast<uint32_t>(seq.deltaFrameIdLenMinus2) + 2u;
            bw.bits(f.currentFrameId, idLen);
        }
        return;
    }

    bw.bits(f.frameType, 2);
    bw.bit(f.showFrame ? 1u : 0u);
    if (!f.showFrame)
        bw.bit(0); // showable_frame
    const bool isKeyShown = (f.frameType == 0 && f.showFrame);
    if (!isKeyShown)
        bw.bit(f.errorResilient ? 1u : 0u);
    bw.bit(0); // disable_cdf_update
    bw.bit(0); // allow_screen_content_tools
    if (seq.frameIdNumbersPresent) {
        const uint32_t idLen =
            static_cast<uint32_t>(seq.additionalFrameIdLenMinus1) + 1u +
            static_cast<uint32_t>(seq.deltaFrameIdLenMinus2) + 2u;
        bw.bits(f.currentFrameId, idLen);
    }
    bw.bit(f.frameSizeOverride ? 1u : 0u); // always present unless switch frame or reduced still
    if (seq.enableOrderHint)
        bw.bits(f.orderHint, seq.orderHintBitsMinus1 + 1u);
    const bool intra = (f.frameType == 0 || f.frameType == 2);
    if (!intra && !f.errorResilient)
        bw.bits(7, 3); // primary_ref_frame = PRIMARY_REF_NONE
    if (!isKeyShown)
        bw.bits(f.refreshFlags, 8);
    if (intra) {
        if (f.frameSizeOverride) {
            bw.bits((f.width ? f.width : seq.maxWidth) - 1u, 16);
            bw.bits((f.height ? f.height : seq.maxHeight) - 1u, 16);
        }
        if (seq.enableSuperres) {
            bw.bit(f.useSuperres ? 1u : 0u);
            if (f.useSuperres)
                bw.bits(f.superresDenom - 9u, 3);
        }
        bw.bit(0); // render_and_frame_size_different
    } else {
        if (seq.enableOrderHint)
            bw.bit(0); // frame_refs_short_signaling = 0
        for (int i = 0; i < 7; i++) {
            bw.bits(f.refIdx[i], 3);
            if (seq.frameIdNumbersPresent)
                bw.bits(0, seq.deltaFrameIdLenMinus2 + 2u);
        }
        if (f.frameSizeOverride) {
            bw.bit(0); // found_ref[0..6] = 0 -> explicit size
            bw.bit(0);
            bw.bit(0);
            bw.bit(0);
            bw.bit(0);
            bw.bit(0);
            bw.bit(0);
            bw.bits((f.width ? f.width : seq.maxWidth) - 1u, 16);
            bw.bits((f.height ? f.height : seq.maxHeight) - 1u, 16);
        }
        if (seq.enableSuperres) {
            bw.bit(f.useSuperres ? 1u : 0u);
            if (f.useSuperres)
                bw.bits(f.superresDenom - 9u, 3);
        }
        bw.bit(0); // render_and_frame_size_different
        bw.bit(1); // allow_high_precision_mv
        bw.bit(1); // is_filter_switchable
        bw.bit(0); // is_motion_mode_switchable
        if (!f.errorResilient && seq.enableOrderHint)
            bw.bit(0); // use_ref_frame_mvs
    }
    bw.bit(0); // disable_frame_end_update_cdf

    // tile_info (uniform spacing)
    const uint32_t effW = f.frameSizeOverride && f.width ? f.width : seq.maxWidth;
    const uint32_t effH = f.frameSizeOverride && f.height ? f.height : seq.maxHeight;
    const uint32_t codedW = f.useSuperres ? (effW * 8u + f.superresDenom / 2u) / f.superresDenom : effW;
    const uint32_t sbShift = seq.use128x128Sb ? 7u : 6u;
    const uint32_t sbCols = (codedW + (1u << sbShift) - 1u) >> sbShift;
    const uint32_t sbRows = (effH + (1u << sbShift) - 1u) >> sbShift;
    const uint32_t maxTileWidthSb = 4096u >> sbShift;
    const uint32_t maxTileAreaSb = (4096u * 2304u) >> (2u * sbShift);
    const uint32_t minLog2Cols = tileLog2(maxTileWidthSb, sbCols);
    const uint32_t maxLog2Cols = tileLog2(1u, std::min(sbCols, 64u));
    const uint32_t maxLog2Tiles = tileLog2(1u, std::min(sbCols, 64u)) +
                                  tileLog2(1u, std::min(sbRows, 64u));
    const uint32_t minLog2Tiles = std::max(minLog2Cols, tileLog2(maxTileAreaSb, sbCols * sbRows));
    (void)maxLog2Tiles;
    const uint32_t targetColsLog2 = std::max(f.tileColsLog2, minLog2Cols);

    bw.bit(1); // uniform_tile_spacing_flag
    for (uint32_t c = minLog2Cols; c < maxLog2Cols; c++) {
        if (c < targetColsLog2)
            bw.bit(1);
        else {
            bw.bit(0);
            break;
        }
    }
    const uint32_t minLog2Rows = minLog2Tiles > targetColsLog2 ? (minLog2Tiles - targetColsLog2) : 0u;
    const uint32_t maxLog2Rows = tileLog2(1u, std::min(sbRows, 64u));
    const uint32_t targetRowsLog2 = std::max(f.tileRowsLog2, minLog2Rows);
    for (uint32_t r = minLog2Rows; r < maxLog2Rows; r++) {
        if (r < targetRowsLog2)
            bw.bit(1);
        else {
            bw.bit(0);
            break;
        }
    }
    const uint32_t log2Total = targetColsLog2 + targetRowsLog2;
    if (log2Total > 0) {
        bw.bits(0, log2Total); // context_update_tile_id
        bw.bits(1, 2); // tile_size_bytes_minus_1 = 1 -> 2-byte tile sizes
    }

    // quantization_params
    bw.bits(f.baseQIdx, 8);
    bw.bit(0); // diff_uv_delta? no, DeltaQYDc=0
    bw.bit(0); // DeltaQUDc=0
    bw.bit(0); // DeltaQUAc=0
    bw.bit(0); // using_qmatrix

    // segmentation_params
    bw.bit(0);
    // delta_q_params
    if (f.baseQIdx > 0)
        bw.bit(0);
    // loop_filter_params
    bw.bits(12, 6);
    bw.bits(12, 6);
    bw.bits(8, 6);
    bw.bits(8, 6);
    bw.bits(1, 3);
    bw.bit(1); // loop_filter_delta_enabled
    bw.bit(0); // loop_filter_delta_update

    // cdef_params
    if (seq.enableCdef) {
        bw.bits(2, 2); // cdef_damping_minus_3 -> damping = 5
        bw.bits(f.addCdef ? 1u : 0u, 2); // cdef_bits
        const uint32_t nCdef = f.addCdef ? 2u : 1u;
        for (uint32_t i = 0; i < nCdef; i++) {
            bw.bits(f.addCdef ? (4u + i) : 0u, 4);
            bw.bits(f.addCdef ? 1u : 0u, 2);
            bw.bits(f.addCdef ? (2u + i) : 0u, 4);
            bw.bits(f.addCdef ? 1u : 0u, 2);
        }
    }

    // lr_params
    if (seq.enableRestoration) {
        if (f.addLoopRestoration) {
            bw.bits(1, 2); // Y = WIENER
            bw.bits(2, 2); // U = SGRPROJ
            bw.bits(1, 2); // V = WIENER
            bw.bit(1);     // lr_unit_shift
            bw.bit(0);     // lr_unit_extra_shift
            bw.bit(0);     // lr_uv_shift
        } else {
            bw.bits(0, 2);
            bw.bits(0, 2);
            bw.bits(0, 2);
        }
    }

    // tx_mode
    bw.bit(1); // tx_mode_select
    if (!intra) {
        bw.bit(0); // reference_select
        if (!f.errorResilient)
            bw.bit(0); // allow_warped_motion (seq.enable_warped_motion = 1)
    }
    bw.bit(0); // reduced_tx_set
    // global_motion_params
    if (!intra) {
        for (int r = 0; r < 7; r++)
            bw.bit(0); // is_global = 0 (IDENTITY)
    }

    // film_grain_params
    if (seq.filmGrainParamsPresent && f.showFrame) {
        bw.bit(f.addFilmGrain ? 1u : 0u);
        if (f.addFilmGrain) {
            bw.bits(0x1234, 16); // grain_seed
            if (f.frameType == 1)
                bw.bit(1); // update_grain
            bw.bits(3, 4); // num_y_points = 3
            if (f.nonMonotonicFilmGrain) {
                bw.bits(40, 8); bw.bits(10, 8);
                bw.bits(40, 8); bw.bits(20, 8); // non-monotonic!
                bw.bits(100, 8); bw.bits(30, 8);
            } else {
                bw.bits(16, 8); bw.bits(12, 8);
                bw.bits(128, 8); bw.bits(24, 8);
                bw.bits(240, 8); bw.bits(18, 8);
            }
            bw.bit(1); // chroma_scaling_from_luma
            bw.bits(1, 2); // grain_scaling_minus_8
            bw.bits(0, 2); // ar_coeff_lag = 0 -> numPosLuma=0, numPosChroma=1
            bw.bits(128, 8); // ar_coeffs_cb_plus_128[0]
            bw.bits(128, 8); // ar_coeffs_cr_plus_128[0]
            bw.bits(1, 2); // ar_coeff_shift_minus_6
            bw.bits(1, 2); // grain_scale_shift
            bw.bit(1); // overlap_flag
            bw.bit(0); // clip_to_restricted_range
        }
    }
}

// Build either OBU_FRAME (type 6) with inline multi-tile payload or OBU_FRAME_HEADER (3) +
// OBU_TILE_GROUP (4) split across 1 or 2 tile groups.
std::vector<uint8_t> makeAv1FrameSample(const Av1SeqSpec &seq, const Av1FrameSpec &f,
                                        bool includeSeq, uint32_t splitGroups = 0) {
    std::vector<uint8_t> out;
    if (includeSeq) {
        const std::vector<uint8_t> seqObu = makeAv1SeqObu(seq);
        out.insert(out.end(), seqObu.begin(), seqObu.end());
    }
    if (f.showExisting) {
        BitWriter bw;
        writeAv1FrameHeaderBits(bw, seq, f);
        bw.bit(1);
        const std::vector<uint8_t> fhObu = wrapObu(3, bw.bytes());
        out.insert(out.end(), fhObu.begin(), fhObu.end());
        return out;
    }

    const uint32_t numCols = 1u << f.tileColsLog2;
    const uint32_t numRows = 1u << f.tileRowsLog2;
    const uint32_t numTiles = numCols * numRows;
    const uint8_t tileData[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};

    if (!f.useSeparateTileGroups && splitGroups == 0) {
        BitWriter bw;
        writeAv1FrameHeaderBits(bw, seq, f);
        bw.byteAlign();
        if (numTiles > 1)
            bw.bit(0); // tile_start_and_end_present_flag = 0 (single group covers all tiles)
        for (uint32_t t = 0; t < numTiles; t++) {
            if (t + 1u < numTiles) {
                // 2-byte little-endian tile_size_minus_1 = 5 (6 bytes)
                bw.appendByte(5);
                bw.appendByte(0);
            }
            bw.appendBytes(tileData, sizeof(tileData));
        }
        const std::vector<uint8_t> frameObu = wrapObu(6, bw.bytes());
        out.insert(out.end(), frameObu.begin(), frameObu.end());
        return out;
    }

    BitWriter fhBw;
    writeAv1FrameHeaderBits(fhBw, seq, f);
    fhBw.bit(1);
    const std::vector<uint8_t> fhObu = wrapObu(3, fhBw.bytes());
    out.insert(out.end(), fhObu.begin(), fhObu.end());

    const uint32_t groups = splitGroups > 1 ? splitGroups : 1u;
    const uint32_t perGroup = (numTiles + groups - 1u) / groups;
    for (uint32_t g = 0; g < groups; g++) {
        const uint32_t start = g * perGroup;
        if (start >= numTiles)
            break;
        const uint32_t end = std::min(numTiles - 1u, start + perGroup - 1u);
        BitWriter tgBw;
        if (numTiles > 1u) {
            const uint32_t tgBits = tileLog2(1u, numCols) + tileLog2(1u, numRows);
            tgBw.bit(1); // tile_start_and_end_present_flag
            tgBw.bits(start, tgBits);
            tgBw.bits(end, tgBits);
            tgBw.byteAlign();
        }
        for (uint32_t t = start; t <= end; t++) {
            if (t < end) {
                tgBw.appendByte(5);
                tgBw.appendByte(0);
            }
            tgBw.appendBytes(tileData, sizeof(tileData));
        }
        const std::vector<uint8_t> tgObu = wrapObu(4, tgBw.bytes());
        out.insert(out.end(), tgObu.begin(), tgObu.end());
    }
    return out;
}

// ---- Synthetic VP9 builders ----------------------------------------------------------------

struct Vp9FrameSpec {
    uint8_t profile = 0;
    uint8_t bitDepth = 8;
    uint8_t colorSpace = 2; // BT.709
    bool fullRange = false;
    uint8_t subsamplingX = 1;
    uint8_t subsamplingY = 1;
    bool showExisting = false;
    uint8_t frameToShow = 0;
    bool inter = false;
    bool showFrame = true;
    bool errorResilient = false;
    bool intraOnly = false;
    uint32_t width = 3840;
    uint32_t height = 2160;
    uint8_t refreshFlags = 0xff;
    uint8_t refIdx[3] = {0, 0, 0};
    bool segmentation = false;
    bool segUpdateData = false;
    bool segAbsDelta = true;
    uint8_t segMask[8] = {};
    int16_t segFeature[8][4] = {};
    uint32_t compressedHeaderSize = 4;
    uint32_t tilePayloadBytes = 8;
};

std::vector<uint8_t> makeVp9Frame(const Vp9FrameSpec &s) {
    BitWriter bw;
    bw.bits(2, 2); // frame_marker
    bw.bit(s.profile & 1u);
    bw.bit((s.profile >> 1) & 1u);
    if (s.profile == 3)
        bw.bit(0); // reserved_zero
    bw.bit(s.showExisting ? 1u : 0u);
    if (s.showExisting) {
        bw.bits(s.frameToShow, 3);
        bw.byteAlign();
        return bw.bytes();
    }
    bw.bit(s.inter ? 1u : 0u);
    bw.bit(s.showFrame ? 1u : 0u);
    bw.bit(s.errorResilient ? 1u : 0u);

    if (!s.inter) {
        bw.bits(0x49, 8);
        bw.bits(0x83, 8);
        bw.bits(0x42, 8);
        if (s.profile >= 2)
            bw.bit(s.bitDepth == 12 ? 1u : 0u);
        bw.bits(s.colorSpace, 3);
        if (s.colorSpace != 7) {
            bw.bit(s.fullRange ? 1u : 0u);
            if (s.profile == 1 || s.profile == 3) {
                bw.bit(s.subsamplingX);
                bw.bit(s.subsamplingY);
                bw.bit(0);
            }
        } else if (s.profile == 1 || s.profile == 3) {
            bw.bit(0);
        }
        bw.bits(s.width - 1u, 16);
        bw.bits(s.height - 1u, 16);
        bw.bit(0); // render_and_frame_size_different
    } else {
        if (!s.showFrame)
            bw.bit(s.intraOnly ? 1u : 0u);
        if (!s.errorResilient)
            bw.bits(0, 2); // reset_frame_context
        if (s.intraOnly) {
            bw.bits(0x49, 8);
            bw.bits(0x83, 8);
            bw.bits(0x42, 8);
            if (s.profile > 0) {
                if (s.profile >= 2)
                    bw.bit(s.bitDepth == 12 ? 1u : 0u);
                bw.bits(s.colorSpace, 3);
                if (s.colorSpace != 7) {
                    bw.bit(s.fullRange ? 1u : 0u);
                    if (s.profile == 1 || s.profile == 3) {
                        bw.bit(s.subsamplingX);
                        bw.bit(s.subsamplingY);
                        bw.bit(0);
                    }
                }
            }
            bw.bits(s.refreshFlags, 8);
            bw.bits(s.width - 1u, 16);
            bw.bits(s.height - 1u, 16);
            bw.bit(0);
        } else {
            bw.bits(s.refreshFlags, 8);
            for (int i = 0; i < 3; i++) {
                bw.bits(s.refIdx[i], 3);
                bw.bit(0); // ref_frame_sign_bias
            }
            bw.bit(1); // frame_size_with_refs: use ref[0]
            bw.bit(0); // render_and_frame_size_different
            bw.bit(1); // allow_high_precision_mv
            bw.bit(1); // is_filter_switchable
        }
    }

    if (!s.errorResilient) {
        bw.bit(1); // refresh_frame_context
        bw.bit(1); // frame_parallel_decoding
    }
    bw.bits(0, 2); // frame_context_idx

    // loop_filter_params
    bw.bits(16, 6);
    bw.bits(0, 3);
    bw.bit(1); // mode_ref_delta_enabled
    bw.bit(0); // mode_ref_delta_update

    // quantization_params
    bw.bits(64, 8);
    bw.bit(0);
    bw.bit(0);
    bw.bit(0);

    // segmentation_params
    bw.bit(s.segmentation ? 1u : 0u);
    if (s.segmentation) {
        bw.bit(0); // update_map
        bw.bit(s.segUpdateData ? 1u : 0u);
        if (s.segUpdateData) {
            bw.bit(s.segAbsDelta ? 1u : 0u);
            for (int i = 0; i < 8; i++) {
                const uint8_t m = s.segMask[i];
                if (m & 1u) {
                    bw.bit(1);
                    bw.signedInv(s.segFeature[i][0], 8);
                } else {
                    bw.bit(0);
                }
                if (m & 2u) {
                    bw.bit(1);
                    bw.signedInv(s.segFeature[i][1], 6);
                } else {
                    bw.bit(0);
                }
                if (m & 4u) {
                    bw.bit(1);
                    bw.bits(static_cast<uint32_t>(s.segFeature[i][2]) & 3u, 2);
                } else {
                    bw.bit(0);
                }
                bw.bit((m & 8u) ? 1u : 0u);
            }
        }
    }

    // tile_info (minimal tile cols & rows)
    const uint32_t sbCols = (s.width + 63u) / 64u;
    uint32_t minLog2 = 0;
    while (sbCols > (64u << minLog2))
        minLog2++;
    uint32_t maxLog2 = 0;
    while ((sbCols >> maxLog2) >= 4u)
        maxLog2++;
    maxLog2 = maxLog2 > 0 ? maxLog2 - 1u : 0u;
    if (maxLog2 > minLog2)
        bw.bit(0); // keep minLog2
    bw.bit(0); // log2_tile_rows = 0

    bw.bits(s.compressedHeaderSize, 16);
    bw.byteAlign();
    for (uint32_t i = 0; i < s.compressedHeaderSize + s.tilePayloadBytes; i++)
        bw.appendByte(static_cast<uint8_t>(0x30u + (i & 0x3fu)));
    return bw.bytes();
}

std::vector<uint8_t> makeVp9Superframe(const std::vector<std::vector<uint8_t>> &frames,
                                       uint8_t bytesPerLen = 2) {
    assert(!frames.empty() && frames.size() <= 8);
    assert(bytesPerLen >= 1 && bytesPerLen <= 4);
    std::vector<uint8_t> out;
    for (const auto &f : frames)
        out.insert(out.end(), f.begin(), f.end());
    const uint8_t marker = static_cast<uint8_t>(
        0xc0u | ((bytesPerLen - 1u) << 3) | (frames.size() - 1u));
    out.push_back(marker);
    for (const auto &f : frames) {
        const uint32_t sz = static_cast<uint32_t>(f.size());
        for (uint8_t b = 0; b < bytesPerLen; b++)
            out.push_back(static_cast<uint8_t>((sz >> (b * 8u)) & 0xffu));
    }
    out.push_back(marker);
    return out;
}

// ---- Test 1: AV1 4K (3840x2160 & 4096x2160) 8/10-bit + Dynamic GPUVM >32 MiB BO + Drain ----

void testAv14k10BitDynamicGpuVmEndToEnd() {
    // Verify 4K 8-bit NV12 & 10-bit P010 geometry, VCN message packing, and dynamic GPUVM budget.
    const uint32_t widths[2] = {3840u, 4096u};
    for (uint32_t w : widths) {
        const uint32_t h = 2160u;
        // 8-bit NV12 vs 10-bit P010 linear surface sizing (64-row DPB alignment for AV1).
        const uint64_t nv12Bytes = linearNv12SurfaceBytes(w, h, 64u);
        const uint64_t p010Bytes = linearP010SurfaceBytes(w, h, 64u);
        assert(nv12Bytes == gpuVmSurfaceBytes(w, h, 8u, 64u));
        assert(p010Bytes == gpuVmSurfaceBytes(w, h, 10u, 64u));
        assert(p010Bytes == nv12Bytes * 2ull);

        const Surface s8 = makeLinearNv12Surface(0x8010000000ull, w, h, 64u);
        const Surface s10 = makeLinearP010Surface(0x8020000000ull, w, h, 64u);
        assert(s8.alignedHeight == 2176u && s10.alignedHeight == 2176u);
        assert(s8.lumaPitch == w && s10.lumaPitch == w * 2u);

        // Coherent 128 MiB pool MUST refuse 4K 8-bit & 10-bit AV1 (refs=8), while dynamic GPUVM
        // MUST accept both and preserve exact refs=8 without slot inflation.
        assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, w, h, 8u, 8u) == 0u);
        assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, w, h, 10u, 8u) == 0u);
        const uint64_t dynBytes8 = gpuVmStreamBytes(PHXN_VCN_CODEC_AV1, w, h, 8u, 8u);
        const uint64_t dynBytes10 = gpuVmStreamBytes(PHXN_VCN_CODEC_AV1, w, h, 10u, 8u);
        assert(dynBytes8 > PHXN_VCN_MAX_MC_ARENA && dynBytes8 < kGpuVmCtxCap);
        assert(dynBytes10 > dynBytes8 && dynBytes10 < kGpuVmCtxCap);
        assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, w, h, 8u, 8u) == 8u);
        assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, w, h, 10u, 8u) == 8u);
    }

    // End-to-end 4K 10-bit DCI (4096x2160) AV1 decode over PhxBringupVcnTransport + FakeKernel in
    // dynamic GPUVM mode! This specifically exercises the >32 MiB AV1 session_ BO (36,520,960 B)
    // chunked selector-131 upload path and verifies zero faults and BO drain=0 on close.
    FakeKernel kernel;
    kernel.gpuVmAvailable = true;
    kernel.gpuVmPoolBytes = 1024ull << 20; // 1 GiB live pool
    kernel.paintOnSubmit = true;
    kernel.paintByte = 0xA4;

    UserClientConfig cfg{};
    cfg.codecFourcc = PHXN_VCN_CODEC_AV1;
    cfg.codedWidth = 4096u;
    cfg.codedHeight = 2160u;
    cfg.bitDepth = 10u;
    cfg.dpbSlots = gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 4096u, 2160u, 10u, 8u,
                                          kernel.gpuVmPoolBytes);
    assert(cfg.dpbSlots == 8u);
    cfg.flags = PHXN_VCN_F_GPUVM_BO;
    cfg.waitTimeoutMs = 2000u;

    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
    assert(transport.open(cfg));
    assert(transport.gpuVmBo());
    assert(transport.fault() == 0);

    Av1Decoder::Config decCfg{};
    decCfg.preferP010For10Bit = true;
    decCfg.lowLatency = true;
    Av1Decoder decoder(transport, decCfg);

    Av1SeqSpec seq{};
    seq.maxWidth = 4096u;
    seq.maxHeight = 2160u;
    seq.bitDepth = 10u;
    seq.enableCdef = true;
    seq.enableRestoration = true;
    seq.filmGrainParamsPresent = true;

    Av1FrameSpec key{};
    key.frameType = 0;
    key.showFrame = true;
    key.refreshFlags = 0xff;
    key.tileColsLog2 = 1; // 2x2 = 4 tiles in OBU_FRAME
    key.tileRowsLog2 = 1;
    key.addCdef = true;
    key.addLoopRestoration = true;
    key.addFilmGrain = true;
    const std::vector<uint8_t> keySample = makeAv1FrameSample(seq, key, true);

    decoder.queuePts(1001);
    assert(decoder.feedFrame(keySample.data(), keySample.size()) == 0);
    assert(transport.fault() == 0);
    assert(decoder.outputFormat() == Av1OutputFormat::P010);
    assert(decoder.bitDepth() == 10u);
    assert(decoder.picturesDecoded() == 1u);

    // Verify >32 MiB AV1 session BO was uploaded across multiple selector-131 chunks with a
    // staging BO capped at PHXN_VCN_BULK_IO_MAX (32 MiB).
    assert(transport.stagingBytes() == PHXN_VCN_BULK_IO_MAX);
    bool saw32MiBChunk = false;
    bool sawNonZeroBoOffset = false;
    for (const auto &io : kernel.vcnBoIos) {
        if (io.op == PHXN_VCN_BO_IO_STAGING_TO_BO && io.bytes == PHXN_VCN_BULK_IO_MAX)
            saw32MiBChunk = true;
        if (io.op == PHXN_VCN_BO_IO_STAGING_TO_BO && io.boOffset == PHXN_VCN_BULK_IO_MAX)
            sawNonZeroBoOffset = true;
    }
    assert(saw32MiBChunk && sawNonZeroBoOffset);

    DecodedFrame out{};
    assert(decoder.popFrame(out));
    assert(out.pts == 1001);
    assert(out.surface.lumaPitch == 8192u && out.surface.alignedHeight == 2176u);
    assert(out.cpu[0] == 0xA4);
    assert(decoder.releaseFrame(out.slotIndex));

    // Decode a 4K 10-bit inter frame referencing slot 0.
    Av1FrameSpec inter{};
    inter.frameType = 1;
    inter.showFrame = true;
    inter.orderHint = 1;
    inter.refreshFlags = 0x02;
    const std::vector<uint8_t> interSample = makeAv1FrameSample(seq, inter, false);
    decoder.queuePts(2002);
    assert(decoder.feedFrame(interSample.data(), interSample.size()) == 0);
    assert(decoder.popFrame(out));
    assert(out.pts == 2002 && out.cpu[0] == 0xA4);
    assert(decoder.releaseFrame(out.slotIndex));

    assert(decoder.close() == 0);
    transport.close();

    // Strict BO drain=0: every dynamic VCN BO and every Sys staging BO must be freed.
    assert(kernel.liveContexts == 0);
    assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
    for (const auto &kv : kernel.vcnBos)
        assert(!kv.second.live);
    for (const auto &kv : kernel.buffers)
        assert(!kv.second.live);
    freeKernel(kernel);
}

// ---- Test 2: AV1 9-Frame DPB Rotation, Multi-Tile Split Groups, Superres & Size Override ---

void testAv1DpbRotationAndFeatures() {
    FakeKernel kernel;
    kernel.gpuVmAvailable = true;
    kernel.paintOnSubmit = true;
    kernel.paintByte = 0x3C;

    UserClientConfig cfg{};
    cfg.codecFourcc = PHXN_VCN_CODEC_AV1;
    cfg.codedWidth = 640u;
    cfg.codedHeight = 360u;
    cfg.bitDepth = 10u;
    cfg.dpbSlots = 8u;
    cfg.flags = PHXN_VCN_F_GPUVM_BO;
    cfg.waitTimeoutMs = 2000u;

    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
    assert(transport.open(cfg));
    Av1Decoder decoder(transport);

    Av1SeqSpec seq{};
    seq.maxWidth = 640u;
    seq.maxHeight = 360u;
    seq.bitDepth = 10u;
    seq.enableSuperres = true;

    // Frame 0: keyframe fills all 8 ref slots with slot 0.
    Av1FrameSpec key{};
    key.frameType = 0;
    key.showFrame = true;
    key.refreshFlags = 0xff;
    std::vector<uint8_t> s0 = makeAv1FrameSample(seq, key, true);
    decoder.queuePts(100);
    assert(decoder.feedFrame(s0.data(), s0.size()) == 0);
    DecodedFrame out{};
    assert(decoder.popFrame(out) && out.pts == 100);
    assert(decoder.releaseFrame(out.slotIndex));

    // Frames 1..7: each updates a distinct single ref bit (bits 1..7), occupying 8 distinct DPB
    // slots across refMap_[0..7]. Frame 8 then decodes into the 9th DPB slot without -EBUSY!
    for (uint32_t i = 1; i <= 8; i++) {
        Av1FrameSpec inter{};
        inter.frameType = 1;
        inter.showFrame = true;
        inter.orderHint = i;
        inter.refreshFlags = static_cast<uint8_t>(1u << (i & 7u));
        if (i == 4) {
            // Exercise frame_size_override + superres within seq.maxFrameWidth/Height.
            inter.frameSizeOverride = true;
            inter.width = 480u;
            inter.height = 270u;
            inter.useSuperres = true;
            inter.superresDenom = 12u;
        }
        const std::vector<uint8_t> sample = makeAv1FrameSample(seq, inter, false);
        decoder.queuePts(static_cast<int64_t>(100 + i));
        assert(decoder.feedFrame(sample.data(), sample.size()) == 0);
        assert(decoder.popFrame(out));
        assert(out.pts == static_cast<int64_t>(100 + i));
        assert(decoder.releaseFrame(out.slotIndex));
    }
    assert(decoder.picturesDecoded() == 9u);

    // Hidden frame must NOT swallow a queued PTS; subsequent show_existing gets the queued PTS.
    Av1FrameSpec hidden{};
    hidden.frameType = 1;
    hidden.showFrame = false;
    hidden.orderHint = 9;
    hidden.refreshFlags = 0x04;
    const std::vector<uint8_t> hiddenSample = makeAv1FrameSample(seq, hidden, false);
    decoder.queuePts(999);
    assert(decoder.feedFrame(hiddenSample.data(), hiddenSample.size()) == 0);
    assert(!decoder.popFrame(out));
    assert(decoder.pendingPts() == 1u);

    Av1FrameSpec showEx{};
    showEx.showExisting = true;
    showEx.frameToShowMapIdx = 2;
    const std::vector<uint8_t> showExSample = makeAv1FrameSample(seq, showEx, false);
    assert(decoder.feedFrame(showExSample.data(), showExSample.size()) == 0);
    assert(decoder.popFrame(out) && out.pts == 999);
    assert(decoder.releaseFrame(out.slotIndex));

    assert(decoder.close() == 0);
    transport.close();
    assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
    freeKernel(kernel);

    // Verify multi-tile split OBU_TILE_GROUP (2 groups x 2 tiles = 4 tiles) populates all 4
    // tileOffsets/tileSizes cleanly and rejects out-of-order tile group indices.
    Av1SeqSpec tileSeq{};
    tileSeq.maxWidth = 1024u;
    tileSeq.maxHeight = 512u;
    tileSeq.bitDepth = 10u;
    Av1FrameSpec tileFrame{};
    tileFrame.frameType = 0;
    tileFrame.showFrame = true;
    tileFrame.tileColsLog2 = 1;
    tileFrame.tileRowsLog2 = 1;
    tileFrame.useSeparateTileGroups = true;
    const std::vector<uint8_t> splitSample = makeAv1FrameSample(tileSeq, tileFrame, true, 2u);
    Av1Parser parser;
    const Av1Parser::Result r = parser.parseSample(splitSample.data(), splitSample.size());
    assert(r.ok && r.hasFrame);
    assert(r.header.tileCols == 2u && r.header.tileRows == 2u);
    assert(r.header.nextTileIdx == 4u);
    for (uint32_t t = 0; t < 4u; t++) {
        assert(r.header.tileSizes[t] == 6u);
        if (t > 0)
            assert(r.header.tileOffsets[t] > r.header.tileOffsets[t - 1]);
    }
    MessageAv1 msg{};
    Av1SegmentFg segFg{};
    uint8_t map[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    assert(buildAv1Message(parser.sequenceHeader(), r.header, 0, map, Av1OutputFormat::P010,
                           kAv1Ver1, msg, segFg));
    for (uint32_t t = 0; t < 4u; t++)
        assert(msg.tileInfo[t].size == 6u);
}

// ---- Test 3: AV1 Malformed / Unsupported / Fuzzed Rejection --------------------------------

void testAv1RejectsUnsupportedAndMalformed() {
    // Unsupported profiles / bit-depths / chroma subsampling / dimensions.
    {
        Av1SeqSpec bad = {};
        bad.profile = 1; // High Profile (4:4:4)
        bad.bitDepth = 8;
        const auto obu = makeAv1SeqObu(bad);
        Av1Parser p;
        assert(!p.parseSample(obu.data(), obu.size()).ok);
    }
    {
        Av1SeqSpec bad = {};
        bad.profile = 2; // Professional Profile
        bad.bitDepth = 10;
        const auto obu = makeAv1SeqObu(bad);
        Av1Parser p;
        assert(!p.parseSample(obu.data(), obu.size()).ok);
    }
    {
        Av1SeqSpec bad = {};
        bad.profile = 2;
        bad.bitDepth = 12;
        const auto obu = makeAv1SeqObu(bad);
        Av1Parser p;
        assert(!p.parseSample(obu.data(), obu.size()).ok);
    }
    {
        Av1SeqSpec bad = {};
        bad.profile = 0;
        bad.monoChrome = true;
        const auto obu = makeAv1SeqObu(bad);
        Av1Parser p;
        assert(!p.parseSample(obu.data(), obu.size()).ok);
    }
    {
        Av1SeqSpec bad = {};
        bad.maxWidth = 8193u;
        bad.maxHeight = 2160u;
        const auto obu = makeAv1SeqObu(bad);
        Av1Parser p;
        assert(!p.parseSample(obu.data(), obu.size()).ok);
    }
    // Frame size override exceeding sequence max dimensions must fail closed.
    {
        Av1SeqSpec seq{};
        seq.maxWidth = 640u;
        seq.maxHeight = 360u;
        seq.bitDepth = 10u;
        Av1FrameSpec badF{};
        badF.frameType = 2; // intra_only so frameSizeOverride is written
        badF.showFrame = true;
        badF.frameSizeOverride = true;
        badF.width = 1280u;
        badF.height = 720u;
        const auto sample = makeAv1FrameSample(seq, badF, true);
        Av1Parser p;
        assert(!p.parseSample(sample.data(), sample.size()).ok);
    }
    // Non-monotonic film grain scaling points must fail closed in both parser and buildAv1Message.
    {
        Av1SeqSpec seq{};
        seq.maxWidth = 320u;
        seq.maxHeight = 240u;
        seq.bitDepth = 10u;
        seq.filmGrainParamsPresent = true;
        Av1FrameSpec badFg{};
        badFg.frameType = 0;
        badFg.showFrame = true;
        badFg.addFilmGrain = true;
        badFg.nonMonotonicFilmGrain = true;
        const auto sample = makeAv1FrameSample(seq, badFg, true);
        Av1Parser p;
        assert(!p.parseSample(sample.data(), sample.size()).ok);

        // Also test buildAv1Message directly with hand-crafted non-monotonic points.
        Av1FrameSpec goodFg = badFg;
        goodFg.nonMonotonicFilmGrain = false;
        const auto goodSample = makeAv1FrameSample(seq, goodFg, true);
        Av1Parser p2;
        const auto r = p2.parseSample(goodSample.data(), goodSample.size());
        assert(r.ok && r.hasFrame);
        Av1FrameHeader mutated = r.header;
        mutated.filmGrain.scalingPointsY[1][0] = mutated.filmGrain.scalingPointsY[0][0];
        MessageAv1 msg{};
        Av1SegmentFg segFg{};
        uint8_t map[8] = {0};
        assert(!buildAv1Message(p2.sequenceHeader(), mutated, 0, map, Av1OutputFormat::P010,
                                kAv1Ver1, msg, segFg));
    }
    // Inter frame referencing an unpopulated slot must fail closed.
    {
        Av1SeqSpec seq{};
        seq.maxWidth = 320u;
        seq.maxHeight = 240u;
        seq.bitDepth = 8u;
        Av1FrameSpec inter{};
        inter.frameType = 1;
        inter.showFrame = true;
        const auto sample = makeAv1FrameSample(seq, inter, true);
        Av1Parser p;
        assert(!p.parseSample(sample.data(), sample.size()).ok);
    }
    // Truncated multi-tile OBU_FRAME must fail closed (never silently fall back to 1 tile).
    {
        Av1SeqSpec seq{};
        seq.maxWidth = 1024u;
        seq.maxHeight = 512u;
        seq.bitDepth = 10u;
        Av1FrameSpec f{};
        f.frameType = 0;
        f.showFrame = true;
        f.tileColsLog2 = 1;
        f.tileRowsLog2 = 1;
        std::vector<uint8_t> sample = makeAv1FrameSample(seq, f, true);
        // Truncate inside the tile payload of OBU_FRAME.
        sample.resize(sample.size() - 10u);
        Av1Parser p;
        assert(!p.parseSample(sample.data(), sample.size()).ok);
    }
    // frame_id_numbers_present with valid idLen <= 31 succeeds; extreme truncated/mutated inputs
    // trigger zero ASan/UBSan findings.
    {
        Av1SeqSpec seq{};
        seq.maxWidth = 320u;
        seq.maxHeight = 240u;
        seq.bitDepth = 10u;
        seq.frameIdNumbersPresent = true;
        seq.deltaFrameIdLenMinus2 = 14; // diffLen = 16
        seq.additionalFrameIdLenMinus1 = 7; // idLen = 24
        Av1FrameSpec f{};
        f.frameType = 0;
        f.showFrame = true;
        f.currentFrameId = 0x12345u;
        const auto validSample = makeAv1FrameSample(seq, f, true);
        Av1Parser p;
        const auto res = p.parseSample(validSample.data(), validSample.size());
        assert(res.ok && res.hasFrame && res.header.currentFrameId == 0x12345u);

        // Deterministic byte-mutation & truncation fuzzing (512 iterations) — must never crash or
        // trigger ASan/UBSan.
        uint32_t rng = 0x9E3779B9u;
        auto nextRand = [&]() -> uint32_t {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return rng;
        };
        for (uint32_t iter = 0; iter < 512u; iter++) {
            std::vector<uint8_t> fuzz = validSample;
            const uint32_t flips = 1u + (nextRand() % 4u);
            for (uint32_t k = 0; k < flips && !fuzz.empty(); k++)
                fuzz[nextRand() % fuzz.size()] ^= static_cast<uint8_t>(1u << (nextRand() & 7u));
            if ((iter & 3u) == 0 && fuzz.size() > 2u)
                fuzz.resize(1u + (nextRand() % (fuzz.size() - 1u)));
            Av1Parser fp;
            (void)fp.parseSample(fuzz.data(), fuzz.size());
        }
    }
}

// ---- Test 4: VP9 Profile 0 & Profile 2 (4K 8/10-bit), Superframes, 9-Slot DPB, Dynamic GPUVM

void testVp9Profile0And2Hardening() {
    // Verify 4K 8-bit & 10-bit VP9 dynamic GPUVM budget vs coherent 128 MiB pool.
    for (uint32_t w : {3840u, 4096u}) {
        const uint32_t h = 2160u;
        assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_VP9, w, h, 8u, 8u) == 0u);
        assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_VP9, w, h, 10u, 8u) == 0u);
        assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_VP9, w, h, 8u, 8u) == 8u);
        assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_VP9, w, h, 10u, 8u) == 8u);
    }

    // Signed 9-bit ALT_Q segmentation packing (-200 and +200 must NOT truncate to int8_t).
    {
        Vp9FrameSpec seg{};
        seg.profile = 2;
        seg.bitDepth = 10;
        seg.width = 640;
        seg.height = 360;
        seg.segmentation = true;
        seg.segUpdateData = true;
        seg.segAbsDelta = false;
        seg.segMask[0] = 1u | 2u | 4u;
        seg.segFeature[0][0] = -200;
        seg.segFeature[0][1] = -32;
        seg.segFeature[0][2] = 3;
        seg.segMask[1] = 1u;
        seg.segFeature[1][0] = 200;
        const auto bytes = makeVp9Frame(seg);
        Vp9Parser p;
        const auto r = p.parseFrame(bytes.data(), bytes.size());
        assert(r.ok);
        assert(r.header.featureData[0][0] == -200);
        assert(r.header.featureData[1][0] == 200);
        MessageVp9 msg{};
        Vp9ProbsSegment probs{};
        uint8_t map[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        uint8_t refs[3] = {0, 0, 0};
        assert(buildVp9Message(r.header, 0, map, refs, Vp9OutputFormat::P010, msg, probs));
        assert((probs.seg.featureData[0] & 0xFFFFu) == static_cast<uint16_t>(-200));
        assert((probs.seg.featureData[1] & 0xFFFFu) == 200u);
    }

    // End-to-end 4K DCI (4096x2160) VP9 Profile 2 (10-bit P010) over PhxBringupVcnTransport in
    // dynamic GPUVM mode: keyframe -> inter frame (BUG-3 fix) -> Annex B superframe
    // [hidden alt-ref + visible show_existing] (BUG-4 fix) -> 9-frame DPB rotation (BUG-2 fix) ->
    // BO drain=0.
    FakeKernel kernel;
    kernel.gpuVmAvailable = true;
    kernel.gpuVmPoolBytes = 1024ull << 20;
    kernel.paintOnSubmit = true;
    kernel.paintByte = 0x6D;

    UserClientConfig cfg{};
    cfg.codecFourcc = PHXN_VCN_CODEC_VP9;
    cfg.codedWidth = 4096u;
    cfg.codedHeight = 2160u;
    cfg.bitDepth = 10u;
    cfg.dpbSlots = gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_VP9, 4096u, 2160u, 10u, 8u,
                                          kernel.gpuVmPoolBytes);
    assert(cfg.dpbSlots == 8u);
    cfg.flags = PHXN_VCN_F_GPUVM_BO;
    cfg.waitTimeoutMs = 2000u;

    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
    assert(transport.open(cfg));
    Vp9Decoder::Config decCfg{};
    decCfg.preferP010For10Bit = true;
    decCfg.lowLatency = true;
    Vp9Decoder decoder(transport, decCfg);

    // Frame 0: Profile 2 10-bit keyframe.
    Vp9FrameSpec key{};
    key.profile = 2;
    key.bitDepth = 10;
    key.width = 4096;
    key.height = 2160;
    key.refreshFlags = 0xff;
    const auto keyBytes = makeVp9Frame(key);
    decoder.queuePts(500);
    assert(decoder.feedFrame(keyBytes.data(), keyBytes.size()) == 0);
    assert(decoder.outputFormat() == Vp9OutputFormat::P010);
    assert(decoder.bitDepth() == 10u);
    DecodedFrame out{};
    assert(decoder.popFrame(out) && out.pts == 500);
    assert(out.surface.lumaPitch == 8192u && out.surface.alignedHeight == 2176u);
    assert(out.cpu[0] == 0x6D);
    assert(decoder.releaseFrame(out.slotIndex));

    // Frame 1: Profile 2 10-bit inter frame (verifies h.bitDepth == 10 on inter frames!).
    Vp9FrameSpec inter{};
    inter.profile = 2;
    inter.bitDepth = 10;
    inter.inter = true;
    inter.showFrame = true;
    inter.width = 4096;
    inter.height = 2160;
    inter.refreshFlags = 0x02;
    const auto interBytes = makeVp9Frame(inter);
    decoder.queuePts(501);
    assert(decoder.feedFrame(interBytes.data(), interBytes.size()) == 0);
    assert(decoder.popFrame(out) && out.pts == 501);
    assert(decoder.releaseFrame(out.slotIndex));

    // Frame 2: Annex B superframe containing [hidden alt-ref (slot 2), visible show_existing(2)].
    // Caller queues ONE PTS for the superframe; visible output MUST receive PTS 502.
    Vp9FrameSpec altRef = inter;
    altRef.showFrame = false;
    altRef.refreshFlags = 0x04;
    Vp9FrameSpec showEx{};
    showEx.profile = 2;
    showEx.showExisting = true;
    showEx.frameToShow = 2;
    const auto superframe = makeVp9Superframe({makeVp9Frame(altRef), makeVp9Frame(showEx)}, 2);
    decoder.queuePts(502);
    assert(decoder.feedFrame(superframe.data(), superframe.size()) == 0);
    assert(decoder.popFrame(out) && out.pts == 502);
    assert(!decoder.popFrame(out));
    assert(decoder.releaseFrame(out.slotIndex));

    // Fill remaining ref slots 3..7 with distinct frames, then decode one more distinct frame to
    // prove 9-slot DPB never hits -EBUSY when all 8 ref slots hold distinct surfaces.
    for (uint32_t bit = 3; bit <= 8; bit++) {
        Vp9FrameSpec f = inter;
        f.refreshFlags = static_cast<uint8_t>(1u << (bit & 7u));
        const auto fBytes = makeVp9Frame(f);
        decoder.queuePts(static_cast<int64_t>(600 + bit));
        assert(decoder.feedFrame(fBytes.data(), fBytes.size()) == 0);
        assert(decoder.popFrame(out) && out.pts == static_cast<int64_t>(600 + bit));
        assert(decoder.releaseFrame(out.slotIndex));
    }

    assert(decoder.close() == 0);
    transport.close();

    // Strict BO drain=0 verification.
    assert(kernel.liveContexts == 0);
    assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
    for (const auto &kv : kernel.vcnBos)
        assert(!kv.second.live);
    for (const auto &kv : kernel.buffers)
        assert(!kv.second.live);
    freeKernel(kernel);
}

// ---- Test 5: VP9 Malformed / Unsupported / Superframe / Fuzz Rejection ---------------------

void testVp9RejectsUnsupportedAndMalformed() {
    // Profile 1, Profile 3, 12-bit Profile 2, RGB color space, >8192 dims.
    {
        Vp9FrameSpec bad{};
        bad.profile = 1;
        bad.bitDepth = 8;
        const auto b = makeVp9Frame(bad);
        Vp9Parser p;
        assert(!p.parseFrame(b.data(), b.size()).ok);
    }
    {
        Vp9FrameSpec bad{};
        bad.profile = 3;
        bad.bitDepth = 10;
        const auto b = makeVp9Frame(bad);
        Vp9Parser p;
        assert(!p.parseFrame(b.data(), b.size()).ok);
    }
    {
        Vp9FrameSpec bad{};
        bad.profile = 2;
        bad.bitDepth = 12;
        const auto b = makeVp9Frame(bad);
        Vp9Parser p;
        assert(!p.parseFrame(b.data(), b.size()).ok);
    }
    {
        Vp9FrameSpec bad{};
        bad.profile = 0;
        bad.colorSpace = 7; // RGB
        const auto b = makeVp9Frame(bad);
        Vp9Parser p;
        assert(!p.parseFrame(b.data(), b.size()).ok);
    }
    {
        Vp9FrameSpec bad{};
        bad.profile = 0;
        bad.width = 8193;
        bad.height = 2160;
        const auto b = makeVp9Frame(bad);
        Vp9Parser p;
        assert(!p.parseFrame(b.data(), b.size()).ok);
    }
    // Cross-bit-depth inter frame (Profile 0 inter referencing Profile 2 10-bit ref) must fail.
    {
        Vp9Parser p;
        Vp9FrameSpec k10{};
        k10.profile = 2;
        k10.bitDepth = 10;
        k10.width = 320;
        k10.height = 240;
        const auto b10 = makeVp9Frame(k10);
        assert(p.parseFrame(b10.data(), b10.size()).ok);

        Vp9FrameSpec i8{};
        i8.profile = 0;
        i8.bitDepth = 8;
        i8.inter = true;
        i8.width = 320;
        i8.height = 240;
        const auto b8 = makeVp9Frame(i8);
        assert(!p.parseFrame(b8.data(), b8.size()).ok);
    }
    // Malformed Annex B superframe indices must fail closed.
    {
        Vp9SuperframeSlice slices[8];
        uint32_t count = 0;
        // Trailing marker 0xC1 (2 frames, 1-byte lengths -> indexSize = 4) with mismatched leading byte.
        const uint8_t badLead[6] = {0xAA, 0xBB, 0x00, 1, 1, 0xC1};
        assert(!parseVp9SuperframeIndex(badLead, sizeof(badLead), slices, count));

        // Zero-size frame inside superframe.
        const uint8_t zeroFrame[5] = {0xAA, 0xC1, 0, 1, 0xC1};
        assert(!parseVp9SuperframeIndex(zeroFrame, sizeof(zeroFrame), slices, count));

        // Frame lengths summing beyond payload size.
        const uint8_t overflow[6] = {0xAA, 0xBB, 0xC1, 5, 5, 0xC1};
        assert(!parseVp9SuperframeIndex(overflow, sizeof(overflow), slices, count));

        // Truncated superframe shorter than indexSize.
        const uint8_t tiny[2] = {0xC1, 0xC1};
        assert(!parseVp9SuperframeIndex(tiny, sizeof(tiny), slices, count));
    }
    // Deterministic byte-mutation & truncation fuzzing (512 iterations) — 0 ASan/UBSan findings.
    {
        Vp9FrameSpec valid{};
        valid.profile = 2;
        valid.bitDepth = 10;
        valid.width = 320;
        valid.height = 240;
        const auto base = makeVp9Frame(valid);
        uint32_t rng = 0x13579BDFu;
        auto nextRand = [&]() -> uint32_t {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return rng;
        };
        for (uint32_t iter = 0; iter < 512u; iter++) {
            std::vector<uint8_t> fuzz = base;
            const uint32_t flips = 1u + (nextRand() % 4u);
            for (uint32_t k = 0; k < flips && !fuzz.empty(); k++)
                fuzz[nextRand() % fuzz.size()] ^= static_cast<uint8_t>(1u << (nextRand() & 7u));
            if ((iter & 3u) == 0 && fuzz.size() > 2u)
                fuzz.resize(1u + (nextRand() % (fuzz.size() - 1u)));
            Vp9SuperframeSlice slices[8];
            uint32_t n = 0;
            (void)parseVp9SuperframeIndex(fuzz.data(), fuzz.size(), slices, n);
            Vp9Parser fp;
            (void)fp.parseFrame(fuzz.data(), fuzz.size());
        }
    }
}

// ---- Test 6: av1C / vpcC Extradata Parsing, VT Routing & PixelBufferPlan -------------------

void testVtExtradataAndRouting() {
    vt::Registry reg;
    assert(vt::addVcnDecoderSet(reg, []() { return nullptr; }));

    // Valid vpcC v1: Profile 0 (8-bit 4:2:0) -> NV12; Profile 2 (10-bit 4:2:0) -> P010.
    {
        const uint8_t vpccP0[12] = {1, 0, 0, 0, 0, 51, static_cast<uint8_t>((8u << 4) | (1u << 1)),
                                    1, 1, 1, 0, 0};
        vt::FormatDescription fmt{};
        assert(vt::parseVpccConfig(vpccP0, sizeof(vpccP0), 3840u, 2160u, fmt));
        assert(fmt.profile == vt::Profile::Vp9Profile0 && fmt.bitDepth == 8u);
        const vt::RouteResult rr = reg.route(fmt);
        assert(rr.selected && reg.at(rr.index)->outputFormat == vt::PixelFormat::Nv12);
        vt::PixelBufferPlan plan{};
        assert(vt::computePixelBufferPlan(fmt, vt::PixelFormat::Nv12, plan));
        assert(plan.lumaStride == 3840u && plan.alignedHeight == 2176u);
    }
    {
        const uint8_t vpccP2[12] = {1, 0, 0, 0, 2, 51, static_cast<uint8_t>((10u << 4) | (0u << 1) | 1u),
                                    9, 16, 9, 0, 0};
        vt::FormatDescription fmt{};
        assert(vt::parseVpccConfig(vpccP2, sizeof(vpccP2), 4096u, 2160u, fmt));
        assert(fmt.profile == vt::Profile::Vp9Profile2 && fmt.bitDepth == 10u && fmt.fullRange);
        const vt::RouteResult rr = reg.route(fmt);
        assert(rr.selected && reg.at(rr.index)->outputFormat == vt::PixelFormat::P010);
        vt::PixelBufferPlan plan{};
        assert(vt::computePixelBufferPlan(fmt, vt::PixelFormat::P010, plan));
        assert(plan.lumaStride == 8192u && plan.alignedHeight == 2176u);
    }
    // Fail-closed vpcC rejections: Profile 1/3, 12-bit, 4:2:2/4:4:4, mismatched profile/depth,
    // bad version/flags, out-of-bounds initSize, zero/odd/oversized dims.
    {
        vt::FormatDescription fmt{};
        const uint8_t badProf1[12] = {1, 0, 0, 0, 1, 51, (8u << 4), 1, 1, 1, 0, 0};
        const uint8_t badProf3[12] = {1, 0, 0, 0, 3, 51, (10u << 4), 1, 1, 1, 0, 0};
        const uint8_t bad12Bit[12] = {1, 0, 0, 0, 2, 51, (12u << 4), 1, 1, 1, 0, 0};
        const uint8_t bad422[12] = {1, 0, 0, 0, 2, 51, (10u << 4) | (2u << 1), 1, 1, 1, 0, 0};
        const uint8_t badMismatch[12] = {1, 0, 0, 0, 0, 51, (10u << 4), 1, 1, 1, 0, 0};
        const uint8_t badInitSize[12] = {1, 0, 0, 0, 0, 51, (8u << 4), 1, 1, 1, 0, 4};
        const uint8_t badVer[12] = {0, 0, 0, 0, 0, 51, (8u << 4), 1, 1, 1, 0, 0};
        assert(!vt::parseVpccConfig(badProf1, sizeof(badProf1), 1920, 1080, fmt));
        assert(!vt::parseVpccConfig(badProf3, sizeof(badProf3), 1920, 1080, fmt));
        assert(!vt::parseVpccConfig(bad12Bit, sizeof(bad12Bit), 1920, 1080, fmt));
        assert(!vt::parseVpccConfig(bad422, sizeof(bad422), 1920, 1080, fmt));
        assert(!vt::parseVpccConfig(badMismatch, sizeof(badMismatch), 1920, 1080, fmt));
        assert(!vt::parseVpccConfig(badInitSize, sizeof(badInitSize), 1920, 1080, fmt));
        assert(!vt::parseVpccConfig(badVer, sizeof(badVer), 1920, 1080, fmt));
        assert(!vt::parseVpccConfig(badProf1, 11, 1920, 1080, fmt));
        const uint8_t goodP0[12] = {1, 0, 0, 0, 0, 51, (8u << 4), 1, 1, 1, 0, 0};
        assert(!vt::parseVpccConfig(goodP0, sizeof(goodP0), 0, 1080, fmt));
        assert(!vt::parseVpccConfig(goodP0, sizeof(goodP0), 1921, 1080, fmt));
        assert(vt::parseVpccConfig(goodP0, sizeof(goodP0), 8194, 2160, fmt));
        assert(!reg.route(fmt).selected); // >8192 rejected by VCN registry
    }

    // Valid av1C: Main 8-bit -> NV12, Main 10-bit -> P010.
    {
        const uint8_t av1c8[4] = {0x81, 0x0d, 0x0c, 0x00}; // prof=0, 8-bit, 4:2:0
        const uint8_t av1c10[4] = {0x81, 0x0d, 0x4c, 0x00}; // prof=0, 10-bit, 4:2:0
        vt::FormatDescription fmt{};
        assert(vt::parseAv1cConfig(av1c8, sizeof(av1c8), 3840u, 2160u, false, fmt));
        assert(fmt.bitDepth == 8u);
        auto rr = reg.route(fmt);
        assert(rr.selected && reg.at(rr.index)->outputFormat == vt::PixelFormat::Nv12);

        assert(vt::parseAv1cConfig(av1c10, sizeof(av1c10), 4096u, 2160u, true, fmt));
        assert(fmt.bitDepth == 10u && fmt.fullRange);
        rr = reg.route(fmt);
        assert(rr.selected && reg.at(rr.index)->outputFormat == vt::PixelFormat::P010);
        vt::PixelBufferPlan plan{};
        assert(vt::computePixelBufferPlan(fmt, vt::PixelFormat::P010, plan));
        assert(plan.lumaStride == 8192u && plan.alignedHeight == 2176u);
    }
    // Fail-closed av1C rejections: bad marker, Profile 1/2, 12-bit, monochrome, 4:2:2/4:4:4,
    // reserved chroma_sample_position==3, truncated buffer.
    {
        vt::FormatDescription fmt{};
        const uint8_t badMarker[4] = {0x80, 0x0d, 0x0c, 0x00};
        const uint8_t badProf1[4] = {0x81, (1u << 5) | 8u, 0x0c, 0x00};
        const uint8_t badProf2[4] = {0x81, (2u << 5) | 8u, 0x4c, 0x00};
        const uint8_t bad12Bit[4] = {0x81, 0x0d, 0x6c, 0x00};
        const uint8_t badMono[4] = {0x81, 0x0d, 0x1c, 0x00};
        const uint8_t bad444[4] = {0x81, 0x0d, 0x00, 0x00};
        const uint8_t bad422[4] = {0x81, 0x0d, 0x08, 0x00};
        const uint8_t badChromaPos[4] = {0x81, 0x0d, 0x0f, 0x00};
        assert(!vt::parseAv1cConfig(badMarker, sizeof(badMarker), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(badProf1, sizeof(badProf1), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(badProf2, sizeof(badProf2), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(bad12Bit, sizeof(bad12Bit), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(badMono, sizeof(badMono), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(bad444, sizeof(bad444), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(bad422, sizeof(bad422), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(badChromaPos, sizeof(badChromaPos), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(badMarker, 3, 1920, 1080, false, fmt));
        // av1C byte 3 reserved bits: bits 7..5 must be zero; when initial_presentation_delay_present
        // (bit 4) is 0, bits 3..0 are reserved and must also be zero.
        const uint8_t badByte3Low[4] = {0x81, 0x0d, 0x0c, 0x0f};
        const uint8_t badByte3High[4] = {0x81, 0x0d, 0x0c, 0x80};
        const uint8_t badByte3Both[4] = {0x81, 0x0d, 0x4c, 0x8f};
        const uint8_t delayPresent[4] = {0x81, 0x0d, 0x4c, 0x13};
        assert(!vt::parseAv1cConfig(badByte3Low, sizeof(badByte3Low), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(badByte3High, sizeof(badByte3High), 1920, 1080, false, fmt));
        assert(!vt::parseAv1cConfig(badByte3Both, sizeof(badByte3Both), 1920, 1080, false, fmt));
        assert(vt::parseAv1cConfig(delayPresent, sizeof(delayPresent), 1920, 1080, false, fmt));
        assert(fmt.bitDepth == 10u);
    }
}

// ---- Test 7: 4K 8-bit NV12 & 10-bit P010 AV1/VP9 VCN Message Packing + 8-bit Decode --------

void testAv1Vp9MessagePackingAnd8Bit4kDecode() {
    // ---- AV1 4K 8-bit NV12 & 10-bit P010 message / DPB packing ----
    {
        struct Case {
            uint32_t width;
            uint32_t height;
            uint8_t bitDepth;
            Av1OutputFormat outFmt;
            uint32_t expectedPitch;
            uint32_t expectedP010;
        };
        const Case cases[2] = {
            {3840u, 2160u, 8u, Av1OutputFormat::Nv12, 3840u, 0u},
            {4096u, 2160u, 10u, Av1OutputFormat::P010, 4096u, 1u},
        };
        for (const Case &c : cases) {
            Av1SeqSpec seq{};
            seq.maxWidth = c.width;
            seq.maxHeight = c.height;
            seq.bitDepth = c.bitDepth;
            Av1FrameSpec key{};
            key.frameType = 0;
            key.showFrame = true;
            const auto sample = makeAv1FrameSample(seq, key, true);
            Av1Parser parser;
            const auto r = parser.parseSample(sample.data(), sample.size());
            assert(r.ok && r.hasFrame);
            MessageAv1 msg{};
            Av1SegmentFg segFg{};
            uint8_t refMap[8] = {0, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f};
            assert(buildAv1Message(parser.sequenceHeader(), r.header, 0, refMap, c.outFmt,
                                   kAv1Ver1, msg, segFg));
            assert(msg.p010Mode == c.expectedP010);
            assert(msg.bitDepthLumaMinus8 == c.bitDepth - 8u);
            if (c.bitDepth == 8u) {
                assert(msg.msbMode == 0 && msg.luma10to8 == 0 && msg.chroma10to8 == 0);
            } else {
                assert(msg.msbMode == 1 && msg.luma10to8 == 0 && msg.chroma10to8 == 0);
            }

            // Pack into a full VCN 4.0.2 decode command and inspect MessageDecode pitches.
            SessionParams params{};
            params.codec = Codec::Av1;
            params.maxWidth = c.width;
            params.maxHeight = c.height;
            params.maxNumRef = 8u;
            params.streamHandle = 3u;
            params.maxBitDepth = c.bitDepth;
            const Surface target = c.bitDepth == 10u
                                       ? makeLinearP010Surface(0x8020000000ull, c.width, c.height, 64u)
                                       : makeLinearNv12Surface(0x8020000000ull, c.width, c.height, 64u);
            const Surface ref = c.bitDepth == 10u
                                    ? makeLinearP010Surface(0x8040000000ull, c.width, c.height, 64u)
                                    : makeLinearNv12Surface(0x8040000000ull, c.width, c.height, 64u);
            uint32_t refIds[1] = {0};
            Picture pic{};
            pic.width = r.header.upscaledWidth;
            pic.height = r.header.frameHeight;
            pic.bitstreamVa = 0x8100000000ull;
            pic.bitstreamSize = 128u;
            pic.curId = 0u;
            pic.target = target;
            pic.refs = &ref;
            pic.refIds = refIds;
            pic.numRefs = 1u;
            pic.av1 = &msg;
            pic.av1SegmentFg = &segFg;
            pic.dpbArraySize = 8u;
            std::vector<uint8_t> embedded(embeddedSize(params), 0);
            std::vector<uint32_t> ib(kMaxDecodeCmdDwords, 0);
            const BuildResult br = buildDecodeCommand(params, pic, 0x8000000000ull,
                                                      0x8010000000ull, embedded.data(),
                                                      static_cast<uint32_t>(embedded.size()),
                                                      ib.data(),
                                                      static_cast<uint32_t>(ib.size()));
            assert(br.status == 0 && br.msgBytes > 0 && br.ibDwords > 0);
            MessageDecode decode{};
            memcpy(&decode, embedded.data() + embeddedDecodeOffset(), sizeof(decode));
            assert(decode.streamType == kCodecAv1);
            assert(decode.dtPitch == c.expectedPitch);
            assert(decode.dtUvPitch == c.expectedPitch / 2u);
            assert(decode.dbPitch == c.expectedPitch);
            assert(decode.dbPitchUv == c.expectedPitch / 2u);
            assert(decode.dbAlignedHeight == 2176u);
            assert(decode.hwCtxtSize == av1HwContextSize(kAv1Ver1));
        }
    }

    // ---- VP9 Profile 0 (8-bit NV12) & Profile 2 (10-bit P010) 4K message / DPB packing ----
    {
        struct Case {
            uint8_t profile;
            uint8_t bitDepth;
            uint32_t width;
            uint32_t height;
            Vp9OutputFormat outFmt;
            uint32_t expectedPitch;
            uint32_t expectedP010;
        };
        const Case cases[2] = {
            {0u, 8u, 3840u, 2160u, Vp9OutputFormat::Nv12, 3840u, 0u},
            {2u, 10u, 4096u, 2160u, Vp9OutputFormat::P010, 4096u, 1u},
        };
        for (const Case &c : cases) {
            Vp9FrameSpec key{};
            key.profile = c.profile;
            key.bitDepth = c.bitDepth;
            key.width = c.width;
            key.height = c.height;
            const auto sample = makeVp9Frame(key);
            Vp9Parser parser;
            const auto r = parser.parseFrame(sample.data(), sample.size());
            assert(r.ok);
            MessageVp9 msg{};
            Vp9ProbsSegment probs{};
            uint8_t refMap[8] = {0, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f};
            uint8_t frameRefs[3] = {0, 0x7f, 0x7f};
            assert(buildVp9Message(r.header, 0, refMap, frameRefs, c.outFmt, msg, probs));
            assert(msg.p010Mode == c.expectedP010);
            assert(msg.bitDepthLumaMinus8 == c.bitDepth - 8u);
            assert(msg.bitDepthChromaMinus8 == c.bitDepth - 8u);
            assert(msg.chromaFormat == 1u);
            if (c.bitDepth == 8u) {
                assert(msg.msbMode == 0 && msg.luma10to8 == 0 && msg.chroma10to8 == 0);
            } else {
                assert(msg.msbMode == 1 && msg.luma10to8 == 0 && msg.chroma10to8 == 0);
            }

            SessionParams params{};
            params.codec = Codec::Vp9;
            params.maxWidth = c.width;
            params.maxHeight = c.height;
            params.maxNumRef = 8u;
            params.streamHandle = 3u;
            params.maxBitDepth = c.bitDepth;
            const Surface target = c.bitDepth == 10u
                                       ? makeLinearP010Surface(0x8020000000ull, c.width, c.height, 64u)
                                       : makeLinearNv12Surface(0x8020000000ull, c.width, c.height, 64u);
            const Surface ref = c.bitDepth == 10u
                                    ? makeLinearP010Surface(0x8040000000ull, c.width, c.height, 64u)
                                    : makeLinearNv12Surface(0x8040000000ull, c.width, c.height, 64u);
            uint32_t refIds[1] = {0};
            Picture pic{};
            pic.width = r.header.width;
            pic.height = r.header.height;
            pic.bitstreamVa = 0x8100000000ull;
            pic.bitstreamSize = 64u;
            pic.curId = 0u;
            pic.target = target;
            pic.refs = &ref;
            pic.refIds = refIds;
            pic.numRefs = 1u;
            pic.vp9 = &msg;
            pic.vp9Probs = &probs;
            pic.dpbArraySize = 8u;
            std::vector<uint8_t> embedded(embeddedSize(params), 0);
            std::vector<uint32_t> ib(kMaxDecodeCmdDwords, 0);
            const BuildResult br = buildDecodeCommand(params, pic, 0x8000000000ull,
                                                      0x8010000000ull, embedded.data(),
                                                      static_cast<uint32_t>(embedded.size()),
                                                      ib.data(),
                                                      static_cast<uint32_t>(ib.size()));
            assert(br.status == 0 && br.msgBytes > 0 && br.ibDwords > 0);
            MessageDecode decode{};
            memcpy(&decode, embedded.data() + embeddedDecodeOffset(), sizeof(decode));
            assert(decode.streamType == kCodecVp9);
            assert(decode.dtPitch == c.expectedPitch);
            assert(decode.dtUvPitch == c.expectedPitch / 2u);
            assert(decode.dbPitch == c.expectedPitch);
            assert(decode.dbPitchUv == c.expectedPitch / 2u);
            assert(decode.dbAlignedHeight == 2176u);
            assert(decode.hwCtxtSize == vp9HwContextSize(c.bitDepth));
        }
    }

    // ---- AV1 4K 8-bit NV12 (3840x2160) end-to-end dynamic GPUVM decode + drain=0 ----
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 1024ull << 20;
        kernel.paintOnSubmit = true;
        kernel.paintByte = 0x2E;

        UserClientConfig cfg{};
        cfg.codecFourcc = PHXN_VCN_CODEC_AV1;
        cfg.codedWidth = 3840u;
        cfg.codedHeight = 2160u;
        cfg.bitDepth = 8u;
        cfg.dpbSlots = 8u;
        cfg.flags = PHXN_VCN_F_GPUVM_BO;
        cfg.waitTimeoutMs = 2000u;

        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(cfg));
        Av1Decoder decoder(transport);
        Av1SeqSpec seq{};
        seq.maxWidth = 3840u;
        seq.maxHeight = 2160u;
        seq.bitDepth = 8u;
        Av1FrameSpec key{};
        key.frameType = 0;
        key.showFrame = true;
        const auto sample = makeAv1FrameSample(seq, key, true);
        decoder.queuePts(42);
        assert(decoder.feedFrame(sample.data(), sample.size()) == 0);
        assert(decoder.outputFormat() == Av1OutputFormat::Nv12);
        assert(decoder.bitDepth() == 8u);
        DecodedFrame out{};
        assert(decoder.popFrame(out) && out.pts == 42);
        assert(out.surface.lumaPitch == 3840u && out.surface.alignedHeight == 2176u);
        assert(out.surface.size() == linearNv12SurfaceBytes(3840u, 2160u, 64u));
        assert(out.cpu[0] == 0x2E);
        assert(decoder.releaseFrame(out.slotIndex));
        assert(decoder.close() == 0);
        transport.close();
        assert(kernel.liveContexts == 0);
        assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
        for (const auto &kv : kernel.vcnBos)
            assert(!kv.second.live);
        for (const auto &kv : kernel.buffers)
            assert(!kv.second.live);
        freeKernel(kernel);
    }

    // ---- VP9 Profile 0 4K 8-bit NV12 (3840x2160) end-to-end dynamic GPUVM decode + drain=0 ----
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 1024ull << 20;
        kernel.paintOnSubmit = true;
        kernel.paintByte = 0x7B;

        UserClientConfig cfg{};
        cfg.codecFourcc = PHXN_VCN_CODEC_VP9;
        cfg.codedWidth = 3840u;
        cfg.codedHeight = 2160u;
        cfg.bitDepth = 8u;
        cfg.dpbSlots = 8u;
        cfg.flags = PHXN_VCN_F_GPUVM_BO;
        cfg.waitTimeoutMs = 2000u;

        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(cfg));
        Vp9Decoder decoder(transport);
        Vp9FrameSpec key{};
        key.profile = 0;
        key.bitDepth = 8;
        key.width = 3840;
        key.height = 2160;
        const auto sample = makeVp9Frame(key);
        decoder.queuePts(84);
        assert(decoder.feedFrame(sample.data(), sample.size()) == 0);
        assert(decoder.outputFormat() == Vp9OutputFormat::Nv12);
        assert(decoder.bitDepth() == 8u);
        DecodedFrame out{};
        assert(decoder.popFrame(out) && out.pts == 84);
        assert(out.surface.lumaPitch == 3840u && out.surface.alignedHeight == 2176u);
        assert(out.surface.size() == linearNv12SurfaceBytes(3840u, 2160u, 64u));
        assert(out.cpu[0] == 0x7B);
        assert(decoder.releaseFrame(out.slotIndex));
        assert(decoder.close() == 0);
        transport.close();
        assert(kernel.liveContexts == 0);
        assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
        for (const auto &kv : kernel.vcnBos)
            assert(!kv.second.live);
        for (const auto &kv : kernel.buffers)
            assert(!kv.second.live);
        freeKernel(kernel);
    }
}

// ---- Test 8: Synthetic 1080p AV1 8/10-bit Keyframes, Pre-Submission Validation & Old Bug ------

void testAv1Synthetic1080pKeyframesAndPreSubmitValidation() {
    // Exact historical probe bytes that wedged VCN 4.0.2 10-bit decode on the 780M: a 12-byte
    // sequence header with NO mandatory trailing_bits() 1 bit (syntax consumes all 96 bits) plus an
    // OBU_FRAME whose 16 tile bytes were the ASCII run 0x50..0x5f. The 8-bit twin has the same
    // structural defects (byte 12 is 0x00 instead of 0x80 for high_bitdepth).
    const uint8_t oldSynthetic10[40] = {
        0x0a, 0x0c, 0x00, 0x00, 0x00, 0x2f, 0xf8, 0x3b, 0xf8, 0x21, 0xb8, 0x04, 0x10, 0x80,
        0x32, 0x18, 0x10, 0x11, 0x90, 0x02, 0x8a, 0x28, 0xa0, 0x00, 0x50, 0x51, 0x52, 0x53,
        0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f,
    };
    const uint8_t oldSynthetic8[40] = {
        0x0a, 0x0c, 0x00, 0x00, 0x00, 0x2f, 0xf8, 0x3b, 0xf8, 0x21, 0xb8, 0x04, 0x10, 0x00,
        0x32, 0x18, 0x10, 0x11, 0x90, 0x02, 0x8a, 0x28, 0xa0, 0x00, 0x50, 0x51, 0x52, 0x53,
        0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f,
    };
    {
        Av1Parser p10;
        assert(!p10.parseSample(oldSynthetic10, sizeof(oldSynthetic10)).ok);
        Av1Parser p8;
        assert(!p8.parseSample(oldSynthetic8, sizeof(oldSynthetic8)).ok);
    }

    // 1. Exact parser + VCN message invariants for the embedded spec-valid 1080p keyframes.
    struct KfCase {
        const uint8_t *data;
        size_t size;
        uint8_t bitDepth;
        uint32_t tileSize;
    };
    const KfCase kfs[2] = {
        {kAv1Keyframe1080p8, kAv1Keyframe1080p8Size, 8u, 739u},
        {kAv1Keyframe1080p10, kAv1Keyframe1080p10Size, 10u, 853u},
    };
    for (const KfCase &k : kfs) {
        Av1Parser parser;
        const Av1Parser::Result r = parser.parseSample(k.data, k.size);
        assert(r.ok && r.hasFrame && !r.needsTileGroup && !r.header.showExisting);
        const Av1SequenceHeader &seq = parser.sequenceHeader();
        assert(seq.valid && seq.profile == 0u);
        assert(seq.bitDepth == k.bitDepth);
        assert(seq.highBitdepth == (k.bitDepth == 10u));
        assert(!seq.twelveBit && !seq.monoChrome);
        assert(seq.subsamplingX && seq.subsamplingY);
        assert(!seq.colorRange && !seq.separateUvDeltaQ && !seq.filmGrainParamsPresent);
        assert(seq.maxFrameWidth == 1920u && seq.maxFrameHeight == 1080u);
        assert(!seq.use128x128Superblock);
        assert(seq.enableOrderHint && seq.orderHintBits == 7u);
        assert(!seq.enableSuperres && seq.enableCdef && !seq.enableRestoration);

        const Av1FrameHeader &h = r.header;
        assert(h.valid && h.frameType == 0u && h.showFrame);
        assert(h.upscaledWidth == 1920u && h.frameWidth == 1920u && h.frameHeight == 1080u);
        assert(h.tileCols == 1u && h.tileRows == 1u);
        assert(h.tileDataOffset == 23u);
        assert(h.tileDataSize == k.tileSize);
        assert(h.tileOffsets[0] == 23u && h.tileSizes[0] == k.tileSize);
        assert(h.nextTileIdx == 1u);
        assert(h.headerBitSize == 33u && h.uncompressedHeaderSize == 5u);
        assert(h.baseQIdx == 0u && h.codedLossless && h.allLossless && h.txMode == 0u);
        assert(!h.useSuperres);

        MessageAv1 msg{};
        Av1SegmentFg segFg{};
        uint8_t refMap[8] = {0, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f};
        const Av1OutputFormat outFmt =
            k.bitDepth == 10u ? Av1OutputFormat::P010 : Av1OutputFormat::Nv12;
        assert(buildAv1Message(seq, h, 0u, refMap, outFmt, kAv1Ver1, msg, segFg));
        assert(msg.profile == 0u && msg.frameType == 0u);
        assert(msg.width == 1920u && msg.height == 1080u);
        assert(msg.maxWidth == 1920u && msg.maxHeight == 1080u);
        assert(msg.superresUpscaledWidth == 1920u);
        assert(msg.tileCols == 1u && msg.tileRows == 1u);
        assert(msg.tileInfo[0].offset == 23u && msg.tileInfo[0].size == k.tileSize);
        assert(msg.uncompressedHeaderSize == 5u && msg.codedLossless == 1u);
        assert(msg.baseQindex == 0u && msg.txMode == 0u);
        assert(msg.bitDepthLumaMinus8 == k.bitDepth - 8u);
        assert(msg.bitDepthChromaMinus8 == k.bitDepth - 8u);
        assert(msg.chromaFormat == 1u);
        assert(msg.p010Mode == (k.bitDepth == 10u ? 1u : 0u));
        assert(msg.msbMode == (k.bitDepth == 10u ? 1u : 0u));
        assert(msg.luma10to8 == 0u && msg.chroma10to8 == 0u);
    }

    // 2. End-to-end 1920x1080 10-bit P010 decode over dynamic GPUVM FakeKernel: 1 picture decoded,
    //    no timeout/fault, and BO drain=0 on close.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 1024ull << 20;
        kernel.paintOnSubmit = true;
        kernel.paintByte = 0xC3;

        UserClientConfig cfg{};
        cfg.codecFourcc = PHXN_VCN_CODEC_AV1;
        cfg.codedWidth = 1920u;
        cfg.codedHeight = 1080u;
        cfg.bitDepth = 10u;
        cfg.dpbSlots = 8u;
        cfg.flags = PHXN_VCN_F_GPUVM_BO;
        cfg.waitTimeoutMs = 2000u;

        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(cfg));
        assert(transport.gpuVmBo());

        Av1Decoder::Config decCfg{};
        decCfg.preferP010For10Bit = true;
        decCfg.lowLatency = true;
        decCfg.expectedWidth = 1920u;
        decCfg.expectedHeight = 1080u;
        decCfg.expectedBitDepth = 10u;
        Av1Decoder decoder(transport, decCfg);
        decoder.queuePts(1950);
        assert(decoder.feedFrame(kAv1Keyframe1080p10, kAv1Keyframe1080p10Size) == 0);
        assert(decoder.outputFormat() == Av1OutputFormat::P010);
        assert(decoder.bitDepth() == 10u);
        assert(decoder.picturesDecoded() == 1u);
        assert(!decoder.isFaulted() && transport.fault() == 0);

        DecodedFrame out{};
        assert(decoder.popFrame(out));
        assert(out.pts == 1950 && out.crop.width == 1920u && out.crop.height == 1080u);
        assert(out.surface.lumaPitch == 3840u && out.surface.alignedHeight == 1088u);
        assert(out.surface.size() == linearP010SurfaceBytes(1920u, 1080u, 64u));
        assert(out.cpu[0] == 0xC3);
        assert(decoder.releaseFrame(out.slotIndex));

        // 3. Valid session followed by malformed/mismatched samples: fail closed BEFORE any new
        //    VCN ring submission or BO allocation, without faulting the healthy session.
        const auto countSel = [&](uint32_t selector) -> size_t {
            return static_cast<size_t>(
                std::count(kernel.selectors.begin(), kernel.selectors.end(), selector));
        };
        const size_t selBefore = kernel.selectors.size();
        const size_t bosBefore = kernel.createdVcnBos.size();
        const size_t boIoBefore = kernel.vcnBoIos.size();
        const size_t submitsBefore = countSel(PHXN_SEL_VCN_SUBMIT);
        const size_t waitsBefore = countSel(PHXN_SEL_VCN_WAIT);

        // Missing sequence_header_obu() trailing_bits() 1 bit.
        std::vector<uint8_t> missingSeqTrail(kAv1Keyframe1080p10,
                                             kAv1Keyframe1080p10 + kAv1Keyframe1080p10Size);
        missingSeqTrail[14] = 0x00u;
        assert(decoder.feedFrame(missingSeqTrail.data(), missingSeqTrail.size()) == -EINVAL);

        // Nonzero OBU_FRAME byte_alignment() pad bit after the 33-bit uncompressed header.
        std::vector<uint8_t> nonzeroPad(kAv1Keyframe1080p10,
                                        kAv1Keyframe1080p10 + kAv1Keyframe1080p10Size);
        nonzeroPad[22] |= 0x01u;
        assert(decoder.feedFrame(nonzeroPad.data(), nonzeroPad.size()) == -EINVAL);

        // Valid 8-bit keyframe into a decoder negotiated for 10-bit must be rejected pre-submit.
        assert(decoder.feedFrame(kAv1Keyframe1080p8, kAv1Keyframe1080p8Size) == -EINVAL);

        assert(decoder.picturesDecoded() == 1u);
        assert(!decoder.isFaulted() && transport.fault() == 0);
        assert(kernel.selectors.size() == selBefore);
        assert(kernel.createdVcnBos.size() == bosBefore);
        assert(kernel.vcnBoIos.size() == boIoBefore);
        assert(countSel(PHXN_SEL_VCN_SUBMIT) == submitsBefore);
        assert(countSel(PHXN_SEL_VCN_WAIT) == waitsBefore);

        assert(decoder.close() == 0);
        transport.close();
        assert(kernel.liveContexts == 0);
        assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
        for (const auto &kv : kernel.vcnBos)
            assert(!kv.second.live);
        for (const auto &kv : kernel.buffers)
            assert(!kv.second.live);
        freeKernel(kernel);
    }

    // 4. Old malformed 40-byte synthetic 8/10-bit probe samples (and the original bad av1C byte 3
    //    0x0f pattern) are rejected at the parser before any VCN_CTX/BO/SUBMIT selector is issued.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 1024ull << 20;

        UserClientConfig cfg{};
        cfg.codecFourcc = PHXN_VCN_CODEC_AV1;
        cfg.codedWidth = 1920u;
        cfg.codedHeight = 1080u;
        cfg.bitDepth = 10u;
        cfg.dpbSlots = 8u;
        cfg.flags = PHXN_VCN_F_GPUVM_BO;
        cfg.waitTimeoutMs = 2000u;

        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(cfg));

        const auto countSel = [&](uint32_t selector) -> size_t {
            return static_cast<size_t>(
                std::count(kernel.selectors.begin(), kernel.selectors.end(), selector));
        };
        const size_t selBefore = kernel.selectors.size();
        const size_t bosBefore = kernel.createdVcnBos.size();
        const size_t boIoBefore = kernel.vcnBoIos.size();
        const size_t submitsBefore = countSel(PHXN_SEL_VCN_SUBMIT);
        const size_t waitsBefore = countSel(PHXN_SEL_VCN_WAIT);
        const size_t ctxBefore = countSel(PHXN_SEL_VCN_CTX);

        Av1Decoder::Config decCfg{};
        decCfg.expectedWidth = 1920u;
        decCfg.expectedHeight = 1080u;
        decCfg.expectedBitDepth = 10u;
        Av1Decoder decoder(transport, decCfg);
        assert(decoder.feedFrame(oldSynthetic10, sizeof(oldSynthetic10)) == -EINVAL);
        assert(decoder.feedFrame(oldSynthetic8, sizeof(oldSynthetic8)) == -EINVAL);
        assert(!decoder.isOpen());
        assert(!decoder.isFaulted());
        assert(decoder.picturesDecoded() == 0u);
        assert(kernel.selectors.size() == selBefore);
        assert(kernel.createdVcnBos.size() == bosBefore);
        assert(kernel.vcnBoIos.size() == boIoBefore);
        assert(countSel(PHXN_SEL_VCN_SUBMIT) == submitsBefore);
        assert(countSel(PHXN_SEL_VCN_WAIT) == waitsBefore);
        assert(countSel(PHXN_SEL_VCN_CTX) == ctxBefore);

        // Expected-format mismatch (width/height/depth) rejects valid keyframes pre-submission.
        {
            Av1Decoder::Config mismatchDepth = decCfg;
            mismatchDepth.expectedBitDepth = 8u;
            Av1Decoder d(transport, mismatchDepth);
            assert(d.feedFrame(kAv1Keyframe1080p10, kAv1Keyframe1080p10Size) == -EINVAL);
            assert(!d.isOpen() && !d.isFaulted());
            assert(kernel.selectors.size() == selBefore);
            assert(kernel.createdVcnBos.size() == bosBefore);
        }
        {
            Av1Decoder::Config mismatchWidth = decCfg;
            mismatchWidth.expectedWidth = 1280u;
            Av1Decoder d(transport, mismatchWidth);
            assert(d.feedFrame(kAv1Keyframe1080p10, kAv1Keyframe1080p10Size) == -EINVAL);
            assert(!d.isOpen() && !d.isFaulted());
            assert(kernel.selectors.size() == selBefore);
            assert(kernel.createdVcnBos.size() == bosBefore);
        }
        {
            Av1Decoder::Config mismatch8 = decCfg;
            mismatch8.expectedBitDepth = 10u;
            Av1Decoder d(transport, mismatch8);
            assert(d.feedFrame(kAv1Keyframe1080p8, kAv1Keyframe1080p8Size) == -EINVAL);
            assert(!d.isOpen() && !d.isFaulted());
            assert(kernel.selectors.size() == selBefore);
            assert(kernel.createdVcnBos.size() == bosBefore);
        }

        assert(decoder.close() == 0);
        transport.close();
        assert(kernel.liveContexts == 0);
        assert(kernel.createdVcnBos.size() == kernel.freedVcnBos.size());
        for (const auto &kv : kernel.vcnBos)
            assert(!kv.second.live);
        for (const auto &kv : kernel.buffers)
            assert(!kv.second.live);
        freeKernel(kernel);
    }

    // 5. Structural malformed variants of the valid 10-bit keyframe all fail closed in Av1Parser.
    {
        std::vector<uint8_t> truncated(kAv1Keyframe1080p10,
                                       kAv1Keyframe1080p10 + kAv1Keyframe1080p10Size - 10u);
        Av1Parser p;
        assert(!p.parseSample(truncated.data(), truncated.size()).ok);

        std::vector<uint8_t> missingTrail(kAv1Keyframe1080p10,
                                          kAv1Keyframe1080p10 + kAv1Keyframe1080p10Size);
        missingTrail[14] = 0x00u;
        Av1Parser p2;
        assert(!p2.parseSample(missingTrail.data(), missingTrail.size()).ok);

        std::vector<uint8_t> nonzeroPad(kAv1Keyframe1080p10,
                                        kAv1Keyframe1080p10 + kAv1Keyframe1080p10Size);
        nonzeroPad[22] |= 0x01u;
        Av1Parser p3;
        assert(!p3.parseSample(nonzeroPad.data(), nonzeroPad.size()).ok);

        std::vector<uint8_t> nonEmptyDelim(kAv1Keyframe1080p10,
                                           kAv1Keyframe1080p10 + kAv1Keyframe1080p10Size);
        nonEmptyDelim[1] = 0x01u;
        Av1Parser p4;
        assert(!p4.parseSample(nonEmptyDelim.data(), nonEmptyDelim.size()).ok);

        // Reserved OBU types 0, 9, 12 must be rejected rather than skipped.
        for (uint8_t obuHeader : {uint8_t(0x02), uint8_t(0x4a), uint8_t(0x62)}) {
            std::vector<uint8_t> reserved(kAv1Keyframe1080p10,
                                          kAv1Keyframe1080p10 + kAv1Keyframe1080p10Size);
            reserved[0] = obuHeader;
            reserved[1] = 0x00u;
            Av1Parser pr;
            assert(!pr.parseSample(reserved.data(), reserved.size()).ok);
        }

        // Trailing bytes after the completed OBU_FRAME must be rejected.
        std::vector<uint8_t> trailing(kAv1Keyframe1080p10,
                                      kAv1Keyframe1080p10 + kAv1Keyframe1080p10Size);
        trailing.push_back(0x00u);
        Av1Parser p5;
        assert(!p5.parseSample(trailing.data(), trailing.size()).ok);

        // OBU_FRAME with a zero-length tile payload (payload size == 5-byte header only).
        std::vector<uint8_t> zeroTile(kAv1Keyframe1080p10, kAv1Keyframe1080p10 + 23u);
        zeroTile[16] = 0x05u;
        zeroTile[17] = 0x00u;
        Av1Parser p6;
        assert(!p6.parseSample(zeroTile.data(), zeroTile.size()).ok);
    }
}

} // namespace

int main() {
    testAv14k10BitDynamicGpuVmEndToEnd();
    testAv1DpbRotationAndFeatures();
    testAv1RejectsUnsupportedAndMalformed();
    testVp9Profile0And2Hardening();
    testVp9RejectsUnsupportedAndMalformed();
    testVtExtradataAndRouting();
    testAv1Vp9MessagePackingAnd8Bit4kDecode();
    testAv1Synthetic1080pKeyframesAndPreSubmitValidation();
    printf("test_phx_av1_vp9_hardening: all tests passed\n");
    return 0;
}
