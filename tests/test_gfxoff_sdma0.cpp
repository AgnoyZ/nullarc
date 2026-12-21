// SPDX-License-Identifier: MIT
// tests/test_gfxoff_sdma0.cpp — Offline unit tests for Item #123 GFXOFF + SDMA0 hardening.
//
// Validates:
//   1. Safe opt-in SDMA0 unhalt (`Gfxoff::unhaltSdma()`):
//      - Refuses with NotReady when device not ready or GRBM_STATUS is 0 / 0xFFFFFFFF;
//      - Clears F32_CNTL.HALT, sets SDMA0_CNTL bit 28 + SDMA0_RLC_CGCG_CTRL bit 1, verifies readback;
//      - Is idempotent (no unnecessary writes) when already unhalted + CGCG-ready;
//      - Rolls back to halted (restores HALT, CNTL, CGCG) on readback mismatch or all-ones decode;
//      - Wakes parked GFX (DisallowGfxOff) before touching SDMA0 registers;
//      - Allows subsequent GFXOFF arming once verified.
//   2. Nested `disallow()` / `allow()` refcount discipline:
//      - Multiple nested holds keep GFX awake and block tick() from arming until count returns to 0;
//      - DisallowGfxOff is only emitted once on the 0->1 transition while parked;
//      - Extra allow() calls saturate at 0 (no underflow).
//   3. Fault-triggered fail-closed auto-disable (`Gfxoff::faultDisable()`):
//      - While parked (Allowed): immediately sets enabled=false, sends DisallowGfxOff, sets
//        State::Disabled, sets Refusal::FaultDisabled, sets faultDisabled()=true;
//      - Subsequent tick() calls never re-arm GFXOFF;
//      - While Armed (not parked): disables immediately without sending spurious DisallowGfxOff;
//      - While Disabled (never enabled): no-op, does not trip faultDisabled() or emit SMU traffic;
//      - Explicit re-enable via setEnabled(true) clears faultDisabled() and resumes normal arming.
//   4. `kKextBuild == 36` invariant and shell-level kill-switch / pending-loop guard contract.
#include "os_sim_harness.h"
#include "phx_ip.h"
#include "ip/gfxoff.h"
#include "PhxV2Tables.h"

#include <cstdio>
#include <utility>
#include <vector>

using namespace phx;

namespace {

struct FakeIo final : public ip::GfxoffIo {
    bool ready_ = true;
    bool parked = false;
    uint32_t grbmStatus = 0xA800302Cu;
    uint32_t sdmaF32 = ip::kGfxoffSdmaHaltBit;   // starts halted
    uint32_t sdmaCntl = 0x00002440u;             // missing bit 28
    uint32_t sdmaCgcg = 0x00000000u;             // missing bit 1
    uint32_t sdmaStatus = 0x46dee557u;
    uint32_t sdmaRbCntl = 0x00841815u;
    uint32_t rlcPgCntl = 0;
    uint32_t rlcPgDelay3 = 0;

    bool dropF32Write = false;
    bool dropCntlWrite = false;
    bool dropCgcgWrite = false;
    bool failDisallow = false;

    uint32_t smuAllow = 0, smuDisallow = 0;
    uint32_t mmioWrites = 0, mmioReads = 0;
    std::vector<std::pair<uint32_t, uint32_t>> writeLog;

