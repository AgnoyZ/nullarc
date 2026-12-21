// SPDX-License-Identifier: MIT
// ip/throttler_diag.h — SMU 13.0.4 ThrottlerStatus bit map and transient-vs-sustained diagnostics.
//
// Header-only and pure (stdint only) so the kernel SMU block and the offline ASan/UBSan core tests share the
// exact same classification. DriverIf 8 (smu13_driver_if_v13_0_4.h) defines 13 bits, 0..12:
//
//   0 SPL   1 FPPT   2 SPPT   3 SPPT_APU
//   4 THM_CORE   5 THM_GFX   6 THM_SOC
//   7 TDC_VDD   8 TDC_SOC
//   9 PROCHOT_CPU   10 PROCHOT_GFX
//   11 EDC_CPU   12 EDC_GFX (0x1000 / 4096)
//
// ThrottlerStatus is an instantaneous PMFW limiter snapshot (not sticky, not a kernel error). On the Phoenix
// 780M, EDC_GFX flickers for isolated samples under burst load while thermal/TDC/VR/PROCHOT bits never appear in
// a healthy idle/desktop window. The policy here keeps that distinction explicit and fail-closed:
//   * ANY hard bit (thermal, TDC/VR, PROCHOT, EDC_CPU, or reserved/unknown high bits 13..15) is a hard fault;
//   * EDC_GFX is only tolerated transiently, bounded by a consecutive-sample budget, and never on its own merits
//     without the caller also checking temperatures, fault counters and SDMA state;
//   * the power-limit status bits (SPL/FPPT/SPPT/SPPT_APU) are normal package-limit telemetry.
// Default soak policy remains strict (any nonzero mask fails closed); the opt-in bounded transient policy is
// documented in docs/WAVE9-GFXOFF-AB-RUNBOOK.md.
#pragma once

#include <stdint.h>

namespace phx {
namespace ip {

// SMU 13.0.4 DriverIf 8 ThrottlerStatus bits.
static constexpr uint16_t kThrottlerBitSpl        = 1u << 0;    // 0x0001
static constexpr uint16_t kThrottlerBitFppt       = 1u << 1;    // 0x0002
static constexpr uint16_t kThrottlerBitSppt       = 1u << 2;    // 0x0004
static constexpr uint16_t kThrottlerBitSpptApu    = 1u << 3;    // 0x0008
static constexpr uint16_t kThrottlerBitThmCore    = 1u << 4;    // 0x0010
static constexpr uint16_t kThrottlerBitThmGfx     = 1u << 5;    // 0x0020
static constexpr uint16_t kThrottlerBitThmSoc     = 1u << 6;    // 0x0040
static constexpr uint16_t kThrottlerBitTdcVdd     = 1u << 7;    // 0x0080
static constexpr uint16_t kThrottlerBitTdcSoc     = 1u << 8;    // 0x0100
static constexpr uint16_t kThrottlerBitProchotCpu = 1u << 9;    // 0x0200
static constexpr uint16_t kThrottlerBitProchotGfx = 1u << 10;   // 0x0400
static constexpr uint16_t kThrottlerBitEdcCpu     = 1u << 11;   // 0x0800
static constexpr uint16_t kThrottlerBitEdcGfx     = 1u << 12;   // 0x1000 = 4096

// Normal package power-limit status bits (not thermal/VR/PROCHOT).
static constexpr uint16_t kThrottlerPowerLimitMask =
    kThrottlerBitSpl | kThrottlerBitFppt | kThrottlerBitSppt | kThrottlerBitSpptApu;   // 0x000F
// Hard-fail bits: thermal (4..6), TDC/VR (7..8), PROCHOT (9..10), EDC_CPU (11), reserved/unknown (13..15).
static constexpr uint16_t kThrottlerHardMask =
    kThrottlerBitThmCore | kThrottlerBitThmGfx | kThrottlerBitThmSoc |
    kThrottlerBitTdcVdd | kThrottlerBitTdcSoc |
    kThrottlerBitProchotCpu | kThrottlerBitProchotGfx |
    kThrottlerBitEdcCpu | 0xE000u;                                                     // 0xEFF0
static_assert(kThrottlerPowerLimitMask == 0x000Fu, "SMU13 power-limit status bits 0..3");
static_assert(kThrottlerHardMask == 0xEFF0u, "SMU13 hard bits 4..11 + reserved 13..15");
static_assert((kThrottlerPowerLimitMask & kThrottlerBitEdcGfx) == 0u, "EDC_GFX is not a power-limit status bit");

// Bounded default for the opt-in transient EDC_GFX policy (2 consecutive PMFW samples at the 250 ms PM tick).
static constexpr uint16_t kThrottlerDefaultMaxEdcGfxConsec = 2;

enum class ThrottlerVerdict : uint8_t {
    Ok = 0,               // zero, or only power-limit status bits
    TransientEdcGfx = 1,  // EDC_GFX set, consecutive run within the bound, no hard bit
    SustainedEdcGfx = 2,  // EDC_GFX consecutive run exceeded the bound
    HardFault = 3,        // any thermal/TDC/PROCHOT/EDC_CPU/reserved bit (always fail closed)
};

// Rolling per-boot SMU13 throttler diagnostics, updated once per successful SmuMetrics_t transfer.
struct ThrottlerDiag {
    uint16_t maskSeen = 0;          // bitwise OR of every observed ThrottlerStatus
    uint16_t edcGfxConsec = 0;      // current consecutive samples with EDC_GFX set
    uint16_t edcGfxMaxConsec = 0;   // longest consecutive EDC_GFX run since boot
    uint32_t edcGfxCount = 0;       // total samples with EDC_GFX set
    uint32_t hardCount = 0;         // total samples with any hard-fail bit set
    uint32_t samples = 0;           // total observed samples

    void observe(uint16_t mask) {
        samples++;
        maskSeen = static_cast<uint16_t>(maskSeen | mask);
        if ((mask & kThrottlerBitEdcGfx) != 0u) {
            edcGfxCount++;
            if (edcGfxConsec != 0xFFFFu) edcGfxConsec++;
            if (edcGfxConsec > edcGfxMaxConsec) edcGfxMaxConsec = edcGfxConsec;
        } else {
            edcGfxConsec = 0;
        }
        if ((mask & kThrottlerHardMask) != 0u) hardCount++;
    }

    void reset() { *this = ThrottlerDiag{}; }
};

// Classify one sample. `edcGfxConsec` is the consecutive run length including this sample (0 is treated as 1 when
// the mask itself carries EDC_GFX). Any hard bit wins over the transient allowance: thermal/VR/PROCHOT/EDC_CPU
// (and unknown reserved bits) are never tolerated.
static inline ThrottlerVerdict classifyThrottler(uint16_t mask, uint16_t edcGfxConsec,
                                                 uint16_t maxEdcGfxConsec) {
    if ((mask & kThrottlerHardMask) != 0u) return ThrottlerVerdict::HardFault;
    if ((mask & kThrottlerBitEdcGfx) != 0u) {
        const uint16_t consec = edcGfxConsec == 0u ? 1u : edcGfxConsec;
        if (consec > maxEdcGfxConsec) return ThrottlerVerdict::SustainedEdcGfx;
        return ThrottlerVerdict::TransientEdcGfx;
    }
    return ThrottlerVerdict::Ok;
}

} // namespace ip
} // namespace phx
