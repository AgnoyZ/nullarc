// SPDX-License-Identifier: MIT
// test_mes11_bootstrap.cpp -- Item #77 (B-35 / KI-05): the in-kernel one-shot MES/KIQ bring-up.
//
// The sequence under test is the one tools/phxctl/mesboot.c performs from userspace through the root-only DEBUG
// selectors. This test pins, against a recording mock of the BAR0/BAR2 seam:
//   * the exact register, MQD, ring and MES-API packet values (including the B-34 CP doorbell range / MAX_CONTEXT /
//     DEVICE_ID, the KIQ and scheduler HQD program, the clear-state buffer in both the RLIC buffer and the gfx ring);
//   * SDMA0 stayed HALTED by default and is only touched with the audited opt-in flag;
//   * one-shot: a second bootstrap is refused with Busy and writes nothing, whether the first succeeded or failed;
//   * root-only, unknown flags and a geometry mismatch all fail closed with ZERO writes;
//   * every write lands inside the proven layout (no out-of-aperture offset).
#include <cstdio>
#include <map>
#include <utility>
#include <vector>

#include "os_sim_harness.h"
#include "ip/mes11_bootstrap.h"

using namespace phx;
using namespace phx::test;

namespace {

constexpr uint32_t S0(uint32_t off) { return 0x1260u + off; }
constexpr uint32_t S1(uint32_t off) { return 0xA000u + off; }

constexpr uint32_t hdr(uint32_t op) { return 1u | (op << 4) | (64u << 12); }
constexpr uint32_t kQueryHdr = hdr(11);

// A recording MES firmware: the QUERY frame's fence value is copied to SCH_WB+32 and the API status to +64 as soon
// as the scheduler doorbell rings, exactly as the MES does. `answer` false emulates a MES that never completes.
struct FakeIo : public phx::ip::BootIo {
    std::map<uint32_t, uint32_t> regs;
    std::map<uint32_t, uint32_t> regWrites;
    std::map<uint64_t, uint32_t> vram;
    std::map<uint64_t, uint64_t> vramWrites;
    std::vector<std::pair<uint64_t, uint64_t>> doorbells;
    // Every register write in order: the HQD registers are per (me, pipe) and share one address, so parity for the
    // KIQ and the scheduler must be read under the GRBM select that was live when they were written.
    std::vector<std::pair<uint32_t, uint32_t>> log;
    uint32_t delays = 0, sleeps = 0;
    uint32_t totalRegWrites = 0, totalVramWrites = 0;
    bool answer = true;
    bool outOfBounds = false;
    bool misaligned = false;

