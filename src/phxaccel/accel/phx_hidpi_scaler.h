// phx_hidpi_scaler.h: the DCN 3.1.4 DPP0 DSCL plan for an above-native HiDPI backing
// (2880x1800 source -> 2560x1600 recout), and its register sequence.
//
// STATUS: offline, unverified on hardware. Nothing in PhxAMDFB calls programScaler(); the
// mode model keeps scaled desktops refused because presenting one needs two things this
// build does not have:
//   L1  a GPU-readable scan-out surface. d182's display pipe copies each finished frame by CPU
//       into the firmware's GOP surface; HUBP has no surface address of ours to fetch. The
//       zero-copy stack (815102c lineage, not in d182) is what would supply one.
//   L2  this DSCL programming, and L3 acceptance that the pipe actually scans the scaled
//       output. The sequence below mirrors Linux v6.17 but has only FakeMMIO tests.
//
// Provenance (all read 2026-11/12 from a sparse clone of Linux v6.17):
//   drivers/gpu/drm/amd/display/dc/dpp/dcn10/dcn10_dpp_dscl.c
//     dpp1_dscl_set_scaler_manual_scale, dpp1_dscl_set_recout, dpp1_dscl_set_lb,
//     dpp1_dscl_set_manual_ratio_init, dpp1_dscl_set_scl_filter,
//     dpp1_dscl_set_scaler_filter, dpp1_dscl_find_lb_memory_config, dpp1_dscl_is_lb_conf_valid
//   drivers/gpu/drm/amd/display/dc/dpp/dcn20/dcn20_dpp.c   dscl2_calc_lb_num_partitions
//   drivers/gpu/drm/amd/display/dc/dpp/dcn30/dcn30_dpp.c   dpp3_get_optimal_number_of_taps
//   drivers/gpu/drm/amd/display/dc/core/dc_resource.c      calculate_scaling_ratios,
//                                                          calculate_init_and_vp
//   drivers/gpu/drm/amd/display/dc/dce/dce_scl_filters.c   get_filter_4tap_64p,
//                                                          filter_4tap_64p_116
//   drivers/gpu/drm/amd/include/asic_reg/dcn/dcn_3_1_4_offset.h / dcn_3_1_4_sh_mask.h
//     DSCL0_*, HUBP0_*, HUBPREQ0_* offsets, BASE_IDX 2, and the field masks below.
// The Linux display code is MIT ("Permission is hereby granted, free of charge..." in each
// file's header, Copyright Advanced Micro Devices, Inc.). This adaptation keeps the arithmetic
// and register order; it is not a copy of the DC plumbing.
//
// HUBP and update/flip, not programmed here (the L1 boundary):
//   source viewport  DCSURF_PRI_VIEWPORT_START/_DIMENSION (+ _C)   (HUBP0, 0x05e9/0x05ea)
//   surface          DCSURF_PRIMARY_SURFACE_ADDRESS/_HIGH, DCSURF_SURFACE_PITCH (HUBPREQ0,
//                    0x060a/0x060b/0x0607) -- needs a display-engine-readable GPU address and
//                    the page tables/TLB invalidation of the zero-copy stack.
//   deadline         DST_DIMENSIONS / DST_AFTER_SCALER are DLG deadline registers sourced from
//                    DML (refcyc_per_htotal, refcyc_x_after_scaler, dst_y_after_scaler), not the
//                    source viewport; see src/amd/phx_dcn314_prog_regs.h and phx_dcn314_plan.h.
//                    A 2880x1800->2560x1600 DML plan has not been produced here.
//   latch            HUBP surface address is latched with the OTG master update lock
//                    (OTG0_OTG_MASTER_UPDATE_LOCK, 0x0504a) plus a flip; DSCL registers are
//                    double-buffered by the DPP and latch at the frame boundary.
// Before any hardware attempt: DPPCLK for DPP0 must be on and the pipe blanked or the
// registers will not be retained; neither is established by this header.
//
// No IOKit, no allocation, no MMIO: pure C++17 exercised by host tests with a fake MMIO.
#pragma once
#include <stdint.h>

