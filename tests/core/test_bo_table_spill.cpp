// SPDX-License-Identifier: MIT
// test_bo_table_spill.cpp — Item 265 P2: the 2026-12-23 13:02 "colour image SPILLED to system memory (RM refused
// it)" bottleneck and the fix. Bookkeeping/sim only: no GPU, no IOKit.
//
// Pinned behaviour:
//   1. the core's Budgets{} defaults stay the pinned legacy 256 MiB visible / 1536 MiB high pool (the G6 parity
//      gate) — and that pool IS the bottleneck: a 257 MiB opaque device-local VRAM request (the shape RADV's
//      winsys sends for an opaque colour image: domains VRAM|GTT, no CPU_ACCESS flag) fails with NoMemory and
//      Refusal::Vis while high-UMA has room;
//   2. the shell's #17 budgets (PhxV2Tables kClient*: 1 GiB visible / 3 GiB high / 2 GiB GTT / 512 MiB max BO,
//      equal to mm::kVisTotal.. in wired_budget.h) accept that 257 MiB opaque request, keep CPU-mappable BOs on
//      the visible pool, refuse a CPU_ACCESS_REQUIRED request that overflows it (never routed to high-UMA), and
//      report their real pools through budgets() (QUERYINFO now reads those, not a compiled default);
//   3. the additive vramOverflowToHiUma fallback: a plain VRAM request (no CPU_ACCESS_REQUIRED) that overflows the
//      visible pool lands in the high-UMA carve-out (Backing::Uma, kPlacedHiPool) when the shell enabled it;
//      default false keeps the pinned path byte-identical;
//   4. refusal telemetry: every refusal path logs a rate-limited line naming the pool, requested bytes and the
//      occupancy of every pool (first 16, then every 1024th), and the WiredBudget counters still count.
#include <string>
#include <vector>
#include "harness.h"
#include "PhxV2Tables.h"
#include "mm/wired_budget.h"

using namespace phx;
using namespace phx::test;

// The shell's budgets as PhxNativeClient::start builds them.
static mm::Budgets shellBudgets() {
    mm::Budgets b{};
    b.visTotal = v2::kClientVisTotal;
    b.hiTotal = v2::kClientHiTotal;
    b.gttCap = v2::kClientGttCap;
    b.umaFullGttCap = v2::kClientUmaFullGttCap;
    b.gttMaxBo = v2::kClientGttMaxBo;
    b.hostCap = v2::kClientHostCap;
    b.hostMaxBo = v2::kClientHostMaxBo;
    b.vramOverflowToHiUma = true;
    return b;
}

static std::vector<std::string> logLines(SimDev &dev, const char *needle) {
    std::vector<std::string> out;
    char buf[16384];
    const uint32_t n = phx_os_sim_log_dump(dev.os, buf, sizeof buf);
    std::string all(buf, buf + (n < sizeof buf ? n : sizeof buf - 1));
    size_t pos = 0;
    while (pos < all.size()) {
        size_t e = all.find('\n', pos);
        if (e == std::string::npos) e = all.size();
        std::string line = all.substr(pos, e - pos);
        if (line.find(needle) != std::string::npos) out.push_back(line);
        pos = e + 1;
    }
    return out;
}

// ---- 1. the legacy default budgets ARE the bottleneck ------------------------------------------------------------
static void testLegacyDefaultsAreTheBottleneck() {
    SimDev dev;
    mm::Budgets d{};
    CHECK_EQ(d.visTotal, 256ull << 20);
    CHECK_EQ(d.hiTotal, 1536ull << 20);
    CHECK_EQ(d.gttCap, 512ull << 20);
    CHECK_EQ(d.gttMaxBo, 256ull << 20);
    CHECK(!d.vramOverflowToHiUma);                     // default off: the pinned path is byte-identical
    mm::BoTable *t = dev.newTable();
    CHECK_EQ(t->budgets().visTotal, 256ull << 20);

    const uint64_t kOpaque = 257ull << 20;             // one MiB past the visible pool
    mm::BoHandle h{}; uint64_t sz = 0; uint32_t dom = 0, bits = 0;
    // RADV's opaque device-local image BO shape: VRAM|GTT domain, no CPU-ACCESS flags.
    CHECK_EQ(t->create(mm::BoCreateIn{kOpaque, 0, mm::kDomainVram | mm::kDomainGtt, 0}, &h, &sz, &dom, &bits),
             Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Vis), 1);
    // nothing was placed or accounted
    CHECK_EQ(t->stats().liveBos, 0u);
    CHECK_EQ(t->stats().visUsed, 0ull);
    dev.deleteTable(t);
    dev.expectNoLeaks();
    printf("  13:02 bottleneck reproduced with the legacy 256 MiB visible pool OK\n");
}