    uint32_t rd(uint32_t reg) override {
        auto it = regs.find(reg);
        return it == regs.end() ? 0u : it->second;
    }
    void wr(uint32_t reg, uint32_t value) override {
        regs[reg] = value;
        regWrites[reg]++;
        totalRegWrites++;
        log.push_back({reg, value});
    }
    void vramWr(uint64_t off, uint32_t value) override {
        if (off & 3ull) misaligned = true;
        if (off + 4 > phx::ip::kBootMaxOff) outOfBounds = true;
        vram[off] = value;
        vramWrites[off]++;
        totalVramWrites++;
    }
    uint32_t vramRd(uint64_t off) override {
        auto it = vram.find(off);
        return it == vram.end() ? 0u : it->second;
    }
    void doorbell(uint64_t off, uint64_t value) override {
        doorbells.push_back({off, value});
        if (!answer || off != static_cast<uint64_t>(phx::ip::kBootDbSched) * 4ull) return;
        // The last QUERY frame below the write pointer carries the sequence the MES must report.
        uint32_t seq = 0;
        for (uint64_t base = 0; base + 4 <= value; base += 64) {
            const uint64_t o = phx::ip::kBootSchRingOff + base * 4ull;
            if (vram[o] == kQueryHdr) seq = vram[o + 4 * 4];
        }
        vram[phx::ip::kBootSchWbOff + 32] = seq;
        vram[phx::ip::kBootSchWbOff + 64] = 1;
    }
    void delayUs(uint32_t) override { delays++; }
    void sleepUs(uint32_t) override { sleeps++; }
};

phx::ip::BootGeometry liveGeometry() {
    phx::ip::BootGeometry live{};
    live.mcBase = 0x8000000000ull;
    live.fbPhys = 0x780000000ull;
    live.fbBytes = 0x100000000ull;
    live.apertureBytes = 0x10000000ull;
    return phx::ip::MesBootstrap::derive(live);
}

// The last value written to `reg` while GRBM_GFX_INDEX selected `sel` (pipe | me<<2 | vmid<<4 | queue<<8).
uint32_t hqdUnder(const FakeIo &io, uint32_t sel, uint32_t reg) {
    uint32_t cur = 0xFFFFFFFFu, seen = 0;
    for (const auto &e : io.log) {
        if (e.first == S1(0x900)) cur = e.second;
        else if (e.first == reg && cur == sel) seen = e.second;
    }
    return seen;
}

// ---- geometry ------------------------------------------------------------------------------------------------------
void testGeometry() {
    const phx::ip::BootGeometry g = liveGeometry();
    CHECK(phx::ip::MesBootstrap::geometryValid(g));
    CHECK_EQ(g.tablePhysical, 0x782400000ull);
    CHECK_EQ(g.defaultPhysical, 0x782440000ull);
    CHECK_EQ(g.tmrPhysical, 0x788000000ull);
    CHECK_EQ(g.systemLow, static_cast<uint32_t>(0x8000000000ull >> 18));
    CHECK_EQ(g.systemHigh, static_cast<uint32_t>((0x8000000000ull + 0x100000000ull - 1) >> 18));

    // Every field the shell could get wrong fails closed.
    phx::ip::BootGeometry b = g;
    b.mcBase = 0x800000000ull;
    CHECK(!phx::ip::MesBootstrap::geometryValid(b));
    b = g;
    b.fbPhys = g.fbPhys + 1;
    CHECK(!phx::ip::MesBootstrap::geometryValid(b));
    b = g;
    b.fbBytes = 0x8000000ull;   // not the live aperture
    CHECK(!phx::ip::MesBootstrap::geometryValid(b));
    b = g;
    b.apertureBytes = 0x2000000ull;   // cannot hold the layout
    CHECK(!phx::ip::MesBootstrap::geometryValid(b));
    b = g;
    b.tablePhysical += 0x1000;
    CHECK(!phx::ip::MesBootstrap::geometryValid(b));
    b = g;
    b.defaultPhysical += 0x1000;
    CHECK(!phx::ip::MesBootstrap::geometryValid(b));
    b = g;
    b.systemLow += 1;
    CHECK(!phx::ip::MesBootstrap::geometryValid(b));
    b = g;
    b.systemHigh += 1;
    CHECK(!phx::ip::MesBootstrap::geometryValid(b));
}

// init() refuses a bad geometry (or no seam) without invoking a single callback.
void testInitRefuses() {
    FakeIo io;
    phx::ip::MesBootstrap m;
    CHECK(m.init(nullptr, liveGeometry()) == Status::BadArgument);
    CHECK(!m.ready());
    phx::ip::BootGeometry b = liveGeometry();
    b.fbPhys += 0x1000;   // no longer 16 MiB aligned
    CHECK(m.init(&io, b) == Status::BadArgument);
    CHECK(!m.ready());
    CHECK_EQ(io.totalRegWrites, 0u);
    CHECK_EQ(io.totalVramWrites, 0u);
    // A refused object must not bootstrap either.
    CHECK(m.bootstrap(0, true) == Status::NotReady);
    CHECK(!m.latched());
    CHECK_EQ(io.totalRegWrites, 0u);
}

// ---- the access predicate and the one-shot latch -------------------------------------------------------------------
void testAccessAndLatch() {
    FakeIo io;
    phx::ip::MesBootstrap m;
    CHECK(m.init(&io, liveGeometry()) == Status::Ok);
    CHECK(m.ready());

    // Not root: refused, nothing written, and the one shot is NOT consumed.
    CHECK(m.bootstrap(0, false) == Status::Unsupported);
    CHECK(!m.latched());
    CHECK_EQ(io.totalRegWrites, 0u);
    CHECK_EQ(io.totalVramWrites, 0u);

    // Unknown flag bits: refused, nothing written, one shot still available.
    CHECK(m.bootstrap(phx::ip::kBootFlagsKnown | 0x80000000u, true) == Status::BadArgument);
    CHECK(!m.latched());
    CHECK_EQ(io.totalRegWrites, 0u);

    // The real run, then a second one that must not touch the hardware again.
    CHECK(m.bootstrap(phx::ip::kBootFlagUnhaltSdma, true) == Status::Ok);
    CHECK(m.latched());
    CHECK(m.succeeded());
    CHECK(m.phase() == phx::ip::MesBootstrap::Phase::Done);
    const uint32_t rw = io.totalRegWrites, vw = io.totalVramWrites;
    const auto dbs = io.doorbells.size();
    CHECK(dbs > 0);

    CHECK(m.bootstrap(0, true) == Status::Busy);
    CHECK(m.bootstrap(phx::ip::kBootFlagUnhaltSdma, true) == Status::Busy);
    CHECK_EQ(io.totalRegWrites, rw);
    CHECK_EQ(io.totalVramWrites, vw);
    CHECK_EQ(io.doorbells.size(), dbs);
}

// A failed run is latched too: a second attempt must never re-program a live GPU.
void testFailureLatch() {
    FakeIo io;
    io.answer = false;   // the MES never completes the QUERY fence
    phx::ip::MesBootstrap m;
    CHECK(m.init(&io, liveGeometry()) == Status::Ok);
    CHECK(m.bootstrap(0, true) == Status::Timeout);
    CHECK(m.latched());
    CHECK(!m.succeeded());
    CHECK(m.phase() == phx::ip::MesBootstrap::Phase::HwResources);
    const uint32_t rw = io.totalRegWrites, vw = io.totalVramWrites;
    CHECK(m.bootstrap(0, true) == Status::Busy);
    CHECK_EQ(io.totalRegWrites, rw);
    CHECK_EQ(io.totalVramWrites, vw);
    // The bounded wait is bounded: 400 fence polls plus the two register settles (gart, mes_start).
    CHECK_EQ(io.sleeps, 402u);
}

// ---- exact sequence parity with tools/phxctl/mesboot.c ------------------------------------------------------------
void testSequenceParity() {
    FakeIo io;
    // SDMA0 comes up halted; the opt-in path reads these origins back.
    io.regs[S1(0x589a)] = 1u;
    phx::ip::MesBootstrap m;
    CHECK(m.init(&io, liveGeometry()) == Status::Ok);
    CHECK(m.bootstrap(phx::ip::kBootFlagUnhaltSdma, true) == Status::Ok);
    CHECK(!io.outOfBounds);
    CHECK(!io.misaligned);

    // full.sh prelude.
    CHECK_EQ(io.regs[0x0DE0u], 1u);
    CHECK_EQ(io.regs[0xA802u], 0u);
    CHECK_EQ(io.regs[0xA803u], 0x01000000u);

    // GART VA window and the physical page-directory base (physical, not MC).
    // The low word carries GART_VA bits 12..43, the high word bits 44.. (mesboot casts the shifted value to u32).
    CHECK_EQ(io.regs[S0(0x1713)], 0xFFF00000u);
    CHECK_EQ(io.regs[S0(0x1714)], 7u);   // GART_VA >> 44
    CHECK_EQ(io.regs[S0(0x1733)], 0xFFF07FFFu);
    CHECK_EQ(io.regs[S0(0x1734)], 7u);
    CHECK_EQ(io.regs[S0(0x16f3)], 0x82400001u);
    CHECK_EQ(io.regs[S0(0x16f4)], 7u);
    // System aperture and defaults.
    CHECK_EQ(io.regs[S0(0x167d)], liveGeometry().systemLow);
    CHECK_EQ(io.regs[S0(0x167e)], liveGeometry().systemHigh);
    CHECK_EQ(io.regs[S0(0x15a8)], 0x782440u);
    CHECK_EQ(io.regs[S0(0x15a9)], 0u);
    CHECK_EQ(io.regs[S0(0x15bc)], 0x00080e01u);   // GCVM_L2_CNTL
    CHECK_EQ(io.regs[S0(0x15bd)], 0x00000003u);   // invalidate all L1 + L2
    CHECK_EQ(io.regs[S0(0x1688)], 0x01fffe01u);   // GCVM_CONTEXT0_CNTL: enable, 256 MiB depth
    // Invalidation engine 0 is programmed in the GC segment1-style absolute window, as mesboot writes it.
    CHECK_EQ(io.regs[0x292fu], 0xffffffffu);
    CHECK_EQ(io.regs[0x2930u], 0x0000001fu);
}

// (kept separate so the parity body above reads in mesboot order)
void testGartTable() {
    FakeIo io;
    phx::ip::MesBootstrap m;
    CHECK(m.init(&io, liveGeometry()) == Status::Ok);
    CHECK(m.bootstrap(0, true) == Status::Ok);

    const uint64_t fb = 0x780000000ull;
    CHECK_EQ(io.vram[phx::ip::kBootGartPtOff], static_cast<uint32_t>((fb | 0x71ull) & 0xffffffffull));
    CHECK_EQ(io.vram[phx::ip::kBootGartPtOff + 4], static_cast<uint32_t>((fb | 0x71ull) >> 32));
    // Second entry: +4 KiB, still VALID|EXEC|READ|WRITE.
    const uint64_t p1 = fb + 4096;
    CHECK_EQ(io.vram[phx::ip::kBootGartPtOff + 8], static_cast<uint32_t>(p1 | 0x71ull));
    CHECK_EQ(io.vram[phx::ip::kBootGartPtOff + 12], static_cast<uint32_t>((p1 | 0x71ull) >> 32));
    // Last entry.
    const uint64_t pl = fb + (phx::ip::kBootGartEntries - 1) * 4096;
    const uint64_t lastOff = phx::ip::kBootGartPtOff + (phx::ip::kBootGartEntries - 1) * 8;
    CHECK_EQ(io.vram[lastOff], static_cast<uint32_t>(pl | 0x71ull));
    CHECK_EQ(io.vram[lastOff + 4], static_cast<uint32_t>((pl | 0x71ull) >> 32));

    // The dedicated zero page after the table is fully cleared (4 KiB).
    for (uint32_t i = 0; i < 1024; i += 257)
        CHECK_EQ(io.vramWrites[phx::ip::kBootDefaultOff + i * 4ull], 1ull);
    CHECK_EQ(io.vram[phx::ip::kBootDefaultOff + 4092], 0u);

    // B-34: the CP state Linux programs BEFORE any queue is mapped.
    CHECK_EQ(io.regs[S0(0x1dfc)], 0x000u);   // CP_MEC_DOORBELL_RANGE_LOWER
    CHECK_EQ(io.regs[S0(0x1dfd)], 0x450u);   // CP_MEC_DOORBELL_RANGE_UPPER
    CHECK_EQ(io.regs[S0(0x1e4e)], 7u);       // CP_MAX_CONTEXT
    CHECK_EQ(io.regs[S0(0x1deb)], 1u);       // CP_DEVICE_ID
    // The gfx ring's own doorbell lives in CP_RB's range, not MEC's.
    CHECK_EQ(io.regs[S0(0x1dfa)], 0x458u);
    CHECK_EQ(io.regs[S0(0x1dfb)], 0x7f8u);
}

void testQueueAndPacketParity() {
    FakeIo io;
    phx::ip::MesBootstrap m;
    CHECK(m.init(&io, liveGeometry()) == Status::Ok);
    CHECK(m.bootstrap(0, true) == Status::Ok);
    const uint64_t mc = 0x8000000000ull;

    // ---- KIQ: me3 pipe1 queue0, MQD at 0x2502000, the KiQ register pq 0xd8308011.
    const uint64_t kiqMqd = phx::ip::kBootKiqMqdOff;
    CHECK_EQ(io.vram[kiqMqd + 0 * 4], 0xC0310800u);
    CHECK_EQ(io.vram[kiqMqd + 128 * 4], static_cast<uint32_t>((mc + kiqMqd) & ~3ull));
    CHECK_EQ(io.vram[kiqMqd + 129 * 4], static_cast<uint32_t>((mc + kiqMqd) >> 32));
    CHECK_EQ(io.vram[kiqMqd + 132 * 4], 0x0be05501u);   // persistent_state, PRELOAD 0x55
    CHECK_EQ(io.vram[kiqMqd + 136 * 4], static_cast<uint32_t>((mc + phx::ip::kBootKiqRingOff) >> 8));
    CHECK_EQ(io.vram[kiqMqd + 143 * 4], (phx::ip::kBootDbKiq << 2) | (1u << 30));
    CHECK_EQ(io.vram[kiqMqd + 145 * 4], 0xD8308909u);   // ring pq
    CHECK_EQ(io.vram[kiqMqd + 162 * 4], 0x00000100u);
    CHECK_EQ(io.vram[kiqMqd + 167 * 4], 8u);
    // The HQD registers are shared per (me, pipe): read them under the KIQ's GRBM select (me3 pipe1 = 0x0d).
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fba)), 0xd8308011u);
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fa9)), static_cast<uint32_t>((mc + kiqMqd) & ~3ull));
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1faa)), static_cast<uint32_t>((mc + kiqMqd) >> 32));
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fb1)), static_cast<uint32_t>((mc + phx::ip::kBootKiqRingOff) >> 8));
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fb4)), static_cast<uint32_t>((mc + phx::ip::kBootKiqWbOff) & ~3ull));
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fb6)), static_cast<uint32_t>((mc + phx::ip::kBootKiqWbOff + 16) & ~7ull));
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fb8)), (phx::ip::kBootDbKiq << 2) | (1u << 30));
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fad)), 0x0be05501u);
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fab)), 1u);
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fcb)), 0u);
    CHECK_EQ(hqdUnder(io, 0x0Du, S0(0x1fac)), 0u);

    // ---- Scheduler queue: me3 pipe0 queue0 (GRBM select 0x0c), the shared ring pq.
    CHECK_EQ(hqdUnder(io, 0x0Cu, S0(0x1fba)), 0xD8308909u);
    CHECK_EQ(hqdUnder(io, 0x0Cu, S0(0x1fa9)), static_cast<uint32_t>((mc + phx::ip::kBootSchMqdOff) & ~3ull));
    CHECK_EQ(hqdUnder(io, 0x0Cu, S0(0x1fb8)), (phx::ip::kBootDbSched << 2) | (1u << 30));
    CHECK_EQ(hqdUnder(io, 0x0Cu, S0(0x1fab)), 1u);

    // ---- Compute queue MQD: doorbell 6, 1024 dwords.
    CHECK_EQ(io.vram[phx::ip::kBootCmpMqdOff + 143 * 4], (phx::ip::kBootDbCompute << 2) | (1u << 30));
    CHECK_EQ(io.vram[phx::ip::kBootCmpMqdOff + 130 * 4], 1u);   // mqd_build's hqd_active default

    // ---- Gfx queue MQD (the mesboot gfx table, not the shared builder).
    const uint64_t gm = phx::ip::kBootGfxMqdOff;
    CHECK_EQ(io.vram[gm + 130 * 4], 1u);                 // cp_gfx_hqd_active
    CHECK_EQ(io.vram[gm + 135 * 4], 0x00000a01u);
    CHECK_EQ(io.vram[gm + 143 * 4], (phx::ip::kBootDbGfx << 2) | (1u << 30));
    CHECK_EQ(io.vram[gm + 145 * 4], 0x20A0080Au);        // RB_BUFSZ 2048 dw, RB_BLKSZ 8, KMD
    CHECK_EQ(io.vram[gm + 162 * 4], 0x00000100u);

    // ---- The clear-state preamble: in the RLC buffer and at the head of the gfx ring, 960 dwords each.
    for (uint32_t i = 0; i < 960; i += 97) {
        CHECK_EQ(io.vramWrites[phx::ip::kBootGfxCsbOff + i * 4ull], 1ull);   // RLC buffer: once
        CHECK_EQ(io.vramWrites[phx::ip::kBootGfxRingOff + i * 4ull], 2ull);  // ring: zeroed, then the preamble
    }
    CHECK_EQ(io.vram[phx::ip::kBootGfxRingOff + 960 * 4], 0u);   // the ring is clear after the preamble
    CHECK_EQ(io.regs[S1(0x989)], 960u);                        // RLC_CSIB_LENGTH
    CHECK_EQ(io.regs[S1(0x987)], static_cast<uint32_t>((mc + phx::ip::kBootGfxCsbOff) & ~3ull));
    CHECK_EQ(io.regs[S1(0x988)], static_cast<uint32_t>((mc + phx::ip::kBootGfxCsbOff) >> 32));

    // ---- The three MES API frames + their QUERY frames, exactly where mes_submit put them.
    const uint64_t R = phx::ip::kBootSchRingOff;
    CHECK_EQ(io.vram[R + 0], hdr(0));                     // SET_HW_RESOURCES
    CHECK_EQ(io.vram[R + 54 * 4], 0x447u);                // the mesboot sched_test flag set
    CHECK_EQ(io.vram[R + 1 * 4], 0x0000ff00u);
    CHECK_EQ(io.vram[R + 2 * 4], 0x0000ff00u);
    CHECK_EQ(io.vram[R + 13 * 4], 2u);
    CHECK_EQ(io.vram[R + 15 * 4], 0xfcu);
    CHECK_EQ(io.vram[R + 26 * 4], 0x1260u);
    CHECK_EQ(io.vram[R + 27 * 4], 0xA000u);
    CHECK_EQ(io.vram[R + 34 * 4], 0x13200u);
    CHECK_EQ(io.vram[R + 35 * 4], 0x1a000u);
    CHECK_EQ(io.vram[R + 42 * 4], 0x10a0u);
    CHECK_EQ(io.vram[R + 64 * 4], kQueryHdr);

    const uint64_t add = R + 128 * 4;
    CHECK_EQ(io.vram[add + 0], hdr(2));                   // ADD_QUEUE
    CHECK_EQ(io.vram[add + 18 * 4], phx::ip::kBootDbCompute);
    CHECK_EQ(io.vram[add + 19 * 4], static_cast<uint32_t>((mc + phx::ip::kBootCmpMqdOff) & ~3ull));
    CHECK_EQ(io.vram[add + 21 * 4], static_cast<uint32_t>((mc + phx::ip::kBootCmpWbOff + 16) & ~7ull));
    CHECK_EQ(io.vram[add + 27 * 4], 1u);                  // MES_QUEUE_TYPE_COMPUTE
    CHECK_EQ(io.vram[add + 36 * 4], 0x2000u);             // map_legacy_kq
    CHECK_EQ(io.vram[add + 64 * 4], kQueryHdr);

    const uint64_t gfx = R + 256 * 4;
    CHECK_EQ(io.vram[gfx + 0], hdr(2));
    CHECK_EQ(io.vram[gfx + 18 * 4], phx::ip::kBootDbGfx);
    CHECK_EQ(io.vram[gfx + 19 * 4], static_cast<uint32_t>((mc + phx::ip::kBootGfxMqdOff) & ~3ull));
    CHECK_EQ(io.vram[gfx + 27 * 4], 0u);                  // MES_QUEUE_TYPE_GFX
    CHECK_EQ(io.vram[gfx + 36 * 4], 0x2000u);

    // ---- Doorbells: three scheduler submits (wptr 128/256/384) and the gfx clear-state kick (960).
    CHECK_EQ(io.doorbells.size(), 4u);
    CHECK_EQ(io.doorbells[0].first, static_cast<uint64_t>(phx::ip::kBootDbSched) * 4ull);
    CHECK_EQ(io.doorbells[0].second, 128ull);
    CHECK_EQ(io.doorbells[1].second, 256ull);
    CHECK_EQ(io.doorbells[2].second, 384ull);
    CHECK_EQ(io.doorbells[3].first, static_cast<uint64_t>(phx::ip::kBootDbGfx) * 4ull);
    CHECK_EQ(io.doorbells[3].second, 960ull);
    CHECK_EQ(m.mesFence(), 3u);
    CHECK_EQ(io.vram[phx::ip::kBootGfxWbOff + 16], 960u);

    // ---- The adopted geometry the shell adopts from the Scheduler.
    const phx::ip::BootQueue c = m.computeQueue();
    CHECK_EQ(c.ringOff, phx::ip::kBootCmpRingOff);
    CHECK_EQ(c.ringDw, 1024ull);
    CHECK_EQ(c.wbOff, phx::ip::kBootCmpWbOff);
    CHECK_EQ(c.dbByte, 24ull);
    CHECK_EQ(c.wptr, 0ull);
    CHECK_EQ(c.fenceOff, phx::ip::kBootCmpFenceOff);
    const phx::ip::BootQueue g = m.gfxQueue();
    CHECK_EQ(g.ringOff, phx::ip::kBootGfxRingOff);
    CHECK_EQ(g.ringDw, 2048ull);
    CHECK_EQ(g.dbByte, 0x458ull);
    CHECK_EQ(g.wptr, 960ull);
    CHECK_EQ(g.fenceOff, phx::ip::kBootGfxFenceOff);
}

