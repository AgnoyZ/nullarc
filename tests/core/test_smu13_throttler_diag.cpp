// SPDX-License-Identifier: MIT
// test_smu13_throttler_diag.cpp — offline unit tests for the SMU 13.0.4 ThrottlerStatus diagnostics and
// transient-EDC_GFX vs sustained/hard-fault classification (Wave 9A W9-GFXOFF).
//
// Pins:
//   1. DriverIf 8 bit map (bit 12 = EDC_GFX = 4096; bits 4..11 thermal/TDC/PROCHOT/EDC_CPU; reserved 13..15).
//   2. ThrottlerDiag.observe() rolling counters: mask_seen OR, EDC_GFX count, current/max consecutive run,
//      hard-bit sample count, and 16-bit saturation.
//   3. classifyThrottler(): isolated transient EDC_GFX tolerated only within the consecutive bound; sustained
//      EDC_GFX fails; ANY thermal/VR/TDC/PROCHOT/EDC_CPU/reserved bit is an immediate HardFault even when the
//      consecutive bound would otherwise allow the sample.
//   4. smu13.cpp feeds every successful SmuMetrics_t sample into throttlerDiag.observe(); kKextBuild stays 36.
#include "os_sim_harness.h"
#include "phx_ip.h"
#include "PhxV2Tables.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

using namespace phx;