// ---- 2. the shell's #17 budgets accept a >256 MiB opaque colour BO -----------------------------------------------
static void testShellBudgetsAcceptOpaque257MiB() {
    static_assert(v2::kClientVisTotal == mm::kVisTotal, "shell visible pool == #17 value");
    static_assert(v2::kClientHiTotal == mm::kHiTotal, "shell high pool == #17 value");
    static_assert(v2::kClientGttCap == mm::kGttCap, "shell GTT pool == #17 value");
    static_assert(v2::kClientGttMaxBo == mm::kGttMaxBo, "shell max BO == #17 value");
    static_assert(v2::kClientHostCap == mm::kHostCap && v2::kClientHostMaxBo == mm::kHostMaxBo, "host import pools");

    SimDev dev;
    mm::BoTable *t = dev.newTable(shellBudgets());
    CHECK_EQ(t->budgets().visTotal, 1024ull << 20);    // QUERYINFO reports the real pools
    CHECK_EQ(t->budgets().hiTotal, 3072ull << 20);

    const uint64_t kOpaque = 257ull << 20;
    mm::BoHandle h{}; uint64_t sz = 0; uint32_t dom = 0, bits = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{kOpaque, 0, mm::kDomainVram | mm::kDomainGtt, 0}, &h, &sz, &dom, &bits), Status::Ok);
    CHECK_EQ(sz, kOpaque);
    CHECK_EQ(dom, 4u);                                 // VRAM
    CHECK(bits & mm::kPlacedCpuMappable);              // visible pool (SYS_PAGES backed, mappable)
    CHECK_EQ(t->stats().visUsed, kOpaque);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Vis), 0);

    // mixed CPU-visible BOs: a CPU_ACCESS_REQUIRED BO fits the remaining visible pool ...
    mm::BoHandle h2{}; uint64_t sz2 = 0; uint32_t dom2 = 0, bits2 = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{1ull << 20, 0, mm::kDomainVram, mm::kCreateCpuAccessRequired}, &h2, &sz2, &dom2,
                        &bits2), Status::Ok);
    CHECK(bits2 & mm::kPlacedCpuMappable);
    CHECK_EQ(t->stats().visUsed, kOpaque + (1ull << 20));
    // ... and one that overflows it is refused (never routed to the GPU-only high-UMA pool), cheaply: no allocation
    mm::BoHandle h3{}; uint64_t sz3 = 0; uint32_t dom3 = 0, bits3 = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{800ull << 20, 0, mm::kDomainVram, mm::kCreateCpuAccessRequired}, &h3, &sz3, &dom3,
                        &bits3), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Vis), 1);
    CHECK_EQ(t->stats().liveBos, 2u);
    // a GTT BO is unaffected by the VRAM pools
    CHECK_EQ(t->create(mm::BoCreateIn{513ull << 20, 0, mm::kDomainGtt, 0}, &h3, &sz3, &dom3, &bits3), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Gtt), 1);
    CHECK_EQ(t->create(mm::BoCreateIn{512ull << 20, 0, mm::kDomainGtt, 0}, &h3, &sz3, &dom3, &bits3), Status::Ok);
    CHECK_EQ(dom3, 2u);
    // free the big BOs explicitly before the leak check
    CHECK_EQ(t->free(mm::toUserspace(h), 0), Status::Ok);
    CHECK_EQ(t->free(mm::toUserspace(h2), 0), Status::Ok);
    CHECK_EQ(t->free(mm::toUserspace(h3), 0), Status::Ok);
    dev.deleteTable(t);
    dev.expectNoLeaks();
    printf("  shell #17 budgets: 257 MiB opaque colour BO + mixed CPU-visible/GTT BOs OK\n");
}

