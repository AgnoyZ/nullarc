// SPDX-License-Identifier: MIT
// test_smu13_dpm.cpp — the Smu13 PM block's DpmClocks_t field width and the clock policy it feeds.
//
// The live 6CDF4F65 defect: smu13.cpp read DpmClocks_t as an array of uint16_t (MinGfxClk at +296, MaxGfxClk at
// +298). The firmware's DpmClocks_t is an array of uint32_t (tools/upstream34_layout/smu_pm.py:81-83, 437-444):
// MinGfxClk at +296, MaxGfxClk at +300. On little-endian x86_64 the uint16 read at +298 is the HIGH half of
// MinGfxClk -- 0 for every real clock -- so `lo < hi` (800 < 0) was false and dpmMin/dpmMax stayed 0, which is
// why clockPolicy() returned early on live 6CDF4F65 (phx_pm_dpm_min = phx_pm_dpm_max = 0).
//
// The fixture writes the exact bytes the PMFW writes: 800 = 0x00000320 at +296 (so +298..+299 are 0x00 0x00) and
// 2700 = 0x00000A8C at +300. A uint16 implementation cannot pass section 1: it would fail the range check.
//
// Section 2 drives the policy the range feeds: mode 1 (live AUTO) sends HardMinGfxClk(800) and SoftMaxGfxClk(2700);
// mode 2 (the governor) sends HardMinGfxClk(800) and a SoftMaxGfxClk at or below the PMFW ceiling (2700), then
// lowers only the SoftMax on a quiet tick (floor unchanged, one message).
#include "os_sim_harness.h"
#include "phx_ip.h"

#include <utility>
#include <vector>

using namespace phx;

namespace {

constexpr uint32_t kSmuTableOff = 0x1200000u;
constexpr uint32_t kMsgTransferTableSmu2Dram = 0x0Fu;
constexpr uint32_t kMsgSetSoftMaxGfxClk = 0x1Bu;
constexpr uint32_t kMsgSetHardMinGfxClk = 0x1Cu;

struct Fixture {
    phx_os_ctx *os = nullptr;
    std::vector<uint8_t> fb, db;
    sched::Aperture aper;
    ip::Device dev;
    std::vector<std::pair<uint32_t, uint32_t>> msgs;   // every SMU message (msg, arg), in order
    uint32_t dpmLo = 800, dpmHi = 2700;
    uint32_t activity = 8000;                          // GfxActivity, centi-%: 80 %
    int mode = 1;
    int tickMs = 250;
    uint16_t deviceId = 0x1900;

    // little-endian on every host: the bytes the PMFW's table holds, independent of the test machine's order
    static void putLe32(uint8_t *p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v & 0xFF);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    }

    static int smuMessage(void *cv, uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after) {
        Fixture *f = static_cast<Fixture *>(cv);
        f->msgs.push_back({msg, arg});
        if (after) *after = msg == 0x03u ? 8u : 0u;    // GetDriverIfVersion -> DriverIf 8
        if (msg == kMsgTransferTableSmu2Dram) {
            uint8_t *page = f->fb.data() + kSmuTableOff;
            if (arg == 4u) {                            // DpmClocks_t: uint32 MinGfxClk +296, MaxGfxClk +300
                putLe32(page + 296, f->dpmLo);
                putLe32(page + 300, f->dpmHi);
            } else if (arg == 7u) {                     // SmuMetrics_t, 160 bytes
                uint16_t *t = reinterpret_cast<uint16_t *>(page);
                for (uint32_t i = 0; i < 160 / 2; i++) t[i] = 0;
                t[0] = 1200;                            // GfxclkFrequency, MHz
                t[6] = static_cast<uint16_t>(f->activity);   // GfxActivity, centi-%
            }
        }
        *resp = 0x01u;                                  // Result_OK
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
        p.pm.periodMs = 0;                              // the shell owns the PM timer
        p.pm.tickMs = f->tickMs;
        p.pm.pciDeviceId = f->deviceId;
        return ip::bind780m(d, p);
    }

    void init() {
        struct phx_os_pci_info info{};
        info.vendor = 0x1002;
        info.device = deviceId;
        info.bar5_len = 256ull << 20;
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

    void destroy() {
        dev.destroy();
        phx_os_ctx_destroy(os);
        os = nullptr;
    }

    size_t countMsg(uint32_t msg, uint32_t arg) const {
        size_t n = 0;
        for (auto &m : msgs) if (m.first == msg && m.second == arg) n++;
        return n;
    }
    int lastArg(uint32_t msg) const {
        for (size_t i = msgs.size(); i > 0; i--) if (msgs[i - 1].first == msg) return static_cast<int>(msgs[i - 1].second);
        return -1;
    }
};

} // namespace