    bool smu(uint32_t msg, uint32_t) override {
        if (msg == ip::kGfxoffMsgAllowGfxOff) {
            smuAllow++;
            parked = true;
            return true;
        }
        if (msg == ip::kGfxoffMsgDisallowGfxOff) {
            smuDisallow++;
            if (failDisallow) return false;
            parked = false;
            return true;
        }
        return true;
    }
    uint32_t rd(uint32_t reg) override {
        mmioReads++;
        if (reg == ip::kGfxoffRegGrbmStatus) return parked ? 0u : grbmStatus;
        if (reg == ip::kGfxoffRegSdma0F32Cntl) return sdmaF32;
        if (reg == ip::kGfxoffRegSdma0Cntl) return sdmaCntl;
        if (reg == ip::kGfxoffRegSdma0RlcCgcg) return sdmaCgcg;
        if (reg == ip::kGfxoffRegSdma0Status) return sdmaStatus;
        if (reg == ip::kGfxoffRegSdma0RbCntl) return sdmaRbCntl;
        if (reg == ip::kGfxoffRegRlcPgCntl) return rlcPgCntl;
        if (reg == ip::kGfxoffRegRlcPgDelay3) return rlcPgDelay3;
        if (reg == ip::kGfxoffRegRlcSafeMode) return 0u;
        return 0u;
    }
    void wr(uint32_t reg, uint32_t val) override {
        mmioWrites++;
        writeLog.push_back({reg, val});
        if (reg == ip::kGfxoffRegSdma0F32Cntl && !dropF32Write) sdmaF32 = val;
        if (reg == ip::kGfxoffRegSdma0Cntl && !dropCntlWrite) sdmaCntl = val;
        if (reg == ip::kGfxoffRegSdma0RlcCgcg && !dropCgcgWrite) sdmaCgcg = val;
        if (reg == ip::kGfxoffRegRlcPgCntl) rlcPgCntl = val;
        if (reg == ip::kGfxoffRegRlcPgDelay3) rlcPgDelay3 = val;
    }
    void delayUs(uint32_t) override {}
    bool ready() override { return ready_; }
};

struct Os {
    phx_os_ctx *os = nullptr;
    Os() {
        struct phx_os_pci_info info{};
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1;
        cfg.log_to_stderr = 0;
        phx_os_sim_configure(os, &cfg);
    }
    ~Os() { phx_os_ctx_destroy(os); }
    uint64_t now() const { return phx_os_time_ns(os); }
    void advanceMs(uint64_t ms) { phx_os_sim_advance(os, ms * 1000000ull); }
};

void testSdmaUnhaltHappyPathAndIdempotency() {
    Os o;
    FakeIo io;
    ip::Gfxoff g;
    CHECK_EQ(g.init(o.os, &io, false, 0), Status::Ok);

    // Not ready -> refused with zero MMIO writes.
    io.ready_ = false;
    CHECK_EQ(g.unhaltSdma(), Status::NotReady);
    CHECK_EQ(io.mmioWrites, 0u);
    CHECK_EQ(g.sdmaOk(), -1);

    // Ready, but GRBM_STATUS = 0 (unpowered) or 0xFFFFFFFF (invalid decode) -> NotReady, zero writes.
    io.ready_ = true;
    io.grbmStatus = 0u;
    CHECK_EQ(g.unhaltSdma(), Status::NotReady);
    CHECK_EQ(io.mmioWrites, 0u);
    io.grbmStatus = 0xFFFFFFFFu;
    CHECK_EQ(g.unhaltSdma(), Status::NotReady);
    CHECK_EQ(io.mmioWrites, 0u);

    // Powered -> unhalt writes all 3 registers and verifies readback.
    io.grbmStatus = 0xA800302Cu;
    CHECK_EQ(g.unhaltSdma(), Status::Ok);
    CHECK_EQ(io.sdmaF32 & ip::kGfxoffSdmaHaltBit, 0u);
    CHECK((io.sdmaCntl & ip::kGfxoffSdmaCntlCgcg) != 0u);
    CHECK((io.sdmaCgcg & ip::kGfxoffSdmaCgcgIntEn) != 0u);
    CHECK_EQ(g.sdmaOk(), 1);
    CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::None));
    CHECK(g.sdmaDiag().sampled);
    const uint32_t writesAfterFirst = io.mmioWrites;
    CHECK_EQ(writesAfterFirst, 3u);

    // Second call is idempotent: zero new writes.
    CHECK_EQ(g.unhaltSdma(), Status::Ok);
    CHECK_EQ(io.mmioWrites, writesAfterFirst);

    // Enabling GFXOFF now succeeds immediately on tick().
    g.setEnabled(true);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK(g.allowed());
    CHECK_EQ(g.entries(), 1u);
    g.destroy();
}