// ---- 3. high-UMA overflow fallback (opt-in; never for CPU-mappable requests) -------------------------------------
static void testHighUmaOverflowFallback() {
    SimDev dev;
    dev.pool.setMode(1);                               // 64 MiB pilot window
    mm::Budgets b{};
    b.visTotal = 1ull << 20;                           // small visible pool so overflow is cheap to reach
    b.hiTotal = 2ull << 20;
    b.gttCap = 1ull << 20;
    b.umaFullGttCap = 1ull << 20;
    b.gttMaxBo = 1ull << 20;
    b.hostCap = 1ull << 20;
    b.hostMaxBo = 1ull << 20;
    b.vramOverflowToHiUma = true;
    mm::BoTable *t = dev.newTable(b);

    mm::BoHandle h{}; uint64_t sz = 0; uint32_t dom = 0, bits = 0;
    // CPU-mappable fills the visible pool
    CHECK_EQ(t->create(mm::BoCreateIn{900ull << 10, 0, mm::kDomainVram, mm::kCreateCpuAccessRequired}, &h, &sz, &dom,
                        &bits), Status::Ok);
    CHECK(bits & mm::kPlacedCpuMappable);
    // a second CPU-mappable request is refused: it MUST NOT go to the GPU-only high-UMA pool
    mm::BoHandle hc{}; uint64_t szc = 0; uint32_t domc = 0, bitsc = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{512ull << 10, 0, mm::kDomainVram, mm::kCreateCpuAccessRequired}, &hc, &szc, &domc,
                        &bitsc), Status::NoMemory);
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Vis), 1);
    // a plain VRAM request (no CPU_ACCESS_REQUIRED: e.g. an opaque image) overflowing the visible pool takes the
    // high-UMA carve-out via the additive fallback: Backing::Uma, kPlacedHiPool, no CPU map
    mm::BoHandle hu{}; uint64_t szu = 0; uint32_t domu = 0, bitsu = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{8ull << 20, 0, mm::kDomainVram, 0}, &hu, &szu, &domu, &bitsu), Status::Ok);
    CHECK_EQ(domu, 4u);
    CHECK(bitsu & mm::kPlacedHiPool);
    CHECK(!(bitsu & mm::kPlacedCpuMappable));
    t->lock();
    const mm::Bo *bo = t->lookupUserspace(mm::toUserspace(hu));
    CHECK(bo != nullptr && bo->backing == mm::Backing::Uma);
    t->unlock();
    CHECK_EQ(t->stats().hiUsed, 0ull);                 // UMA carve-out, not the wired high pool
    CHECK_EQ(t->stats().umaUsed, 8ull << 20);
    // NO_CPU_ACCESS keeps its existing top-of-create UMA path
    mm::BoHandle hn{}; uint64_t szn = 0; uint32_t domn = 0, bitsn = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{4ull << 20, 0, mm::kDomainVram, mm::kCreateNoCpuAccess}, &hn, &szn, &domn, &bitsn),
             Status::Ok);
    CHECK(bitsn & mm::kPlacedHiPool);
    // the default (fallback off) refuses the same plain overflow instead of using UMA
    mm::Budgets off = b; off.vramOverflowToHiUma = false;
    CHECK_EQ(t->free(mm::toUserspace(hu), 0), Status::Ok);
    CHECK_EQ(t->free(mm::toUserspace(hn), 0), Status::Ok);
    CHECK_EQ(t->free(mm::toUserspace(h), 0), Status::Ok);
    dev.deleteTable(t);
    dev.expectNoLeaks();
    {
        SimDev dev2;
        dev2.pool.setMode(1);
        mm::BoTable *t2 = dev2.newTable(off);
        mm::BoHandle a{}; uint64_t asz = 0; uint32_t adom = 0, abits = 0, bdom = 0, bbits = 0;
        mm::BoHandle b1{}; uint64_t bsz = 0;
        CHECK_EQ(t2->create(mm::BoCreateIn{900ull << 10, 0, mm::kDomainVram, mm::kCreateCpuAccessRequired}, &a, &asz,
                            &adom, &abits), Status::Ok);
        CHECK_EQ(t2->create(mm::BoCreateIn{8ull << 20, 0, mm::kDomainVram, 0}, &b1, &bsz, &bdom, &bbits),
                 Status::NoMemory);
        t2->closeAll();
        dev2.deleteTable(t2);
        dev2.expectNoLeaks();
    }
    printf("  vramOverflowToHiUma fallback (plain -> high-UMA; CPU-mappable never) OK\n");
}

