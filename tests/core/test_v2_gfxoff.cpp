// SPDX-License-Identifier: MIT
// test_v2_gfxoff.cpp — the opt-in idle GFXOFF controller (Item #67, Commit 2).
//
// The invariants this test owns, all offline (a fake SMU/MMIO backend, no GPU):
//   * debug.phx_gfxoff = 0 is a HARD no-op: no SMU message, no MMIO read, no RLC write, no refcount;
//   * a halted SDMA0 refuses GFXOFF with Status::Busy, sends no AllowGfxOff and arms no RLC register;
//   * the enable sequence (RLC_PG_CNTL, RLC_PG_DELAY_3 inside safe mode, then AllowGfxOff) is exactly once;
//   * the refcounted hold powers GFX back up (DisallowGfxOff) and blocks a new Allow until it is released,
//     and VCN activity / a fault-reset / in-flight queues do the same;
//   * 1 -> 0 sends DisallowGfxOff immediately and stops arming;
//   * a failed Allow/Disallow is counted, reported, and retried cleanly.
#include "os_sim_harness.h"
#include "phx_ip.h"
#include "ip/gfxoff.h"

#include <cstdio>
#include <utility>
#include <vector>

using namespace phx;

namespace {

struct FakeIo final : public ip::GfxoffIo {
    // Device state the controller reads.
    bool ready_ = true;
    bool sdmaHalted = false;
    uint32_t sdmaCntl = ip::kGfxoffSdmaCntlCgcg;       // Linux's SDMA0_CNTL bit 28
    uint32_t sdmaCgcg = ip::kGfxoffSdmaCgcgIntEn;      // SDMA0_RLC_CGCG_CTRL.CGCG_INT_ENABLE
    uint32_t sdmaStatus = 0x46dee557u;
    uint32_t sdmaRbCntl = 0x00841815u;
    bool parked = false;      // GFXOFF in force: GRBM_STATUS reads 0
    bool stuckDown = false;   // Disallow sent, but GFX never answers (a failed power-up)
    bool allOnesStatus = false;   // inaccessible GC decode: GRBM_STATUS reads 0xFFFFFFFF (not powered proof)
    // Failure injection.
    bool failAllow = false;
    bool failDisallow = false;
    bool safeModeStuck = false;      // RLC safe mode never clears bit 0
    bool dropPgDelay3Write = false;  // PG_DELAY_3 write is dropped (read-back mismatch)

    // Counters.
    uint32_t smuAllow = 0, smuDisallow = 0, smuOther = 0;
    uint32_t mmioReads = 0, mmioWrites = 0, delays = 0;
    uint32_t rlcPgCntl = 0, rlcPgDelay3 = 0;
    std::vector<std::pair<uint32_t, uint32_t>> writes;

    bool smu(uint32_t msg, uint32_t arg) override {
        (void)arg;
        if (msg == ip::kGfxoffMsgAllowGfxOff) {
            smuAllow++;
            if (failAllow) return false;
            parked = true;
            return true;
        }
        if (msg == ip::kGfxoffMsgDisallowGfxOff) {
            smuDisallow++;
            if (failDisallow) return false;
            parked = false;
            return true;
        }
        smuOther++;
        return true;
    }
    uint32_t rd(uint32_t reg) override {
        mmioReads++;
        if (reg == ip::kGfxoffRegGrbmStatus) {
            if (allOnesStatus) return 0xFFFFFFFFu;
            return (parked || stuckDown) ? 0u : 0xA800302Cu;
        }
        if (reg == ip::kGfxoffRegSdma0F32Cntl) return sdmaHalted ? ip::kGfxoffSdmaHaltBit : 0u;
        if (reg == ip::kGfxoffRegSdma0Cntl) return sdmaCntl;
        if (reg == ip::kGfxoffRegSdma0RlcCgcg) return sdmaCgcg;
        if (reg == ip::kGfxoffRegSdma0Status) return sdmaStatus;
        if (reg == ip::kGfxoffRegSdma0RbCntl) return sdmaRbCntl;
        if (reg == ip::kGfxoffRegRlcPgCntl) return rlcPgCntl;
        if (reg == ip::kGfxoffRegRlcPgDelay3) return rlcPgDelay3;
        if (reg == ip::kGfxoffRegRlcSafeMode) return safeModeStuck ? 1u : 0u;
        return 0;
    }
    void wr(uint32_t reg, uint32_t val) override {
        mmioWrites++;
        writes.push_back({reg, val});
        if (reg == ip::kGfxoffRegRlcPgCntl) rlcPgCntl = val;
        if (reg == ip::kGfxoffRegRlcPgDelay3 && !dropPgDelay3Write) rlcPgDelay3 = val;
    }
    void delayUs(uint32_t) override { delays++; }
    bool ready() override { return ready_; }