// SDMA0 is HALTED unless the audited opt-in flag is set; with it, the read-back proves the unhalt.
void testSdmaOptIn() {
    {
        FakeIo io;
        io.regs[S1(0x589a)] = 1u;
        phx::ip::MesBootstrap m;
        CHECK(m.init(&io, liveGeometry()) == Status::Ok);
        CHECK(m.bootstrap(0, true) == Status::Ok);
        CHECK_EQ(io.regWrites.count(S1(0x589a)), 0u);
        CHECK_EQ(io.regWrites.count(S0(0x001c)), 0u);
        CHECK_EQ(io.regWrites.count(S0(0x005c)), 0u);
        CHECK_EQ(io.regs[S1(0x589a)], 1u);   // still halted
    }
    {
        FakeIo io;
        io.regs[S1(0x589a)] = 1u;
        phx::ip::MesBootstrap m;
        CHECK(m.init(&io, liveGeometry()) == Status::Ok);
        CHECK(m.bootstrap(phx::ip::kBootFlagUnhaltSdma, true) == Status::Ok);
        CHECK_EQ(io.regs[S1(0x589a)], 0u);
        CHECK_EQ(io.regs[S0(0x001c)], 1u << 28);
        CHECK_EQ(io.regs[S0(0x005c)], 2u);
    }
    // A read-back that does not take is reported, not mistaken for "SDMA0 running": the halt is put back and the
    // rest of the bring-up continues, exactly as mesboot does.
    {
        struct StuckSdma final : public FakeIo {
            void wr(uint32_t reg, uint32_t value) override {
                FakeIo::wr(reg, value);
                if (reg == S1(0x589a)) regs[reg] = 1u;   // the halt never lifts
            }
        } stuck;
        stuck.regs[S1(0x589a)] = 1u;
        phx::ip::MesBootstrap s;
        CHECK(s.init(&stuck, liveGeometry()) == Status::Ok);
        CHECK(s.bootstrap(phx::ip::kBootFlagUnhaltSdma, true) == Status::Ok);
        CHECK(s.latched());
        CHECK(s.succeeded());
        CHECK(!s.sdmaVerified());
        CHECK_EQ(stuck.regs[S1(0x589a)], 1u);          // rolled back to halted
        CHECK(s.computeQueue().ringDw == 1024);        // the rest of the bring-up still completed
    }
}

} // namespace

int main() {
    testGeometry();
    testInitRefuses();
    testAccessAndLatch();
    testFailureLatch();
    testSequenceParity();
    testGartTable();
    testQueueAndPacketParity();
    testSdmaOptIn();
    std::printf("mes11 bootstrap: OK\n");
    return 0;
}
