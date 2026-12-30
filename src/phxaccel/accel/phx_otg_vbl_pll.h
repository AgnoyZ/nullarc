// phx_otg_vbl_pll.h: pure DCN 3.1.4 OTG vertical/horizontal scanout phase-locked loop (PLL)
// for aligning software VBL interrupts right after hardware VBlank / VUPDATE latch.
//
// Authoritative register layout (Linux dcn_3_1_4_offset.h / dcn_3_1_4_sh_mask.h, DMU seg2 base 0x34c0):
//   OTG_CONTROL          (0x5001 + head*0x80): bit 0 = OTG_MASTER_EN
//   OTG_H_TOTAL          (0x4fea + head*0x80): bits [14:0] = hTotal - 1
//   OTG_V_TOTAL          (0x4fef + head*0x80): bits [14:0] = vTotal - 1
//   OTG_V_BLANK_START_END(0x4ff6 + head*0x80): bits [14:0] = blankStart, bits [30:16] = blankEnd
//   OTG_STATUS_POSITION  (0x500a + head*0x80): bits [14:0] = OTG_VERT_COUNT, bits [30:16] = OTG_HORZ_COUNT
//
// Active scanout runs over OTG_VERT_COUNT in [blankEnd, blankStart). Vertical blanking (and HUBP VUPDATE
// surface-address latch) completes before OTG_VERT_COUNT reaches blankEnd. Targeting blankEnd + 12 lines
// (~99 us at 3072x1920@60, ~50 us at 3072x1920@120, ~88 us at 1920x1080@120) guarantees:
//   1. Any flip programmed in the previous refresh has already latched in HUBP (kFlipPending == 0), so
//      completing the transaction never exposes the live scanout buffer to reuse (0 ghosting).
//   2. WindowServer wakes at the start of active scanout with ~99% of the refresh budget ahead of the
//      next VUPDATE, eliminating software-timer drift and 30 fps phase-trap stalls.
#pragma once

#include <stdint.h>

namespace phx::vblpll {

inline constexpr uint32_t kRegOtgHTotal         = 0x04feau;
inline constexpr uint32_t kRegOtgVTotal         = 0x04fefu;
inline constexpr uint32_t kRegOtgVBlankStartEnd = 0x04ff6u;
inline constexpr uint32_t kRegOtgControl        = 0x05001u;
inline constexpr uint32_t kRegOtgStatusPosition = 0x0500au;
inline constexpr uint32_t kOtgStride            = 0x00080u;
inline constexpr uint32_t kPostBlankTargetLines = 12u;

struct Sample {
    uint32_t otgControl;
    uint32_t hTotalRaw;
    uint32_t vTotalRaw;
    uint32_t vBlankRaw;
    uint32_t positionRaw;
    uint64_t frameNs;
};

inline bool computeDelayNs(const Sample &s, bool periodic, uint64_t &delayNsOut) {
    delayNsOut = 0;
    if (s.otgControl == UINT32_MAX || !(s.otgControl & 1u) ||
        s.hTotalRaw == UINT32_MAX || s.vTotalRaw == UINT32_MAX ||
        s.vBlankRaw == UINT32_MAX || s.positionRaw == UINT32_MAX ||
        s.frameNs < 1000000ull || s.frameNs > 100000000ull) {
        return false;
    }
    const uint32_t hTotal = (s.hTotalRaw & 0x7fffu) + 1u;
    const uint32_t vTotal = (s.vTotalRaw & 0x7fffu) + 1u;
    const uint32_t blankStart = s.vBlankRaw & 0x7fffu;
    const uint32_t blankEnd = (s.vBlankRaw >> 16) & 0x7fffu;
    const uint32_t vPos = s.positionRaw & 0x7fffu;
    const uint32_t hPos = (s.positionRaw >> 16) & 0x7fffu;

    if (hTotal < 100u || vTotal < 100u || blankEnd >= vTotal || blankStart > vTotal ||
        blankEnd >= blankStart || vPos >= vTotal || hPos >= hTotal) {
        return false;
    }

    const uint32_t activeLines = blankStart - blankEnd;
    const uint32_t leadLines = activeLines > 32u ? kPostBlankTargetLines : 2u;
    const uint32_t targetV = (blankEnd + leadLines) % vTotal;

    const uint64_t totalPx = static_cast<uint64_t>(vTotal) * static_cast<uint64_t>(hTotal);
    const uint64_t curPx = static_cast<uint64_t>(vPos) * static_cast<uint64_t>(hTotal) + static_cast<uint64_t>(hPos);
    const uint64_t targetPx = static_cast<uint64_t>(targetV) * static_cast<uint64_t>(hTotal);

    uint64_t deltaPx = (targetPx + totalPx - curPx) % totalPx;
    if (periodic) {
        // If this tick woke slightly ahead of targetPx (within 1/4 refresh), advance to NEXT
        // refresh's targetPx so we never emit two VBL interrupts in the same refresh cycle.
        if (deltaPx < totalPx / 4ull) {
            deltaPx += totalPx;
        }
    } else {
        if (deltaPx < totalPx / 16ull) {
            deltaPx += totalPx;
        }
    }

    // Max product: 100_000_000 * (1.25 * 32768 * 32768) ~= 1.34e17 << UINT64_MAX (1.84e19).
    delayNsOut = (s.frameNs * deltaPx) / totalPx;
    return delayNsOut >= 200000ull;
}

}  // namespace phx::vblpll