void testSdmaUnhaltRollbackOnFailure() {
    // Dropped F32 write -> F32 stays halted, CNTL & CGCG restored to originals.
    {
        Os o;
        FakeIo io;
        io.dropF32Write = true;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, false, 0), Status::Ok);
        CHECK_EQ(g.unhaltSdma(), Status::Faulted);
        CHECK_EQ(io.sdmaF32, ip::kGfxoffSdmaHaltBit);
        CHECK_EQ(io.sdmaCntl, 0x00002440u);
        CHECK_EQ(io.sdmaCgcg, 0x00000000u);
        CHECK_EQ(g.sdmaOk(), 0);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::SdmaHalted));
        g.destroy();
    }
    // Dropped CNTL bit 28 -> F32 is RE-HALTED, CGCG restored to original.
    {
        Os o;
        FakeIo io;
        io.dropCntlWrite = true;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, false, 0), Status::Ok);
        CHECK_EQ(g.unhaltSdma(), Status::Faulted);
        CHECK_EQ(io.sdmaF32 & ip::kGfxoffSdmaHaltBit, ip::kGfxoffSdmaHaltBit);
        CHECK_EQ(io.sdmaCgcg, 0x00000000u);
        CHECK_EQ(g.sdmaOk(), 0);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::SdmaCgcgNotReady));
        g.destroy();
    }
    // All-ones initial readback -> refused with zero writes.
    {
        Os o;
        FakeIo io;
        io.sdmaF32 = 0xFFFFFFFFu;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, false, 0), Status::Ok);
        CHECK_EQ(g.unhaltSdma(), Status::Faulted);
        CHECK_EQ(io.mmioWrites, 0u);
        CHECK_EQ(g.sdmaOk(), 0);
        g.destroy();
    }
}

void testSdmaUnhaltWakesParkedGfx() {
    Os o;
    FakeIo io;
    io.sdmaF32 = 0u;
    io.sdmaCntl = ip::kGfxoffSdmaCntlCgcg;
    io.sdmaCgcg = ip::kGfxoffSdmaCgcgIntEn;
    ip::Gfxoff g;
    CHECK_EQ(g.init(o.os, &io, true, 0), Status::Ok);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK(g.parked());

    // Calling unhaltSdma while parked must wake GFX first before sampling SDMA0.
    CHECK_EQ(g.unhaltSdma(), Status::Ok);
    CHECK(!g.parked());
    CHECK_EQ(io.smuDisallow, 1u);
    g.destroy();
}

void testRefcountNestingAndSaturation() {
    Os o;
    FakeIo io;
    io.sdmaF32 = 0u;
    io.sdmaCntl = ip::kGfxoffSdmaCntlCgcg;
    io.sdmaCgcg = ip::kGfxoffSdmaCgcgIntEn;
    ip::Gfxoff g;
    CHECK_EQ(g.init(o.os, &io, true, 100), Status::Ok);
    o.advanceMs(200);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK(g.parked());

    // 3 nested holds: DisallowGfxOff sent only once.
    CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Held);
    CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Held);
    CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Held);
    CHECK_EQ(g.refcount(), 3);
    CHECK_EQ(io.smuDisallow, 1u);
    CHECK(!g.parked());

    o.advanceMs(500);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::NotReady);
    g.allow();
    CHECK_EQ(g.refcount(), 2);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::NotReady);
    g.allow();
    CHECK_EQ(g.refcount(), 1);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::NotReady);
    g.allow();
    CHECK_EQ(g.refcount(), 0);
    // Extra allow saturates at 0.
    g.allow();
    CHECK_EQ(g.refcount(), 0);

    // Idle window restarts from last allow(): still NotReady before 100 ms.
    o.advanceMs(50);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::NotReady);
    o.advanceMs(60);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK(g.parked());
    g.destroy();
}

void testFaultTriggeredFailClosedDisable() {
    // Case A: fault while parked (Allowed).
    {
        Os o;
        FakeIo io;
        io.sdmaF32 = 0u;
        io.sdmaCntl = ip::kGfxoffSdmaCntlCgcg;
        io.sdmaCgcg = ip::kGfxoffSdmaCgcgIntEn;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, true, 0), Status::Ok);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK(g.parked());
        CHECK(!g.faultDisabled());

        CHECK_EQ(g.faultDisable(), Status::Ok);
        CHECK(!g.enabled());
        CHECK(!g.parked());
        CHECK(g.faultDisabled());
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Disabled));
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::FaultDisabled));
        CHECK_EQ(io.smuDisallow, 1u);

        // Subsequent ticks never re-arm.
        o.advanceMs(5000);
        const uint32_t allowBefore = io.smuAllow;
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK_EQ(io.smuAllow, allowBefore);
        CHECK(!g.parked());

        // Explicit re-enable clears faultDisabled latch and allows arming again.
        g.setEnabled(true);
        CHECK(!g.faultDisabled());
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK(g.parked());
        g.destroy();
    }
    // Case B: fault while Armed (not parked) -> no spurious DisallowGfxOff.
    {
        Os o;
        FakeIo io;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, true, 500), Status::Ok);
        CHECK_EQ(g.faultDisable(), Status::Ok);
        CHECK(!g.enabled());
        CHECK(g.faultDisabled());
        CHECK_EQ(io.smuDisallow, 0u);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::FaultDisabled));
        g.destroy();
    }
    // Case C: fault while Disabled (default-off) -> pure no-op, zero SMU/MMIO.
    {
        Os o;
        FakeIo io;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, false, 500), Status::Ok);
        CHECK_EQ(g.faultDisable(), Status::Ok);
        CHECK(!g.enabled());
        CHECK(!g.faultDisabled());
        CHECK_EQ(io.smuDisallow, 0u);
        CHECK_EQ(io.mmioReads, 0u);
        CHECK_EQ(io.mmioWrites, 0u);
        g.destroy();
    }
}