// ---- 4. refusal telemetry: exact pool, request, occupancy; rate limited ------------------------------------------
static void testRefusalTelemetry() {
    SimDev dev;
    dev.pool.setMode(1);
    mm::Budgets b{};
    b.visTotal = 64ull << 10;                          // tiny pools: every refusal is cheap and allocation-free
    b.hiTotal = 64ull << 10;
    b.gttCap = 64ull << 10;
    b.umaFullGttCap = 64ull << 10;
    b.gttMaxBo = 64ull << 10;
    b.hostCap = 64ull << 10;
    b.hostMaxBo = 64ull << 10;
    mm::BoTable *t = dev.newTable(b);
    // fill the visible pool exactly (64 KiB)
    mm::BoHandle ok{}; uint64_t oksz = 0; uint32_t okdom = 0, okbits = 0;
    CHECK_EQ(t->create(mm::BoCreateIn{64ull << 10, 0, mm::kDomainVram, mm::kCreateCpuAccessRequired}, &ok, &oksz,
                        &okdom, &okbits), Status::Ok);
    // 40 refused allocations (4 KiB VRAM plain -> vis full, no UMA? SimDev pool mode 0? default mode 0: no UMA
    // window = refused with Refusal::Vis): the first 16 log lines mention the exact pool/request/occupancy.
    for (int i = 0; i < 40; i++) {
        mm::BoHandle h{}; uint64_t sz = 0; uint32_t dom = 0, bits = 0;
        CHECK_EQ(t->create(mm::BoCreateIn{4096, 0, mm::kDomainVram, 0}, &h, &sz, &dom, &bits), Status::NoMemory);
    }
    CHECK_EQ(dev.budget.refusals(mm::Refusal::Vis), 40);
    const std::vector<std::string> lines = logLines(dev, "bo refused:");
    CHECK_EQ(lines.size(), 16u);                       // first 16 logged, the rest rate-limited
    CHECK(lines[0].find("vram visible") != std::string::npos);
    CHECK(lines[0].find("sz=4096") != std::string::npos);
    CHECK(lines[0].find("dom=0x4") != std::string::npos);
    CHECK(lines[0].find("vis=65536/65536") != std::string::npos);
    CHECK(lines[0].find("hi=0/65536") != std::string::npos);
    CHECK(lines[0].find("gtt=0/65536") != std::string::npos);
    CHECK(lines[0].find("bos=1/4096") != std::string::npos);
    CHECK_EQ(t->free(mm::toUserspace(ok), 0), Status::Ok);
    dev.deleteTable(t);
    dev.expectNoLeaks();
    // a fresh table (fresh rate limit): a GTT refusal names the GTT pool and the requested size
    SimDev devg;
    mm::BoTable *tg = devg.newTable(b);
    mm::BoHandle g{}; uint64_t gsz = 0; uint32_t gdom = 0, gbits = 0;
    CHECK_EQ(tg->create(mm::BoCreateIn{65536 + 4096, 0, mm::kDomainGtt, 0}, &g, &gsz, &gdom, &gbits), Status::NoMemory);
    const std::vector<std::string> glines = logLines(devg, "bo refused: gtt");
    CHECK_EQ(glines.size(), 1u);
    CHECK(glines[0].find("sz=69632") != std::string::npos);
    CHECK(glines[0].find("gtt=0/65536") != std::string::npos);
    devg.deleteTable(tg);
    devg.expectNoLeaks();
    printf("  refusal telemetry: pooled reason + occupancy + rate limit OK\n");
}

int main() {
    testLegacyDefaultsAreTheBottleneck();
    testShellBudgetsAcceptOpaque257MiB();
    testHighUmaOverflowFallback();
    testRefusalTelemetry();
    printf("test_bo_table_spill: OK\n");
    return 0;
}