namespace phx {
namespace hidpi {

// DCN 3.1.4 segment 2 base on this ASIC; every offset below is added to it (BASE_IDX 2 in
// dcn_3_1_4_offset.h). DPP0 is used because OTG0/DPP0 is the pipe the firmware lit.
inline constexpr uint32_t kDcnSegment2 = 0x34c0;
inline constexpr uint32_t kDppInstanceStride = 0x16b;   // DPP0..3, from regDSCL0/regDSCL1

// DSCL0 register offsets (dcn_3_1_4_offset.h, regDSCL0_*).
enum : uint32_t {
    kSclCoefRamTapSelect = 0x0cf9,
    kSclCoefRamTapData = 0x0cfa,
    kSclMode = 0x0cfb,
    kSclTapControl = 0x0cfc,
    kDsclControl = 0x0cfd,
    kDscl2TapControl = 0x0cfe,
    kSclHorzFilterScaleRatio = 0x0d00,
    kSclHorzFilterInit = 0x0d01,
    kSclHorzFilterScaleRatioC = 0x0d02,
    kSclHorzFilterInitC = 0x0d03,
    kSclVertFilterScaleRatio = 0x0d04,
    kSclVertFilterInit = 0x0d05,
    kSclVertFilterInitBot = 0x0d06,
    kSclVertFilterScaleRatioC = 0x0d07,
    kSclVertFilterInitC = 0x0d08,
    kSclVertFilterInitBotC = 0x0d09,
    kSclBlackColor = 0x0d0a,
    kDsclAutocal = 0x0d0c,
    kRecoutStart = 0x0d11,
    kRecoutSize = 0x0d12,
    kMpcSize = 0x0d13,
    kLbDataFormat = 0x0d14,
    kLbMemoryCtrl = 0x0d15,
};

// Field positions (dcn_3_1_4_sh_mask.h, DSCL0_*).
enum : uint32_t {
    kDsclModeShift = 0, kDsclModeMask = 0x7,
    kCoefRamSelectShift = 8, kCoefRamSelectMask = 0x100,
    kChromaCoefModeShift = 16, kChromaCoefModeMask = 0x10000,
    kBoundaryModeMask = 0x1,
    kTapSelectPairShift = 0, kTapSelectPairMask = 0x3,
    kTapSelectPhaseShift = 8, kTapSelectPhaseMask = 0x3f00,
    kTapSelectTypeShift = 16, kTapSelectTypeMask = 0x70000,
    kTapDataEvenMask = 0x3fff, kTapDataEvenEn = 0x8000,
    kTapDataOddShift = 16, kTapDataOddMask = 0x3fff0000, kTapDataOddEn = 0x80000000,
    kTapControlVShift = 0, kTapControlHShift = 4,
    kTapControlVCShift = 8, kTapControlHCShift = 12, kTapControlMask = 0x7,
    kInitFracMask = 0x00ffffff, kInitIntShift = 24, kInitIntMask = 0x0f000000,
    kRatioShift = 5, kRatioMask = 0x07ffffff,
    kRecoutStartXMask = 0x00001fff, kRecoutStartYShift = 16, kRecoutStartYMask = 0x1fff0000,
    kRecoutWidthMask = 0x00003fff, kRecoutHeightShift = 16, kRecoutHeightMask = 0x3fff0000,
    kMpcWidthMask = 0x00003fff, kMpcHeightShift = 16, kMpcHeightMask = 0x3fff0000,
    kLbInterleaveEn = 0x1, kLbAlphaEn = 0x10,
    kLbMemoryConfigMask = 0x3, kLbMaxPartitionsShift = 8, kLbMaxPartitionsMask = 0x3f00,
    kAutocalModeMask = 0x3, kAutocalNumPipeShift = 8, kAutocalPipeIdShift = 12,
    k2TapFieldsMask = 0x07110711,   // all six hardcode/sharp fields, cleared here
    kBlackColorRgbYMask = 0xffff, kBlackColorCbcrShift = 16,
};

// dscl_mode_sel (dcn10_dpp_dscl.c); only the RGB scaling mode is used.
inline constexpr uint32_t kDsclScaling444RgbEnable = 1;
// dcn10_coef_filter_type_sel: vertical luma is 0, horizontal luma is 1.
inline constexpr uint32_t kCoefLumaVert = 0, kCoefLumaHorz = 1;
inline constexpr uint32_t kNumPhases = 33;   // the generated tables hold NUM_PHASES/2 + 1

enum ScalerRefusal : int {
    kScalerOk = 0,
    kScalerBadGeometry,     // zero/oversized source, recout or non-uniform ratio
    kScalerUnsupportedRatio,// outside the 1/4..4 range the 19-bit ratio covers here
    kScalerTaps,            // tap count not representable
    kScalerLineBuffer,      // no LB configuration holds the vertical taps
    kScalerMmio,            // a register access failed; the pipe is left as it was
};

struct ScaleRequest {
    uint32_t srcW = 0, srcH = 0;   // backing (the desktop WindowServer renders)
    uint32_t dstW = 0, dstH = 0;   // panel raster (RECOUT and MPC size)
    uint32_t recoutX = 0, recoutY = 0;
};

struct ScalePlan {
    uint32_t srcW = 0, srcH = 0, dstW = 0, dstH = 0;
    uint32_t hTaps = 0, vTaps = 0;
    uint32_t ratioH = 0, ratioV = 0;          // u3d19 (19-bit fraction; the register shifts <<5)
    uint32_t initHInt = 0, initHFrac = 0;     // frac in q19 units (register shifts <<5)
    uint32_t initVInt = 0, initVFrac = 0;
    uint32_t initVIntBot = 0, initVFracBot = 0;
    uint32_t lbConfig = 0;                    // lb_memory_config, 0 = all memories
    uint32_t lbNumPartitionsY = 0;            // dscl2 result used for the validity check
    uint32_t recoutX = 0, recoutY = 0, recoutW = 0, recoutH = 0;   // == dst
    uint32_t mpcW = 0, mpcH = 0;              // == dst
    // HUBP source viewport this scaler expects (programmed by the L1 stack, not here).
    uint32_t viewportX = 0, viewportY = 0, viewportW = 0, viewportH = 0;
    uint32_t surfacePitch = 0;                // bytes, backing pitch (256-byte aligned)
};

inline uint32_t q19Fraction(uint32_t q19) { return q19 & ((1u << 19) - 1u); }
inline uint32_t q19Integer(uint32_t q19) { return q19 >> 19; }

// dpp3_get_optimal_number_of_taps: downscale taps = min(2*ceil(ratio), 8), upscale 4.
inline uint32_t optimalTaps(uint32_t ratioQ19) {
    if (ratioQ19 <= (1u << 19)) return 4;
    const uint32_t ceilRatio = (ratioQ19 + (1u << 19) - 1u) >> 19;
    const uint32_t taps = 2u * ceilRatio;
    return taps > 8 ? 8 : taps;
}

// dscl2_calc_lb_num_partitions (float data path, RGB: luma and chroma are equal).
inline uint32_t lbPartitions(uint32_t lineSize, uint32_t memorySize) {
    if (!lineSize) lineSize = 1;
    const uint32_t memoryLineSize = (lineSize + 5) / 6;   // +5 to ceil
    return memorySize / memoryLineSize;
}

// dpp1_dscl_is_lb_conf_valid with ceil(ratio) fixed at 2 for a 1.125 downscale; kept general.
inline bool lbConfigValid(uint32_t numPartitions, uint32_t taps, uint32_t ceilRatio) {
    if (ceilRatio > 2) return taps <= numPartitions - ceilRatio + 2;
    return taps <= numPartitions;
}

// Build the plan for one uniform-aspect RGB scale. The arithmetic follows
// calculate_scaling_ratios (ratio truncated to 19 fractional bits) and calculate_init_and_vp
// (init = (ratio + taps + 1) / 2 truncated to 19 bits, viewport grown to cover the last sample).
inline bool planScale(const ScaleRequest &r, ScalePlan &p, ScalerRefusal &why) {
    p = ScalePlan{};
    why = kScalerOk;
    if (!r.srcW || !r.srcH || !r.dstW || !r.dstH) { why = kScalerBadGeometry; return false; }
    if (r.srcW > 16384 || r.srcH > 16384 || r.dstW > 16384 || r.dstH > 16384) {
        why = kScalerBadGeometry; return false;
    }
    if ((uint64_t)r.srcW * r.dstH != (uint64_t)r.srcH * r.dstW) { why = kScalerBadGeometry; return false; }
    const uint32_t ratioH = (uint32_t)(((uint64_t)r.srcW << 19) / r.dstW);
    const uint32_t ratioV = (uint32_t)(((uint64_t)r.srcH << 19) / r.dstH);
    // The architectural range checked by the mode model; exact tap/LB limits follow below.
    if (ratioH < (1u << 19) / 4u || ratioH > (4u << 19)) { why = kScalerUnsupportedRatio; return false; }
    if (ratioV < (1u << 19) / 4u || ratioV > (4u << 19)) { why = kScalerUnsupportedRatio; return false; }
    const uint32_t hTaps = optimalTaps(ratioH), vTaps = optimalTaps(ratioV);
    if (hTaps < 1 || hTaps > 8 || vTaps < 1 || vTaps > 8) { why = kScalerTaps; return false; }

    p.srcW = r.srcW; p.srcH = r.srcH; p.dstW = r.dstW; p.dstH = r.dstH;
    p.hTaps = hTaps; p.vTaps = vTaps; p.ratioH = ratioH; p.ratioV = ratioV;
    // init = (ratio + taps + 1) / 2, in q19 units, truncated to the 19-bit fraction.
    p.initHFrac = ((ratioH + ((hTaps + 1u) << 19)) / 2u) & ((1u << 19) - 1u);
    p.initHInt = ((ratioH + ((hTaps + 1u) << 19)) / 2u) >> 19;
    const uint32_t initV = (ratioV + ((vTaps + 1u) << 19)) / 2u;
    p.initVInt = initV >> 19; p.initVFrac = initV & ((1u << 19) - 1u);
    const uint32_t initBot = initV + ratioV;
    p.initVIntBot = initBot >> 19; p.initVFracBot = initBot & ((1u << 19) - 1u);
    p.recoutX = r.recoutX; p.recoutY = r.recoutY; p.recoutW = r.dstW; p.recoutH = r.dstH;
    p.mpcW = r.dstW; p.mpcH = r.dstH;

    // Line-buffer configuration, in Linux's search order (1, 2, then the full 0; 420's 3
    // does not apply to RGB).
    const uint32_t line = r.srcW < r.dstW ? r.srcW : r.dstW;
    const uint32_t ceilV = (ratioV + (1u << 19) - 1u) >> 19;
    const uint32_t part1 = lbPartitions(line, 970), part2 = lbPartitions(line, 1290),
                   part0 = lbPartitions(line, 970 + 1290 + 484);
    if (lbConfigValid(part1, vTaps, ceilV)) { p.lbConfig = 1; p.lbNumPartitionsY = part1; }
    else if (lbConfigValid(part2, vTaps, ceilV)) { p.lbConfig = 2; p.lbNumPartitionsY = part2; }
    else if (lbConfigValid(part0, vTaps, ceilV)) { p.lbConfig = 0; p.lbNumPartitionsY = part0; }
    else { why = kScalerLineBuffer; return false; }

    // calculate_init_and_vp: viewport covers the samples the last recout pixel reads
    // (floor(init + ratio * (recout_size - 1)), clipped to the source surface).
    const uint32_t hLast = (uint32_t)((((uint64_t)ratioH * (r.dstW - 1u)) +
                                       (((ratioH + ((hTaps + 1u) << 19)) / 2u))) >> 19);
    const uint32_t vLast = (uint32_t)((((uint64_t)ratioV * (r.dstH - 1u)) +
                                       (((ratioV + ((vTaps + 1u) << 19)) / 2u))) >> 19);
    p.viewportX = 0; p.viewportY = 0;
    p.viewportW = hLast > r.srcW || !hLast ? r.srcW : hLast;
    p.viewportH = vLast > r.srcH || !vLast ? r.srcH : vLast;
    p.surfacePitch = (r.srcW * 4u + 255u) & ~255u;
    return true;
}

// The 4-tap, 1.16 filter (filter_4tap_64p_116): 33 phases of 4 signed 14-bit coefficients.
// get_filter_4tap_64p picks this table for 1 <= ratio < 4/3.
inline const uint16_t *filter4Tap116() {
    static const uint16_t kFilter[132] = {
        0x01A8, 0x0CB4, 0x01A4, 0x0000, 0x017C, 0x0CB8, 0x01D0, 0x3FFC,
        0x0158, 0x0CB8, 0x01F8, 0x3FF8, 0x0130, 0x0CB4, 0x0228, 0x3FF4,
        0x0110, 0x0CB0, 0x0254, 0x3FEC, 0x00EC, 0x0CA8, 0x0284, 0x3FE8,
        0x00CC, 0x0C9C, 0x02B4, 0x3FE4, 0x00AC, 0x0C90, 0x02E8, 0x3FDC,
        0x0090, 0x0C80, 0x031C, 0x3FD4, 0x0070, 0x0C70, 0x0350, 0x3FD0,
        0x0058, 0x0C5C, 0x0384, 0x3FC8, 0x003C, 0x0C48, 0x03BC, 0x3FC0,
        0x0024, 0x0C2C, 0x03F4, 0x3FBC, 0x0010, 0x0C10, 0x042C, 0x3FB4,
        0x3FFC, 0x0BF4, 0x0464, 0x3FAC, 0x3FE8, 0x0BD4, 0x04A0, 0x3FA4,
        0x3FD8, 0x0BAC, 0x04DC, 0x3FA0, 0x3FC4, 0x0B8C, 0x0518, 0x3F98,
        0x3FB4, 0x0B68, 0x0554, 0x3F90, 0x3FA8, 0x0B40, 0x0590, 0x3F88,
        0x3F9C, 0x0B14, 0x05CC, 0x3F84, 0x3F90, 0x0AEC, 0x0608, 0x3F7C,
        0x3F84, 0x0ABC, 0x0648, 0x3F78, 0x3F7C, 0x0A90, 0x0684, 0x3F70,
        0x3F70, 0x0A60, 0x06C4, 0x3F6C, 0x3F6C, 0x0A2C, 0x0700, 0x3F68,
        0x3F64, 0x09F8, 0x0740, 0x3F64, 0x3F60, 0x09C4, 0x077C, 0x3F60,
        0x3F5C, 0x098C, 0x07BC, 0x3F5C, 0x3F58, 0x0958, 0x07F8, 0x3F58,
        0x3F58, 0x091C, 0x0834, 0x3F58, 0x3F54, 0x08E4, 0x0870, 0x3F58,
        0x3F54, 0x08AC, 0x08AC, 0x3F54,
    };
    return kFilter;
}

// The filter table covers ratios in [1, 4/3); a plan outside that must pick another table.
inline bool planUses4Tap116(const ScalePlan &p) {
    return p.hTaps == 4 && p.vTaps == 4 &&
           p.ratioH < (4u << 19) / 3u && p.ratioV < (4u << 19) / 3u;
}

struct MmioOps {
    bool (*read)(void *ctx, uint32_t addr, uint32_t &value) = nullptr;
    bool (*write)(void *ctx, uint32_t addr, uint32_t value) = nullptr;
    void *ctx = nullptr;
};

struct Dsc0Writer {
    MmioOps mmio;
    uint32_t base = kDcnSegment2;
    bool ok = true;
    void set(uint32_t offset, uint32_t value) {
        if (ok && (!mmio.write || !mmio.write(mmio.ctx, base + offset, value))) ok = false;
    }
    void update(uint32_t offset, uint32_t clearMask, uint32_t value) {
        uint32_t old = 0;
        if (ok && (!mmio.read || !mmio.read(mmio.ctx, base + offset, old))) { ok = false; return; }
        set(offset, (old & ~clearMask) | value);
    }
};

// Program DPP0's DSCL for the plan, in dpp1_dscl_set_scaler_manual_scale's order. A failure
// leaves the scaler partially written; the caller must keep the mode refused and may only
// recover by programming a plan it trusts or by leaving the pipe in bypass.
inline bool programScaler(const ScalePlan &p, const MmioOps &mmio, ScalerRefusal &why) {
    why = kScalerOk;
    if (!planUses4Tap116(p)) { why = kScalerTaps; return false; }
    Dsc0Writer w{mmio, kDcnSegment2};
    // Autocal off, boundary mode 0.
    w.set(kDsclAutocal, 0);
    w.set(kDsclControl, 0);
    w.set(kRecoutStart, (p.recoutX & kRecoutStartXMask) | ((p.recoutY << kRecoutStartYShift) & kRecoutStartYMask));
    w.set(kRecoutSize, (p.recoutW & kRecoutWidthMask) | ((p.recoutH << kRecoutHeightShift) & kRecoutHeightMask));
    w.set(kMpcSize, (p.mpcW & kMpcWidthMask) | ((p.mpcH << kMpcHeightShift) & kMpcHeightMask));
    // SCL_MODE: set the scaling mode first (read-modify-write, as REG_UPDATE does).
    uint32_t oldMode = 0;
    if (!mmio.read || !mmio.read(mmio.ctx, kDcnSegment2 + kSclMode, oldMode)) { why = kScalerMmio; return false; }
    w.set(kSclMode, (oldMode & ~kDsclModeMask) | kDsclScaling444RgbEnable);
    // Line buffer: float data path (interleave/alpha off), all memories, 63 partitions.
    w.set(kLbDataFormat, 0);
    w.set(kLbMemoryCtrl, (p.lbConfig & kLbMemoryConfigMask) | (63u << kLbMaxPartitionsShift));
    // Black offsets are zero for RGB (BLACK_OFFSET_RGB_Y).
    w.set(kSclBlackColor, 0);
    // Ratios (u3d19 << 5) and inits (q19 fraction << 5, integer at bit 24), luma and chroma.
    const auto initWord = [](uint32_t integer, uint32_t frac) {
        return ((frac & kInitFracMask) << kRatioShift) | ((integer << kInitIntShift) & kInitIntMask);
    };
    w.set(kSclHorzFilterScaleRatio, (p.ratioH << kRatioShift) & kRatioMask);
    w.set(kSclVertFilterScaleRatio, (p.ratioV << kRatioShift) & kRatioMask);
    w.set(kSclHorzFilterScaleRatioC, (p.ratioH << kRatioShift) & kRatioMask);
    w.set(kSclVertFilterScaleRatioC, (p.ratioV << kRatioShift) & kRatioMask);
    w.set(kSclHorzFilterInit, initWord(p.initHInt, p.initHFrac));
    w.set(kSclHorzFilterInitC, initWord(p.initHInt, p.initHFrac));
    w.set(kSclVertFilterInit, initWord(p.initVInt, p.initVFrac));
    w.set(kSclVertFilterInitBot, initWord(p.initVIntBot, p.initVFracBot));
    w.set(kSclVertFilterInitC, initWord(p.initVInt, p.initVFrac));
    w.set(kSclVertFilterInitBotC, initWord(p.initVIntBot, p.initVFracBot));
    w.set(kSclTapControl,
          ((p.vTaps - 1u) & kTapControlMask) << kTapControlVShift |
          ((p.hTaps - 1u) & kTapControlMask) << kTapControlHShift |
          ((p.vTaps - 1u) & kTapControlMask) << kTapControlVCShift |
          ((p.hTaps - 1u) & kTapControlMask) << kTapControlHCShift);
    // 2-tap hardcode/sharpness off (fields cleared, others preserved).
    w.update(kDscl2TapControl, k2TapFieldsMask, 0);
    // Coefficient RAM: horizontal luma (type 1) then vertical luma (type 0). One TAP_SELECT
    // names phase 0/pair 0, then the data register auto-increments.
    const uint16_t *filter = filter4Tap116();
    // A plain array, not a braced range-for: the kext build has no <initializer_list>.
    const uint32_t types[2] = { kCoefLumaHorz, kCoefLumaVert };
    for (uint32_t type : types) {
        w.set(kSclCoefRamTapSelect,
              (0u << kTapSelectPairShift) | (0u << kTapSelectPhaseShift) |
              ((type << kTapSelectTypeShift) & kTapSelectTypeMask));
        for (uint32_t phase = 0; phase < kNumPhases && w.ok; ++phase) {
            for (uint32_t pair = 0; pair < (p.hTaps + 1u) / 2u; ++pair) {
                const uint32_t even = filter[phase * p.hTaps + 2u * pair] & kTapDataEvenMask;
                const uint32_t odd = (2u * pair + 1u) < p.hTaps
                    ? filter[phase * p.hTaps + 2u * pair + 1u] & kTapDataEvenMask : 0u;
                w.set(kSclCoefRamTapData,
                      even | kTapDataEvenEn | (odd << kTapDataOddShift) | kTapDataOddEn);
            }
        }
    }
    // Swap coefficient RAM and select RGB (chroma coefficient mode off), as REG_SET_2 does.
    const uint32_t select = (oldMode & kCoefRamSelectMask) ? 0u : kCoefRamSelectMask;
    w.set(kSclMode, (oldMode & ~(kDsclModeMask | kCoefRamSelectMask | kChromaCoefModeMask)) |
                    kDsclScaling444RgbEnable | select);
    if (!w.ok) { why = kScalerMmio; return false; }
    return true;
}

} // namespace hidpi
} // namespace phx
