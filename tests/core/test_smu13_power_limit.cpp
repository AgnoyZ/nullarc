// SPDX-License-Identifier: MIT
// test_smu13_power_limit.cpp — the opt-in STAPM == sPPT == fPPT leveling's WIRE behaviour, compiled with
// PHX_POWER_LIMIT_OPCODES_VERIFIED=1 so the transmit path exists.
//
// This is the second half of the leveling gate. test_smu13_dpm compiles the production source (gate closed) and
// proves a valid request sends nothing and answers Unsupported. This file forces the gate open and proves what
// WOULD go on the wire, so the sequence order, the argument unit and the fail-closed abort are verified even
// though the shipped kext never transmits: an opcode cannot be "verified" by shipping it.
//
// What it pins:
//   1. 45000 mW -> exactly three messages, in order: STAPM, fPPT, sPPT, each carrying 45000.
//   2. The first non-OK response aborts the sequence: no later message is sent, one error is counted, the applied
//      value is 0 and the hold is disarmed.
//   3. A timeout (no response) is the same fail-closed path.
//   4. The hold re-applies on a ~2 s cadence of ticks and stops for good after a refusal.
//   5. 0 still disables without sending, with the gate open.
#include "os_sim_harness.h"
#include "phx_ip.h"

#include <cstring>
#include <utility>
#include <vector>

using namespace phx;

namespace {

constexpr uint32_t kSmuTableOff = 0x1200000u;
constexpr uint32_t kMsgGetDriverIfVersion = 0x03u;
constexpr uint32_t kMsgTransferTableSmu2Dram = 0x0Fu;
constexpr uint32_t kMsgSetStapmLimit = 0x14u;
constexpr uint32_t kMsgSetFastLimit  = 0x15u;
constexpr uint32_t kMsgSetSlowLimit  = 0x16u;

struct Fixture {
    phx_os_ctx *os = nullptr;
    std::vector<uint8_t> fb, db;
    sched::Aperture aper;
    ip::Device dev;
    std::vector<std::pair<uint32_t, uint32_t>> msgs;
    uint32_t dpmLo = 800, dpmHi = 2700;
    int mode = 0;
    // Which message refuses, and how: 0 = none, otherwise the msg id that answers non-OK / never answers.
    uint32_t failMsg = 0;
    uint32_t failResp = 0xFFu;    // PPSMC_Result_Failed
    bool     failTimeout = false; // no response at all (smuMessage returns 1)

    static void putLe32(uint8_t *p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v & 0xFF); p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFF); p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    }

    static int smuMessage(void *cv, uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after) {
        Fixture *f = static_cast<Fixture *>(cv);
        f->msgs.push_back({msg, arg});
        if (after) *after = msg == kMsgGetDriverIfVersion ? 8u : 0u;
        if (msg == kMsgTransferTableSmu2Dram) {
            uint8_t *page = f->fb.data() + kSmuTableOff;
            if (arg == 4u) { putLe32(page + 296, f->dpmLo); putLe32(page + 300, f->dpmHi); }
            // The metrics table stays zeroed: this test is about the write path, not telemetry.
        }
        if (f->failMsg && msg == f->failMsg) {
            if (f->failTimeout) { if (resp) *resp = 0; return 1; }
            if (resp) *resp = f->failResp;
            return 0;
        }
        if (resp) *resp = 0x01u;   // Result_OK
        return 0;
    }

    static Status bind(ip::Device *d, void *cv) {
        Fixture *f = static_cast<Fixture *>(cv);
        ip::BindParams p{};
        p.os = f->os;
        p.rlcLock = d->rlcLock;
        p.aperture = &f->aper;
        p.mcBase = 0x8000000000ull;
        p.pm.mode = f->mode;
        p.pm.periodMs = 0;
        p.pm.tickMs = 250;             // the hold's ~2 s cadence is 8 ticks
        p.pm.pciDeviceId = 0x1900;
        return ip::bind780m(d, p);
    }

    void init() {
        struct phx_os_pci_info info{};
        info.vendor = 0x1002; info.device = 0x1900; info.bar5_len = 256ull << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1;
        cfg.log_to_stderr = 0;
        cfg.mmio_dwords = 1u << 20;
        phx_os_sim_configure(os, &cfg);
        fb.assign(64u << 20, 0);
        db.assign(4096, 0);
        aper = sched::Aperture{fb.data(), fb.size(), db.data(), db.size()};
        CHECK_EQ(dev.init(os, this, smuMessage, bind, this), Status::Ok);
        CHECK_EQ(dev.earlyInitAll(), Status::Ok);
    }
    void destroy() { dev.destroy(); phx_os_ctx_destroy(os); os = nullptr; }

    size_t countMsg(uint32_t msg) const {
        size_t n = 0;
        for (auto &m : msgs) if (m.first == msg) n++;
        return n;
    }
    // Every leveling message, in order, as (msg, arg).
    std::vector<std::pair<uint32_t, uint32_t>> levelingMsgs() const {
        std::vector<std::pair<uint32_t, uint32_t>> out;
        for (auto &m : msgs)
            if (m.first == kMsgSetStapmLimit || m.first == kMsgSetFastLimit || m.first == kMsgSetSlowLimit)
                out.push_back(m);
        return out;
    }
};

} // namespace