namespace {

static_assert(ip::kThrottlerBitSpl == 0x0001u, "bit 0 SPL");
static_assert(ip::kThrottlerBitFppt == 0x0002u, "bit 1 FPPT");
static_assert(ip::kThrottlerBitSppt == 0x0004u, "bit 2 SPPT");
static_assert(ip::kThrottlerBitSpptApu == 0x0008u, "bit 3 SPPT_APU");
static_assert(ip::kThrottlerBitThmCore == 0x0010u, "bit 4 THM_CORE");
static_assert(ip::kThrottlerBitThmGfx == 0x0020u, "bit 5 THM_GFX");
static_assert(ip::kThrottlerBitThmSoc == 0x0040u, "bit 6 THM_SOC");
static_assert(ip::kThrottlerBitTdcVdd == 0x0080u, "bit 7 TDC_VDD");
static_assert(ip::kThrottlerBitTdcSoc == 0x0100u, "bit 8 TDC_SOC");
static_assert(ip::kThrottlerBitProchotCpu == 0x0200u, "bit 9 PROCHOT_CPU");
static_assert(ip::kThrottlerBitProchotGfx == 0x0400u, "bit 10 PROCHOT_GFX");
static_assert(ip::kThrottlerBitEdcCpu == 0x0800u, "bit 11 EDC_CPU");
static_assert(ip::kThrottlerBitEdcGfx == 0x1000u, "bit 12 EDC_GFX = 4096");
static_assert(ip::kThrottlerPowerLimitMask == 0x000Fu, "power-limit status mask");
static_assert(ip::kThrottlerHardMask == 0xEFF0u, "hard mask excludes power-limit + EDC_GFX");
static_assert(ip::kThrottlerDefaultMaxEdcGfxConsec == 2u, "bounded default transient allowance");
static_assert(v2::kKextBuild == 36u, "kKextBuild MUST remain 36");

static std::string repoFile(const char *rel) {
    std::string f(__FILE__);
    for (int i = 0; i < 3; i++) {
        const size_t p = f.find_last_of('/');
        if (p == std::string::npos) { f = "."; break; }
        f = f.substr(0, p);
        if (f.empty()) { f = "."; break; }
    }
    f += "/";
    f += rel;
    std::ifstream in(f);
    if (!in) return std::string();
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static bool has(const std::string &text, const char *needle) {
    return text.find(needle) != std::string::npos;
}

void testObserveCounters() {
    ip::ThrottlerDiag d;
    CHECK_EQ(d.samples, 0u);
    // 0 -> SPL -> EDC_GFX -> EDC_GFX|SPL -> EDC_GFX -> 0 -> EDC_GFX -> SPL
    const uint16_t seq[] = {0u, 1u, 4096u, 4097u, 4096u, 0u, 4096u, 1u};
    for (uint16_t m : seq) d.observe(m);
    CHECK_EQ(d.samples, 8u);
    CHECK_EQ(d.maskSeen, static_cast<uint16_t>(0x1001u));   // SPL | EDC_GFX
    CHECK_EQ(d.edcGfxCount, 4u);
    CHECK_EQ(d.edcGfxMaxConsec, 3u);                         // 4096,4097,4096
    CHECK_EQ(d.edcGfxConsec, 0u);                            // trailing SPL resets the run
    CHECK_EQ(d.hardCount, 0u);
    // A single trailing EDC_GFX sample starts a fresh run of 1, then a non-EDC sample resets it.
    d.observe(4096u);
    CHECK_EQ(d.edcGfxConsec, 1u);
    d.observe(1u);
    CHECK_EQ(d.edcGfxConsec, 0u);
    CHECK_EQ(d.edcGfxMaxConsec, 3u);

    // A hard sample is counted in hardCount and maskSeen, and does not extend EDC_GFX consec.
    d.observe(static_cast<uint16_t>(ip::kThrottlerBitEdcGfx | ip::kThrottlerBitThmCore));
    CHECK_EQ(d.hardCount, 1u);
    CHECK_EQ(d.edcGfxConsec, 1u);
    CHECK_EQ(d.edcGfxCount, 6u);
    d.observe(static_cast<uint16_t>(ip::kThrottlerBitProchotGfx));
    CHECK_EQ(d.hardCount, 2u);
    CHECK_EQ(d.edcGfxConsec, 0u);
    CHECK((d.maskSeen & ip::kThrottlerBitProchotGfx) != 0u);

    // Saturation of the 16-bit consecutive run.
    ip::ThrottlerDiag sat;
    for (uint32_t i = 0; i < 70000u; i++) sat.observe(ip::kThrottlerBitEdcGfx);
    CHECK_EQ(sat.edcGfxConsec, 0xFFFFu);
    CHECK_EQ(sat.edcGfxMaxConsec, 0xFFFFu);
    CHECK_EQ(sat.edcGfxCount, 70000u);
    sat.reset();
    CHECK_EQ(sat.samples, 0u);
    CHECK_EQ(sat.maskSeen, 0u);
}

void testClassifyPolicy() {
    const uint16_t kMax = ip::kThrottlerDefaultMaxEdcGfxConsec;
    // Zero and benign power-limit status bits are Ok.
    CHECK(ip::classifyThrottler(0u, 0u, kMax) == ip::ThrottlerVerdict::Ok);
    CHECK(ip::classifyThrottler(1u, 0u, kMax) == ip::ThrottlerVerdict::Ok);
    CHECK(ip::classifyThrottler(0x000Fu, 0u, kMax) == ip::ThrottlerVerdict::Ok);

    // Isolated transient EDC_GFX pulses are allowed within the consecutive bound, including with SPL.
    CHECK(ip::classifyThrottler(4096u, 1u, kMax) == ip::ThrottlerVerdict::TransientEdcGfx);
    CHECK(ip::classifyThrottler(4096u, 2u, kMax) == ip::ThrottlerVerdict::TransientEdcGfx);
    CHECK(ip::classifyThrottler(4097u, 2u, kMax) == ip::ThrottlerVerdict::TransientEdcGfx);
    // Caller passing 0 consecutive with the bit set is treated as the first sample (1).
    CHECK(ip::classifyThrottler(4096u, 0u, kMax) == ip::ThrottlerVerdict::TransientEdcGfx);

    // Sustained EDC_GFX (consecutive run past the bound) fails closed.
    CHECK(ip::classifyThrottler(4096u, 3u, kMax) == ip::ThrottlerVerdict::SustainedEdcGfx);
    CHECK(ip::classifyThrottler(4097u, 10u, kMax) == ip::ThrottlerVerdict::SustainedEdcGfx);

    // Every hard bit is an immediate HardFault, even with a transient consecutive count.
    const uint16_t hard[] = {
        ip::kThrottlerBitThmCore, ip::kThrottlerBitThmGfx, ip::kThrottlerBitThmSoc,
        ip::kThrottlerBitTdcVdd, ip::kThrottlerBitTdcSoc,
        ip::kThrottlerBitProchotCpu, ip::kThrottlerBitProchotGfx,
        ip::kThrottlerBitEdcCpu,
        static_cast<uint16_t>(0x2000u), static_cast<uint16_t>(0x4000u), static_cast<uint16_t>(0x8000u),
    };
    for (uint16_t bit : hard) {
        CHECK(ip::classifyThrottler(bit, 1u, kMax) == ip::ThrottlerVerdict::HardFault);
        CHECK(ip::classifyThrottler(static_cast<uint16_t>(bit | ip::kThrottlerBitEdcGfx), 1u, kMax) ==
              ip::ThrottlerVerdict::HardFault);
        CHECK(ip::classifyThrottler(static_cast<uint16_t>(bit | 1u), 0u, kMax) ==
              ip::ThrottlerVerdict::HardFault);
    }
    // Hard bits beat the sustained verdict too.
    CHECK(ip::classifyThrottler(static_cast<uint16_t>(ip::kThrottlerBitThmGfx | ip::kThrottlerBitEdcGfx),
                                99u, kMax) == ip::ThrottlerVerdict::HardFault);
}

void testKernelSourceWiring() {
    const std::string smu = repoFile("src/phxbringup/core/ip/smu13.cpp");
    CHECK(!smu.empty());
    CHECK(has(smu, "s.pm.throttler = m.ThrottlerStatus;"));
    CHECK(has(smu, "s.pm.throttlerDiag.observe(m.ThrottlerStatus);"));

    const std::string svc = repoFile("src/phxbringup/v2/PhxBringupService.cpp");
    CHECK(!svc.empty());
    CHECK(has(svc, "phx_pm_throttler_mask_seen"));
    CHECK(has(svc, "phx_pm_edc_gfx_count"));
    CHECK(has(svc, "phx_pm_edc_gfx_consec"));
    CHECK(has(svc, "phx_pm_edc_gfx_max_consec"));
    CHECK(has(svc, "phx_pm_throttler_hard_count"));
    CHECK(has(svc, "registerPmThrottlerDiagSysctls();"));

    const std::string hdr = repoFile("src/phxbringup/v2/PhxV2Tables.h");
    CHECK(!hdr.empty());
    CHECK(has(hdr, "static constexpr uint32_t kKextBuild = 36;"));
}

} // namespace

int main() {
    testObserveCounters();
    testClassifyPolicy();
    testKernelSourceWiring();
    std::printf("test_smu13_throttler_diag: OK (SMU13 bit map, EDC_GFX transient/sustained/hard classification, "
                "kKextBuild=36)\n");
    return 0;
}