int main() {
    // ---- 1. DpmClocks_t is uint32 at +296 / +300: 800 and 2700, with +298..+299 zero -----------------------------
    {
        Fixture f;
        f.mode = 0;                                    // telemetry only: setup reads the range, no clock messages
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);          // step() calls setup() lazily
        const ip::PmState &pm = ip::smu13State();
        CHECK_EQ(pm.state, 1);
        CHECK_EQ(pm.dpmMin, 800);
        CHECK_EQ(pm.dpmMax, 2700);
        // the two bytes the old uint16 read mistook for MaxGfxClk: the high half of MinGfxClk = 800
        CHECK_EQ(static_cast<int>(f.fb[kSmuTableOff + 298]), 0);
        CHECK_EQ(static_cast<int>(f.fb[kSmuTableOff + 299]), 0);
        // mode 0 sends no clock messages at all
        CHECK_EQ(f.countMsg(kMsgSetHardMinGfxClk, 800), 0u);
        CHECK_EQ(f.countMsg(kMsgSetSoftMaxGfxClk, 2700), 0u);
        f.destroy();
    }

    // ---- 2. mode 1: the live AUTO range, HardMin = the PMFW floor, SoftMax = the PMFW ceiling -------------------
    {
        Fixture f;
        f.mode = 1;
        f.tickMs = 250;
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        const ip::PmState &pm = ip::smu13State();
        CHECK_EQ(pm.dpmMin, 800);
        CHECK_EQ(pm.dpmMax, 2700);
        CHECK_EQ(pm.modeApplied, 1);
        CHECK_EQ(pm.hardMin, 800);
        CHECK_EQ(pm.softMax, 2700);
        CHECK_EQ(f.countMsg(kMsgSetHardMinGfxClk, 800), 1u);
        CHECK_EQ(f.countMsg(kMsgSetSoftMaxGfxClk, 2700), 1u);
        f.destroy();
    }

    // ---- 3. mode 2: the governor on SoftMax, never above the PMFW's 2700 and never below its 800 ---------------
    {
        Fixture f;
        f.mode = 2;
        f.activity = 8000;                              // 80 % >= phx_pm_up 70: straight to the ceiling
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        const ip::PmState &pm = ip::smu13State();
        CHECK_EQ(pm.dpmMin, 800);
        CHECK_EQ(pm.dpmMax, 2700);
        CHECK_EQ(pm.modeApplied, 2);
        CHECK_EQ(pm.hardMin, 800);
        CHECK_EQ(pm.softMax, 2700);
        CHECK_EQ(f.countMsg(kMsgSetHardMinGfxClk, 800), 1u);
        CHECK_EQ(f.countMsg(kMsgSetSoftMaxGfxClk, 2700), 1u);

        // a quiet tick (20 %): cap = 2700 * 20 / 50 = 1080 -> rounded 1100, floored at 2700 - 300 = 2400. The floor
        // is unchanged, so only one message goes out -- SetSoftMaxGfxClk(2400).
        f.activity = 2000;
        const size_t before = f.msgs.size();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().hardMin, 800);
        CHECK_EQ(ip::smu13State().softMax, 2400);
        CHECK(f.lastArg(kMsgSetSoftMaxGfxClk) == 2400);
        CHECK(f.lastArg(kMsgSetSoftMaxGfxClk) <= 2700);
        size_t after = 0;
        for (size_t i = before; i < f.msgs.size(); i++) if (f.msgs[i].first == kMsgSetHardMinGfxClk) after++;
        CHECK_EQ(after, 0u);                            // the floor did not move: no HardMin message
        f.destroy();
    }

    // ---- 4. a foreign device id is refused before any mailbox traffic, as the live pmSetup does -----------------
    {
        Fixture f;
        f.deviceId = 0x164e;                            // Raphael: SMU 13.0.5, not 13.0.4
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);          // the first tick runs setup(), which refuses the device
        CHECK_EQ(ip::smu13State().state, -1);
        CHECK_EQ(f.msgs.size(), 0u);                    // refused before any mailbox traffic
        CHECK_EQ(ip::smu13Tick(), Status::NotReady);    // dead: no further attempts
        f.destroy();
    }

    printf("test_smu13_dpm: OK\n");
    return 0;
}