int main() {
    // ---- 1. 45000 mW with the gate open: exactly STAPM, fPPT, sPPT, in that order, each 45000 ---------------
    {
        Fixture f;
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(45000), Status::Ok);
        const auto seq = f.levelingMsgs();
        CHECK_EQ(seq.size(), 3u);
        CHECK_EQ(seq[0].first, kMsgSetStapmLimit);
        CHECK_EQ(seq[1].first, kMsgSetFastLimit);
        CHECK_EQ(seq[2].first, kMsgSetSlowLimit);
        // The argument is the mW value verbatim: no scaling on the way to the mailbox.
        CHECK_EQ(seq[0].second, 45000u);
        CHECK_EQ(seq[1].second, 45000u);
        CHECK_EQ(seq[2].second, 45000u);
        CHECK_EQ(ip::smu13State().powerLimitAppliedMw, 45000);
        CHECK_EQ(ip::smu13State().powerLimitErrors, 0u);
        CHECK_EQ(ip::smu13State().powerLimitWrites, 3u);
        f.destroy();
    }

    // ---- 2. a refusal at the FIRST message aborts: nothing later is sent, one error, applied back to 0 --------
    {
        Fixture f;
        f.failMsg = kMsgSetStapmLimit;
        f.failResp = 0xFEu;            // PPSMC_Result_UnknownCmd
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(45000), Status::Faulted);
        const auto seq = f.levelingMsgs();
        CHECK_EQ(seq.size(), 1u);      // stopped after STAPM
        CHECK_EQ(seq[0].first, kMsgSetStapmLimit);
        CHECK_EQ(f.countMsg(kMsgSetFastLimit), 0u);
        CHECK_EQ(f.countMsg(kMsgSetSlowLimit), 0u);
        CHECK_EQ(ip::smu13State().powerLimitErrors, 1u);
        CHECK_EQ(ip::smu13State().powerLimitAppliedMw, 0);
        CHECK_EQ(ip::smu13State().powerLimitHoldArmed, 0);
        f.destroy();
    }

    // ---- 3. a refusal at the SECOND message: STAPM went out, fPPT refused, sPPT never sent --------------------
    {
        Fixture f;
        f.failMsg = kMsgSetFastLimit;
        f.failResp = 0xFDu;            // PPSMC_Result_CmdRejectedPrereq
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(50000), Status::Faulted);
        const auto seq = f.levelingMsgs();
        CHECK_EQ(seq.size(), 2u);
        CHECK_EQ(seq[0].first, kMsgSetStapmLimit);
        CHECK_EQ(seq[1].first, kMsgSetFastLimit);
        CHECK_EQ(f.countMsg(kMsgSetSlowLimit), 0u);
        CHECK_EQ(ip::smu13State().powerLimitErrors, 1u);
        f.destroy();
    }

    // ---- 4. a TIMEOUT is the same fail-closed path ------------------------------------------------------------
    {
        Fixture f;
        f.failMsg = kMsgSetSlowLimit;
        f.failTimeout = true;
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(40000), Status::Faulted);
        CHECK_EQ(f.countMsg(kMsgSetStapmLimit), 1u);
        CHECK_EQ(f.countMsg(kMsgSetFastLimit), 1u);
        CHECK_EQ(f.countMsg(kMsgSetSlowLimit), 1u);   // it was attempted, and it timed out
        CHECK_EQ(ip::smu13State().powerLimitErrors, 1u);
        CHECK_EQ(ip::smu13State().powerLimitAppliedMw, 0);
        f.destroy();
    }

    // ---- 5. the hold re-applies on a ~2 s cadence and stops for good after a refusal -------------------------
    // tickMs is 250, so the ~2 s cadence is 8 ticks. mode 0 sends no clock messages, so every leveling message
    // counted here belongs to this feature.
    {
        Fixture f;
        f.init();
        ip::smu13Config().powerLimitHold = 1;
        CHECK_EQ(ip::smu13SetPowerLimit(45000), Status::Ok);
        CHECK_EQ(f.levelingMsgs().size(), 3u);
        CHECK_EQ(ip::smu13State().powerLimitHoldArmed, 1);

        // Seven ticks: still inside the ~2 s window, nothing re-sent.
        for (int i = 0; i < 7; i++) CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(f.levelingMsgs().size(), 3u);

        // The eighth crosses it: re-applied once.
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(f.levelingMsgs().size(), 6u);
        CHECK_EQ(ip::smu13State().powerLimitAppliedMw, 45000);

        // Now make the firmware refuse and cross the window again: the sequence aborts, the hold disarms.
        f.failMsg = kMsgSetFastLimit;
        for (int i = 0; i < 8; i++) CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().powerLimitErrors, 1u);
        CHECK_EQ(ip::smu13State().powerLimitHoldArmed, 0);
        CHECK_EQ(ip::smu13State().powerLimitAppliedMw, 0);
        const size_t after = f.levelingMsgs().size();
        // Disarmed means disarmed: many more ticks send nothing, so a broken firmware is never retried in a loop.
        for (int i = 0; i < 40; i++) CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(f.levelingMsgs().size(), after);
        CHECK_EQ(ip::smu13State().powerLimitErrors, 1u);   // and the error count did not climb
        f.destroy();
    }

    // ---- 6. hold == 0 is ONE-SHOT: ticks never re-send -------------------------------------------------------
    {
        Fixture f;
        f.init();
        ip::smu13Config().powerLimitHold = 0;
        CHECK_EQ(ip::smu13SetPowerLimit(45000), Status::Ok);
        CHECK_EQ(ip::smu13State().powerLimitHoldArmed, 0);
        for (int i = 0; i < 40; i++) CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(f.levelingMsgs().size(), 3u);   // only the initial sequence
        f.destroy();
    }

    // ---- 7. writing 0 with the gate OPEN still disables without sending --------------------------------------
    {
        Fixture f;
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(45000), Status::Ok);
        CHECK_EQ(f.levelingMsgs().size(), 3u);
        CHECK_EQ(ip::smu13SetPowerLimit(0), Status::Ok);
        CHECK_EQ(f.levelingMsgs().size(), 3u);   // no restore message, nothing new
        CHECK_EQ(ip::smu13State().powerLimitHoldArmed, 0);
        // ... and the ticks that follow send nothing either.
        for (int i = 0; i < 20; i++) CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(f.levelingMsgs().size(), 3u);
        f.destroy();
    }

    // ---- 8. bounds are enforced identically with the gate open (no message for a bad value) ------------------
    {
        Fixture f;
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(14999), Status::BadArgument);
        CHECK_EQ(ip::smu13SetPowerLimit(65001), Status::BadArgument);
        CHECK_EQ(ip::smu13SetPowerLimit(-45000), Status::BadArgument);
        CHECK_EQ(f.levelingMsgs().size(), 0u);
        CHECK_EQ(ip::smu13State().powerLimitWrites, 0u);
        f.destroy();
    }

    printf("test_smu13_power_limit: OK\n");
    return 0;
}