    uint32_t countWrite(uint32_t reg) const {
        uint32_t n = 0;
        for (auto &w : writes)
            if (w.first == reg) n++;
        return n;
    }
    uint32_t total() const { return smuAllow + smuDisallow + smuOther + mmioReads + mmioWrites + delays; }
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

} // namespace

int main() {
    // ---- 1. default-off invariance: zero SMU/MMIO traffic, no hold ---------------------------------------
    {
        Os o;
        FakeIo io;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, /*enabled*/ false, 500), Status::Ok);
        CHECK(!g.enabled());
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Disabled));
        CHECK(!g.parked());
        o.advanceMs(10000);
        CHECK_EQ(g.tick(o.now(), /*queuesIdle*/ true, /*vcn*/ false, /*reset*/ false), Status::Ok);
        CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::NotNeeded);
        g.allow();
        CHECK_EQ(g.refcount(), 0);
        CHECK_EQ(io.total(), 0u);   // nothing reached the hardware
        g.destroy();
    }

    // ---- 2. a halted SDMA0 refuses (EBUSY), arms nothing, and is counted --------------------------------
    {
        Os o;
        FakeIo io;
        io.sdmaHalted = true;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, /*enabled*/ true, 500), Status::Ok);
        o.advanceMs(600);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Busy);
        CHECK_EQ(io.smuAllow, 0u);
        CHECK_EQ(io.countWrite(ip::kGfxoffRegRlcPgCntl), 0u);
        CHECK_EQ(io.rlcPgCntl, 0u);
        CHECK_EQ(g.entries(), 0u);
        CHECK_EQ(g.errors(), 1u);
        CHECK_EQ(g.sdmaOk(), 0);
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Refused));
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::SdmaHalted));
        CHECK(!g.allowed());
        // A persistent halted condition is counted once, not once per PM tick.
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Busy);
        CHECK_EQ(g.errors(), 1u);
        const ip::Gfxoff::SdmaDiag sd = g.sdmaDiag();
        CHECK(sd.sampled);
        CHECK_EQ(sd.f32, ip::kGfxoffSdmaHaltBit);
        CHECK_EQ(sd.cntl, ip::kGfxoffSdmaCntlCgcg);
        CHECK_EQ(sd.cgcg, ip::kGfxoffSdmaCgcgIntEn);
        CHECK_EQ(sd.status, 0x46dee557u);
        CHECK_EQ(sd.rbCntl, 0x00841815u);

        // Unhalt: the very next idle evaluation arms and allows, exactly once.
        io.sdmaHalted = false;
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK_EQ(io.smuAllow, 1u);
        CHECK_EQ(io.countWrite(ip::kGfxoffRegRlcPgCntl), 1u);
        CHECK_EQ(io.rlcPgCntl, ip::kGfxoffRlcPgCntlGfxOn);
        CHECK_EQ(io.rlcPgDelay3, ip::kGfxoffRlcPgDelay3Gc1101);
        CHECK_EQ(io.countWrite(ip::kGfxoffRegRlcSafeMode), 2u);   // enter + exit
        CHECK_EQ(g.entries(), 1u);
        CHECK_EQ(g.sdmaOk(), 1);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::None));
        CHECK(g.lastEntryUs() >= 0);
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Allowed));
        CHECK(g.allowed());
        CHECK(g.parked());

        // ---- 3. the refcounted hold powers GFX up and blocks a new Allow ------------------------------
        CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Held);
        CHECK_EQ(io.smuDisallow, 1u);
        CHECK_EQ(g.refcount(), 1);
        CHECK(!g.allowed());
        CHECK(!g.parked());
        CHECK_EQ(g.wakes(), 1u);
        const uint32_t allowBefore = io.smuAllow;
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::NotReady);   // held
        CHECK_EQ(io.smuAllow, allowBefore);
        g.allow();
        CHECK_EQ(g.refcount(), 0);

        // VCN activity, a fault/reset and in-flight queues each restart the idle window and block Allow.
        const uint64_t t0 = o.now();
        CHECK_EQ(g.tick(t0, true, /*vcn*/ true, false), Status::NotReady);
        o.advanceMs(100);
        CHECK_EQ(g.tick(o.now(), true, false, /*reset*/ true), Status::NotReady);
        o.advanceMs(100);
        CHECK_EQ(g.tick(o.now(), /*busy*/ false, false, false), Status::NotReady);
        CHECK_EQ(io.smuAllow, allowBefore);
        o.advanceMs(499);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::NotReady);   // idle window not yet complete
        CHECK_EQ(io.smuAllow, allowBefore);
        o.advanceMs(2);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK_EQ(io.smuAllow, allowBefore + 1);
        CHECK_EQ(g.entries(), 2u);

        // ---- 4. 1 -> 0 sends DisallowGfxOff at once and never arms again ------------------------------
        const uint32_t writesBefore = io.mmioWrites;
        const uint32_t disallowBefore = io.smuDisallow;
        g.setEnabled(false);
        CHECK(!g.enabled());
        CHECK_EQ(io.smuDisallow, disallowBefore + 1);
        CHECK(!g.allowed());
        CHECK(!g.parked());
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Disabled));
        o.advanceMs(10000);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK_EQ(io.smuAllow, allowBefore + 1);                 // no new AllowGfxOff
        CHECK_EQ(io.mmioWrites, writesBefore);                  // and no RLC write
        CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::NotNeeded);    // gate off: no hold, no traffic
        g.destroy();
    }

    // ---- 5. SMU error rollback: a failed Allow is counted and retried -----------------------------------
    {
        Os o;
        FakeIo io;
        io.failAllow = true;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, true, 0), Status::Ok);   // idleMs 0: allowed on the first evaluation
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Busy);
        CHECK_EQ(io.smuAllow, 1u);
        CHECK_EQ(g.entries(), 0u);
        CHECK_EQ(g.errors(), 1u);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::SmuAllowFailed));
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Refused));
        CHECK(!g.allowed());
        io.failAllow = false;
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK_EQ(io.smuAllow, 2u);
        CHECK_EQ(g.entries(), 1u);
        CHECK(g.allowed());
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::None));
        // A failed power-up (Disallow) still takes the hold, reports Failed, and leaves allowed_ set so the
        // next hold retries instead of pretending GFX is up.
        io.failDisallow = true;
        CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Failed);
        CHECK_EQ(g.refcount(), 1);
        CHECK_EQ(g.errors(), 2u);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::SmuDisallowFailed));
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Refused));
        g.allow();
        CHECK_EQ(g.refcount(), 0);
        io.failDisallow = false;
        CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Held);
        CHECK_EQ(g.refcount(), 1);
        g.allow();
        CHECK_EQ(g.refcount(), 0);
        g.destroy();
    }

    // ---- 6. init/destroy hygiene: a controller with no OS/IO is inert ----------------------------------
    {
        ip::Gfxoff g;
        CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Failed);
        CHECK_EQ(g.tick(1, true, false, false), Status::NotReady);
        CHECK_EQ(g.refusalReason(), 0);
        CHECK_EQ(g.lastEntryUs(), 0);
        CHECK(!g.sdmaDiag().sampled);
        g.allow();
        g.setEnabled(true);
        g.shutdown();
        g.destroy();
    }

    // ---- 7. register facts: correct GRBM_STATUS and SDMA offsets -----------------------------------------
    {
        CHECK_EQ(ip::kGfxoffRegGrbmStatus, 0x2004u);          // 0x1260 + 0x0DA4, not the 0x0DE3 barrier
        CHECK_EQ(ip::kGfxoffRegSdma0F32Cntl, 0xF89Au);
        CHECK_EQ(ip::kGfxoffRegSdma0Cntl, 0x127Cu);
        CHECK_EQ(ip::kGfxoffRegSdma0RlcCgcg, 0x12BCu);
        CHECK_EQ(ip::kGfxoffRegSdma0Status, 0x1285u);
        CHECK_EQ(ip::kGfxoffRegSdma0RbCntl, 0x12E0u);
    }

    // ---- 8. SDMA unhalted but CGCG control bits missing refuses (no Allow, no RLC write) -----------------
    {
        Os o;
        FakeIo io;
        io.sdmaCntl = 0;                 // bit 28 missing
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, true, 0), Status::Ok);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Busy);
        CHECK_EQ(g.sdmaOk(), 1);          // F32 says unhalted...
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::SdmaCgcgNotReady));
        CHECK_EQ(g.errors(), 1u);
        CHECK_EQ(io.smuAllow, 0u);
        CHECK_EQ(io.countWrite(ip::kGfxoffRegRlcPgCntl), 0u);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Busy);
        CHECK_EQ(g.errors(), 1u);         // counted once for the persistent condition
        io.sdmaCntl = ip::kGfxoffSdmaCntlCgcg;
        io.sdmaCgcg = 0;                  // bit 1 missing
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Busy);
        CHECK_EQ(g.errors(), 1u);
        CHECK_EQ(io.smuAllow, 0u);
        io.sdmaCgcg = ip::kGfxoffSdmaCgcgIntEn;
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK_EQ(io.smuAllow, 1u);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::None));
        g.destroy();
    }

    // ---- 9. RLC arm verification fails closed: safe mode never enters, or write read-back mismatches --------
    {
        Os o;
        FakeIo io;
        io.safeModeStuck = true;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, true, 0), Status::Ok);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Busy);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::RlcArmUnverified));
        CHECK_EQ(io.smuAllow, 0u);
        CHECK_EQ(io.countWrite(ip::kGfxoffRegRlcPgCntl), 0u);
        CHECK_EQ(g.entries(), 0u);
        g.destroy();

        Os o2;
        FakeIo io2;
        io2.dropPgDelay3Write = true;
        ip::Gfxoff g2;
        CHECK_EQ(g2.init(o2.os, &io2, true, 0), Status::Ok);
        CHECK_EQ(g2.tick(o2.now(), true, false, false), Status::Busy);
        CHECK_EQ(g2.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::RlcArmUnverified));
        CHECK_EQ(io2.smuAllow, 0u);       // AllowGfxOff is never sent on a read-back mismatch
        CHECK_EQ(g2.entries(), 0u);
        io2.dropPgDelay3Write = false;
        CHECK_EQ(g2.tick(o2.now(), true, false, false), Status::Ok);
        CHECK_EQ(io2.smuAllow, 1u);
        CHECK_EQ(g2.entries(), 1u);
        g2.destroy();
    }

    // ---- 10. GRBM_STATUS all-ones is not "powered"; a failed wake stays Refused and is retried by tick ----
    {
        Os o;
        FakeIo io;
        ip::Gfxoff g;
        CHECK_EQ(g.init(o.os, &io, true, 0), Status::Ok);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK(g.allowed());
        io.allOnesStatus = true;
        CHECK_EQ(g.disallow(), ip::Gfxoff::Hold::Failed);
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::GfxWakeTimeout));
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Refused));
        g.allow();
        CHECK_EQ(g.refcount(), 0);
        // A tick must not mask the failed wake as Allowed: it retries Disallow and reports Busy while all-ones.
        const uint32_t allowBefore = io.smuAllow;
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Busy);
        CHECK_EQ(io.smuAllow, allowBefore);
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Refused));
        io.allOnesStatus = false;
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::NotReady);   // wake succeeded, idle window restarts
        CHECK_EQ(g.refusalReason(), static_cast<int32_t>(ip::Gfxoff::Refusal::None));
        CHECK_EQ(g.state(), static_cast<int32_t>(ip::Gfxoff::State::Armed));
        o.advanceMs(1);
        CHECK_EQ(g.tick(o.now(), true, false, false), Status::Ok);
        CHECK_EQ(g.entries(), 2u);
        CHECK(g.allowed());
        g.destroy();
    }

    printf("test_v2_gfxoff: OK (default-off zero traffic, SDMA halt/CGCG refusal, GRBM 0x2004, "
           "RLC arm verification, refcount interlock, 1->0 disable, SMU error rollback, wake retry)\n");
    return 0;
}