// Wave 9A W9-GFXOFF audit: runtime debug.phx_gfxoff 1 -> 0 -> 1 toggling under the golden CPPC_EPP=160
// baseline. The GFXOFF controller never reads CPPC_EPP (only the soak harness validates it); this test proves the
// state machine has no stale allowed_/refcount/state when the gate is toggled while parked and while a hold is
// active, and that a re-enable re-arms only after a fresh idle evaluation.
void testRuntimeToggleOnOffOnWithGoldenEpp160() {
    Os o;
    FakeIo io;
    io.sdmaF32 = 0u;
    io.sdmaCntl = ip::kGfxoffSdmaCntlCgcg;
    io.sdmaCgcg = ip::kGfxoffSdmaCgcgIntEn;
    ip::Gfxoff g;
    CHECK_EQ(g.init(o.os, &io, /*enabled*/ true, /*idleMs*/ 0), Status::Ok);

    // 1 -> parked.
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK(g.parked());
    CHECK(g.enabled());
    CHECK_EQ(g.entries(), 1u);
    CHECK_EQ(io.smuAllow, 1u);

    // 0 while parked: wake immediately, no stale allow/state, no re-arm while the gate stays off.
    const uint32_t disallowBefore = io.smuDisallow;
    g.setEnabled(false);
    CHECK(!g.enabled());
    CHECK(!g.parked());
    CHECK_EQ(io.smuDisallow, disallowBefore + 1u);
    CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Disabled));
    o.advanceMs(10000);
    const uint32_t allowBefore = io.smuAllow;
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK_EQ(io.smuAllow, allowBefore);
    CHECK(!g.parked());

    // 1 again: a fresh idle evaluation arms a new Allow; refcount is still zero.
    g.setEnabled(true);
    CHECK(g.enabled());
    CHECK_EQ(g.refcount(), 0);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK(g.parked());
    CHECK_EQ(g.entries(), 2u);
    CHECK_EQ(io.smuAllow, allowBefore + 1u);

    // A hold then a runtime 0: the hold is left intact, GFX is woken, and gate-off ticks never re-arm.
    CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Held);
    CHECK_EQ(g.refcount(), 1);
    g.setEnabled(false);
    CHECK(!g.enabled());
    CHECK(!g.parked());
    CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Disabled));
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK_EQ(io.smuAllow, allowBefore + 1u);
    g.allow();
    CHECK_EQ(g.refcount(), 0);

    // Re-enable after the hold is released; shutdown must still wake and leave Disabled.
    g.setEnabled(true);
    CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
    CHECK(g.parked());
    CHECK_EQ(g.entries(), 3u);
    g.shutdown();
    CHECK(!g.enabled());
    CHECK(!g.parked());
    CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Disabled));
    g.destroy();
}

void testBuildIdentityInvariant() {
    static_assert(phx::v2::kKextBuild == 36u, "kKextBuild MUST remain 36");
    CHECK_EQ(phx::v2::kKextBuild, 36u);
}

} // namespace

int main() {
    testBuildIdentityInvariant();
    testSdmaUnhaltHappyPathAndIdempotency();
    testSdmaUnhaltRollbackOnFailure();
    testSdmaUnhaltWakesParkedGfx();
    testRefcountNestingAndSaturation();
    testFaultTriggeredFailClosedDisable();
    testRuntimeToggleOnOffOnWithGoldenEpp160();
    std::printf("test_gfxoff_sdma0: OK (kKextBuild=36, unhalt+verify+rollback, parked wake, "
                "refcount nesting/saturation, fault fail-closed disable, runtime 1->0->1 toggle)\n");
    return 0;
}
