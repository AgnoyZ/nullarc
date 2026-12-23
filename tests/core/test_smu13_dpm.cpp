// SPDX-License-Identifier: MIT
// test_smu13_dpm.cpp — the Smu13 PM block's DpmClocks_t field width, the clock policy it feeds, and the
// strict-aliasing regression that the live 6CDF4F65 telemetry proved.
//
// Section 1 is the live 6CDF4F65 DpmClocks_t defect: smu13.cpp read the table as an array of uint16_t (MinGfxClk at
// +296, MaxGfxClk at +298). The firmware's DpmClocks_t is an array of uint32_t (tools/upstream34_layout/smu_pm.py:
// 81-83, 437-444): MinGfxClk at +296, MaxGfxClk at +300. On little-endian x86_64 the uint16 read at +298 is the
// HIGH half of MinGfxClk -- 0 for every real clock -- so `lo < hi` (800 < 0) was false and dpmMin/dpmMax stayed 0,
// which is why clockPolicy() returned early on live 6CDF4F65 (phx_pm_dpm_min = phx_pm_dpm_max = 0).
//
// Section 2 drives the policy the range feeds: mode 1 (live AUTO) sends HardMinGfxClk(800) and SoftMaxGfxClk(2700);
// mode 2 (the governor) sends HardMinGfxClk(800) and a SoftMaxGfxClk at or below the PMFW ceiling (2700), then
// lowers only the SoftMax on a quiet tick (floor unchanged, one message).
//
// Section 5 is the second live 6CDF4F65 defect: transfer() copied SmuMetrics_t through `uint32_t *dst`. Under
// Clang -O2/-Os strict aliasing a uint32_t store cannot alias a uint16_t member, so the compiler deleted every
// uint16_t load in step() and wrote the zero from `Metrics m{}` (otool -tV: xorl %eax, %eax; movq %rax,
// 0x64(%rbx)...), while ApuPower (a uint32_t) survived. The fixture fills EVERY SmuMetrics_t field with a distinct
// non-zero value and section 5 asserts every published PmState field exactly; the Makefile compiles THIS test at
// -O2 with -fstrict-aliasing on purpose. A type-punning transfer() fails it; the memcpy one passes.
#include "os_sim_harness.h"
#include "phx_ip.h"

#include <cstddef>
#include <cstring>
#include <utility>
#include <vector>

using namespace phx;

namespace {

constexpr uint32_t kSmuTableOff = 0x1200000u;
constexpr uint32_t kMsgTransferTableSmu2Dram = 0x0Fu;
constexpr uint32_t kMsgSetSoftMaxGfxClk = 0x1Bu;
constexpr uint32_t kMsgSetHardMinGfxClk = 0x1Cu;
// The leveling opcodes, mirrored from ip/smu13.cpp. The fixture never expects them to be sent while the core's
// kPowerLimitOpcodesVerified is false; section 13 asserts exactly that.
constexpr uint32_t kMsgSetStapmLimit = 0x14u;
constexpr uint32_t kMsgSetFastLimit  = 0x15u;
constexpr uint32_t kMsgSetSlowLimit  = 0x16u;

// SmuMetrics_t of smu13_driver_if_v13_0_4.h (DriverIf 8), byte for byte. A mirror, so the fixture can write each
// field at its real offset; the static_asserts are the ABI (the same ones smu13.cpp pins).
struct Metrics {
    uint16_t GfxclkFrequency, SocclkFrequency, VclkFrequency, DclkFrequency, MemclkFrequency, spare;
    uint16_t GfxActivity, UvdActivity;
    uint16_t Voltage[2], Current[2], Power[2];
    uint16_t CoreFrequency[8], CorePower[8], CoreTemperature[8];
    uint16_t L3Frequency, L3Temperature;
    uint16_t GfxTemperature, SocTemperature, ThrottlerStatus;
    uint16_t CurrentSocketPower, StapmOpnLimit, StapmCurrentLimit;
    uint32_t ApuPower, dGpuPower;
    uint16_t VddTdcValue, SocTdcValue, VddEdcValue, SocEdcValue;
    uint16_t InfrastructureCpuMaxFreq, InfrastructureGfxMaxFreq;
    uint16_t SkinTemp, DeviceState, CurTemp, FilterAlphaValue;
    uint16_t AverageGfxclkFrequency, AverageFclkFrequency, AverageGfxActivity, AverageSocclkFrequency;
    uint16_t AverageVclkFrequency, AverageVcnActivity, AverageDRAMReads, AverageDRAMWrites;
    uint16_t AverageSocketPower, AverageCorePower;
    uint16_t AverageCoreC0Residency[8];
    uint32_t MetricsCounter;
};
static_assert(sizeof(Metrics) == 160, "SmuMetrics_t is 160 bytes");
static_assert(offsetof(Metrics, ApuPower) == 92, "ApuPower at 92");
static_assert(offsetof(Metrics, AverageGfxclkFrequency) == 120, "averages at 120");
static_assert(offsetof(Metrics, AverageCoreC0Residency) == 140, "C0 at 140");
static_assert(offsetof(Metrics, MetricsCounter) == 156, "MetricsCounter at 156");
// Item 267: the read-only STT / power telemetry offsets, pinned independently of smu13.cpp.
static_assert(offsetof(Metrics, VddTdcValue) == 100, "VddTdcValue at 100");
static_assert(offsetof(Metrics, SocTdcValue) == 102, "SocTdcValue at 102");
static_assert(offsetof(Metrics, VddEdcValue) == 104, "VddEdcValue at 104");
static_assert(offsetof(Metrics, SocEdcValue) == 106, "SocEdcValue at 106");
static_assert(offsetof(Metrics, SkinTemp) == 112, "SkinTemp at 112");
static_assert(offsetof(Metrics, DeviceState) == 114, "DeviceState at 114");
static_assert(offsetof(Metrics, CurTemp) == 116, "CurTemp at 116");
static_assert(offsetof(Metrics, FilterAlphaValue) == 118, "FilterAlphaValue at 118");
static_assert(offsetof(Metrics, AverageSocketPower) == 136, "AverageSocketPower at 136");

// Every value the fixture puts in the table, named once: a field the compiler folds to 0 (or reads at the wrong
// offset) cannot equal these. All non-zero.
constexpr uint16_t kGfxclk = 1234, kSocclk = 567, kMemclk = 937;
constexpr uint16_t kGfxTemp = 4262, kSocTemp = 3911;      // centi-C: 42.62 / 39.11
constexpr uint16_t kThrottler = 7;
constexpr uint16_t kSocketMw = 25587, kSocketMwAvg = 24001, kCoreMwAvg = 8765;
constexpr uint16_t kVddMw = 18989, kSocMw = 4321;
constexpr uint32_t kApuMw = 26244;
constexpr uint16_t kAvgGfxclk = 1188, kAvgFclk = 1777, kAvgGfxActivity = 3800;
constexpr uint16_t kC0[8] = {10, 20, 30, 40, 50, 60, 70, 80};   // mean 45

struct Fixture {
    phx_os_ctx *os = nullptr;
    std::vector<uint8_t> fb, db;
    sched::Aperture aper;
    ip::Device dev;
    std::vector<std::pair<uint32_t, uint32_t>> msgs;   // every SMU message (msg, arg), in order
    uint32_t dpmLo = 800, dpmHi = 2700;
    uint32_t activity = 4321;                          // GfxActivity, centi-%: 43 %
    int mode = 1;
    int gfxMin = 0;
    int gfxMax = 0;
    int cg = 0;
    int tickMs = 250;
    uint16_t deviceId = 0x1900;

    // little-endian on every host: the bytes the PMFW's table holds, independent of the test machine's order
    static void putLe32(uint8_t *p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v & 0xFF);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    }
    static void putLe16(uint8_t *p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v & 0xFF);
        p[1] = static_cast<uint8_t>(v >> 8);
    }
    static void put16(uint8_t *page, size_t off, uint16_t v) { putLe16(page + off, v); }
    static void put32(uint8_t *page, size_t off, uint32_t v) { putLe32(page + off, v); }

    // EVERY field of SmuMetrics_t, at its own offset, with a distinct non-zero value. The instantaneous GfxActivity
    // is the fixture's `activity` so the governor sections can drive it.
    void fillMetrics(uint8_t *page) const {
        std::memset(page, 0, sizeof(Metrics));
        put16(page, offsetof(Metrics, GfxclkFrequency), kGfxclk);
        put16(page, offsetof(Metrics, SocclkFrequency), kSocclk);
        put16(page, offsetof(Metrics, VclkFrequency), 611);
        put16(page, offsetof(Metrics, DclkFrequency), 722);
        put16(page, offsetof(Metrics, MemclkFrequency), kMemclk);
        put16(page, offsetof(Metrics, spare), 11);
        put16(page, offsetof(Metrics, GfxActivity), static_cast<uint16_t>(activity));
        put16(page, offsetof(Metrics, UvdActivity), 13);
        for (uint32_t i = 0; i < 2; i++) {
            put16(page, offsetof(Metrics, Voltage) + i * 2, static_cast<uint16_t>(901 + i));
            put16(page, offsetof(Metrics, Current) + i * 2, static_cast<uint16_t>(1001 + i));
        }
        put16(page, offsetof(Metrics, Power) + 0, kVddMw);
        put16(page, offsetof(Metrics, Power) + 2, kSocMw);
        for (uint32_t i = 0; i < 8; i++) {
            put16(page, offsetof(Metrics, CoreFrequency) + i * 2, static_cast<uint16_t>(2001 + i));
            put16(page, offsetof(Metrics, CorePower) + i * 2, static_cast<uint16_t>(2101 + i));
            put16(page, offsetof(Metrics, CoreTemperature) + i * 2, static_cast<uint16_t>(2201 + i));
        }
        put16(page, offsetof(Metrics, L3Frequency), 2300);
        put16(page, offsetof(Metrics, L3Temperature), 2301);
        put16(page, offsetof(Metrics, GfxTemperature), kGfxTemp);
        put16(page, offsetof(Metrics, SocTemperature), kSocTemp);
        put16(page, offsetof(Metrics, ThrottlerStatus), kThrottler);
        put16(page, offsetof(Metrics, CurrentSocketPower), kSocketMw);
        put16(page, offsetof(Metrics, StapmOpnLimit), 24002);
        put16(page, offsetof(Metrics, StapmCurrentLimit), 24003);
        put32(page, offsetof(Metrics, ApuPower), kApuMw);
        put32(page, offsetof(Metrics, dGpuPower), 26001);
        put16(page, offsetof(Metrics, VddTdcValue), 25001);
        put16(page, offsetof(Metrics, SocTdcValue), 25002);
        put16(page, offsetof(Metrics, VddEdcValue), 25003);
        put16(page, offsetof(Metrics, SocEdcValue), 25004);
        put16(page, offsetof(Metrics, InfrastructureCpuMaxFreq), 3800);
        put16(page, offsetof(Metrics, InfrastructureGfxMaxFreq), 2700);
        put16(page, offsetof(Metrics, SkinTemp), 25005);
        put16(page, offsetof(Metrics, DeviceState), 3);
        put16(page, offsetof(Metrics, CurTemp), 25006);
        put16(page, offsetof(Metrics, FilterAlphaValue), 25007);
        put16(page, offsetof(Metrics, AverageGfxclkFrequency), kAvgGfxclk);
        put16(page, offsetof(Metrics, AverageFclkFrequency), kAvgFclk);
        put16(page, offsetof(Metrics, AverageGfxActivity), kAvgGfxActivity);
        put16(page, offsetof(Metrics, AverageSocclkFrequency), 555);
        put16(page, offsetof(Metrics, AverageVclkFrequency), 622);
        put16(page, offsetof(Metrics, AverageVcnActivity), 33);
        put16(page, offsetof(Metrics, AverageDRAMReads), 44);
        put16(page, offsetof(Metrics, AverageDRAMWrites), 55);
        put16(page, offsetof(Metrics, AverageSocketPower), kSocketMwAvg);
        put16(page, offsetof(Metrics, AverageCorePower), kCoreMwAvg);
        for (uint32_t i = 0; i < 8; i++)
            put16(page, offsetof(Metrics, AverageCoreC0Residency) + i * 2, kC0[i]);
        put32(page, offsetof(Metrics, MetricsCounter), 424242);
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
                f->fillMetrics(page);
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
        p.pm.gfxMin = f->gfxMin;
        p.pm.gfxMax = f->gfxMax;
        p.pm.cg = f->cg;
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

    // ---- 2. the live 6CDF4F65 strict-aliasing regression: every SmuMetrics_t field survives the copy into uint16_t members --------
    // The table holds a distinct non-zero value in EVERY field (above). If transfer() type-puns through uint32_t*,
    // Clang -O2/TBAA deletes the uint16_t loads and step() publishes 0 (the live 6CDF4F65 signature); the memcpy
    // copy must publish every exact value.
    {
        Fixture f;
        f.mode = 0;                                     // no clock traffic: telemetry only
        f.activity = 4321;                              // GfxActivity = 43.21 %
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);          // setup() + one Metrics transfer
        const ip::PmState &pm = ip::smu13State();
        CHECK_EQ(pm.state, 1);
        CHECK_EQ(pm.ticks, 1u);
        CHECK_EQ(pm.updates, 1u);
        CHECK_EQ(pm.gfxclk, static_cast<int>(kGfxclk));
        CHECK_EQ(pm.gfxclkAvg, static_cast<int>(kAvgGfxclk));
        CHECK_EQ(pm.busy, static_cast<int>(f.activity / 100));
        CHECK_EQ(pm.busyAvg, static_cast<int>(kAvgGfxActivity / 100));
        CHECK_EQ(pm.fclkAvg, static_cast<int>(kAvgFclk));
        CHECK_EQ(pm.socclk, static_cast<int>(kSocclk));
        CHECK_EQ(pm.memclk, static_cast<int>(kMemclk));
        CHECK_EQ(pm.socketMw, static_cast<int>(kSocketMw));
        CHECK_EQ(pm.socketMwAvg, static_cast<int>(kSocketMwAvg));
        CHECK_EQ(pm.coreMwAvg, static_cast<int>(kCoreMwAvg));
        CHECK_EQ(pm.apuMw, static_cast<int>(kApuMw));
        CHECK_EQ(pm.vddMw, static_cast<int>(kVddMw));
        CHECK_EQ(pm.socMw, static_cast<int>(kSocMw));
        CHECK_EQ(pm.gfxTemp, static_cast<int>(kGfxTemp));
        CHECK_EQ(pm.socTemp, static_cast<int>(kSocTemp));
        CHECK_EQ(pm.throttler, kThrottler);
        CHECK_EQ(pm.c0, 45);                            // (10+20+30+40+50+60+70+80) / 8
        // Item 267: the read-only STT / power telemetry fields from the same Metrics transfer.
        CHECK_EQ(pm.skinTemp, 25005);
        CHECK_EQ(pm.curTemp, 25006);
        CHECK_EQ(pm.deviceState, 3);
        CHECK_EQ(pm.filterAlpha, 25007);
        CHECK_EQ(pm.avgSocketMw, static_cast<int>(kSocketMwAvg));
        CHECK_EQ(pm.avgSocketMw, pm.socketMwAvg);        // alias of AverageSocketPower (+136)
        CHECK_EQ(pm.vddTdc, 25001);
        CHECK_EQ(pm.socTdc, 25002);
        CHECK_EQ(pm.vddEdc, 25003);
        CHECK_EQ(pm.socEdc, 25004);
        f.destroy();
    }

    // ---- 3. the same table on a later tick: the values are read per tick, not folded once -----------------------------------------
    {
        Fixture f;
        f.mode = 0;
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        const int g1 = ip::smu13State().gfxclk;
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().gfxclk, g1);         // same table: same reading, and still non-zero
        CHECK(ip::smu13State().gfxclk != 0);
        CHECK_EQ(ip::smu13State().updates, 2u);
        f.destroy();
    }

    // ---- 4. mode 1: the live AUTO range, HardMin = the PMFW floor, SoftMax = the PMFW ceiling -------------------------------------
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

    // ---- 5. mode 2: the governor on SoftMax, never above the PMFW's 2700 and never below its 800 ----------------------------------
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

    // ---- 6. a foreign device id is refused before any mailbox traffic, as the live pmSetup does -----------------------------------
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

    // ---- 7. GFXOFF-parked ticks keep cgPolicy off raw GC registers (no 16-tick override poll), and wake restores it ----
    {
        Fixture f;
        f.mode = 0;                                     // telemetry only: isolate the CG register access
        f.cg = 1;                                       // clock gating on (live phx_pm_cg = 1)
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);          // setup + first cgPolicy applies the overrides
        CHECK_EQ(ip::smu13State().cgState, 1);
        CHECK_EQ(ip::smu13State().cgApplies, 1u);
        const uint32_t readsBefore = phx_os_sim_mmio_read_count(f.os, 0xEC48u);
        CHECK(readsBefore >= 1u);
        // 40 parked ticks cover more than two 16-tick poll windows: not one GC read may occur, yet telemetry runs.
        ip::smu13SetGfxParked(true);
        const uint32_t updatesBefore = ip::smu13State().updates;
        for (int i = 0; i < 40; i++) CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(phx_os_sim_mmio_read_count(f.os, 0xEC48u), readsBefore);
        CHECK_EQ(ip::smu13State().updates, updatesBefore + 40u);
        // Wake: the parked flag clears and the next 16-tick poll re-reads the override register.
        ip::smu13SetGfxParked(false);
        for (int i = 0; i < 20; i++) CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK(phx_os_sim_mmio_read_count(f.os, 0xEC48u) > readsBefore);
        f.destroy();
    }

    // ---- 8. opt-in gfxMin: mode 1 raises HardMin, and gfxMin = 0 restores the PMFW floor byte-identically ------------
    {
        Fixture f;
        f.mode = 1;
        f.gfxMin = 1200;
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        const ip::PmState &pm = ip::smu13State();
        CHECK_EQ(pm.dpmMin, 800);
        CHECK_EQ(pm.hardMin, 1200);                     // the opt-in floor, inside the PMFW's 800..2700
        CHECK_EQ(pm.softMax, 2700);
        CHECK_EQ(f.countMsg(kMsgSetHardMinGfxClk, 1200), 1u);

        // A runtime change is picked up by the existing hardMin comparison on the next tick.
        ip::smu13Config().gfxMin = 0;                   // back to the default: the PMFW's own MinGfxClk
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().hardMin, 800);
        CHECK_EQ(ip::smu13State().softMax, 2700);
        CHECK_EQ(f.countMsg(kMsgSetHardMinGfxClk, 800), 1u);
        f.destroy();
    }

    // ---- 9. opt-in gfxMin under the mode 2 governor: HardMin follows gfxMin, SoftMax stays in [lo, hi] ----------------
    {
        Fixture f;
        f.mode = 2;
        f.gfxMin = 1200;
        f.activity = 8000;                              // 80 % >= phx_pm_up 70: SoftMax at the ceiling
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().hardMin, 1200);
        CHECK_EQ(ip::smu13State().softMax, 2700);
        CHECK_EQ(f.countMsg(kMsgSetHardMinGfxClk, 1200), 1u);

        // A quiet tick: the governor lowers SoftMax to 2400 but may not go under the opt-in floor.
        f.activity = 2000;
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().hardMin, 1200);
        CHECK_EQ(ip::smu13State().softMax, 2400);
        CHECK(ip::smu13State().hardMin <= ip::smu13State().softMax);

        // gfxMin above the PMFW's ceiling clamps to dpmMax, never past SoftMax.
        ip::smu13Config().gfxMin = 3000;
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().hardMin, 2700);
        CHECK_EQ(ip::smu13State().softMax, 2700);
        CHECK(ip::smu13State().hardMin <= ip::smu13State().softMax);

        // gfxMin above gfxMax: the ceiling is raised to the floor, so HardMin <= SoftMax still holds.
        ip::smu13Config().gfxMin = 2500;
        ip::smu13Config().gfxMax = 2000;
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().hardMin, 2500);
        CHECK_EQ(ip::smu13State().softMax, 2500);
        CHECK(ip::smu13State().hardMin <= ip::smu13State().softMax);

        // A negative gfxMin is treated as "unset" (the PMFW floor), exactly like 0.
        ip::smu13Config().gfxMin = -5;
        ip::smu13Config().gfxMax = 0;
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().hardMin, 800);
        CHECK(ip::smu13State().hardMin <= ip::smu13State().softMax);
        f.destroy();
    }

    // ---- 10. SMU power-limit telemetry: StapmOpnLimit / StapmCurrentLimit at the verified offsets ---------------
    // SmuMetrics_t (+88 / +90), read in step() and published as PmState::stapmOpnMw / stapmCurMw. The fixture puts
    // 24002 / 24003 there; a wrong offset would publish another field's value (the neighbours are 86 and 92).
    {
        Fixture f;
        f.mode = 0;
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13State().stapmOpnMw, 24002);
        CHECK_EQ(ip::smu13State().stapmCurMw, 24003);
        // ... and they are not the neighbours, which is what an off-by-one struct would report.
        CHECK(ip::smu13State().stapmOpnMw != ip::smu13State().socketMw);   // 24002 != 25587
        CHECK(ip::smu13State().stapmCurMw != ip::smu13State().apuMw);      // 24003 != 26244
        f.destroy();
    }

    // ---- 11. power-limit leveling: default 0 sends NOTHING -----------------------------------------------
    // The default path is byte-identical: no mailbox message of any kind from the leveling feature.
    {
        Fixture f;
        f.mode = 0;
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(0), Status::Ok);
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(f.countMsg(kMsgSetStapmLimit, 0), 0u);
        CHECK_EQ(ip::smu13State().powerLimitWrites, 0u);
        CHECK_EQ(ip::smu13State().powerLimitAppliedMw, 0);
        CHECK_EQ(ip::smu13State().powerLimitErrors, 0u);
        f.destroy();
    }

    // ---- 12. bounds: < 15000, > 65000 and negative are refused before anything is sent --------------------
    // BadArgument is what the shell turns into EINVAL. Never EAGAIN: XNU's sysctl_root() spins on that forever.
    {
        Fixture f;
        f.mode = 0;
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(14999), Status::BadArgument);
        CHECK_EQ(ip::smu13SetPowerLimit(65001), Status::BadArgument);
        CHECK_EQ(ip::smu13SetPowerLimit(-1), Status::BadArgument);
        CHECK_EQ(ip::smu13SetPowerLimit(-45000), Status::BadArgument);
        // The bounds themselves are accepted (the range is inclusive).
        CHECK_EQ(ip::smu13SetPowerLimit(15000), Status::Unsupported);   // in range, opcodes unverified
        CHECK_EQ(ip::smu13SetPowerLimit(65000), Status::Unsupported);
        // Nothing reached the wire for any of them.
        CHECK_EQ(ip::smu13State().powerLimitWrites, 0u);
        CHECK_EQ(f.countMsg(kMsgSetStapmLimit, 0), 0u);
        // Four refusals were counted; the two in-range ones were not errors (nothing was attempted).
        CHECK_EQ(ip::smu13State().powerLimitErrors, 4u);
        f.destroy();
    }

    // ---- 13. a valid request with UNVERIFIED opcodes transmits nothing -----------------------------------
    // This is the safety gate: AMD's smu_v13_0_4_ppsmc.h defines no STAPM/fPPT/sPPT setter for this IP, so the
    // ids are not trusted. Unsupported (not a silent success) and zero messages -- in particular 0x16, which on
    // Phoenix is EnableGfxImu, a GFX power-up, must never carry a wattage.
    {
        Fixture f;
        f.mode = 0;
        f.init();
        CHECK_EQ(ip::smu13SetPowerLimit(45000), Status::Unsupported);
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(f.countMsg(kMsgSetStapmLimit, 45000), 0u);
        CHECK_EQ(f.countMsg(kMsgSetFastLimit, 45000), 0u);
        CHECK_EQ(f.countMsg(kMsgSetSlowLimit, 45000), 0u);
        CHECK_EQ(ip::smu13State().powerLimitWrites, 0u);
        CHECK_EQ(ip::smu13State().powerLimitAppliedMw, 0);
        // The gate is not an error: the firmware was never asked.
        CHECK_EQ(ip::smu13State().powerLimitErrors, 0u);
        f.destroy();
    }

    // ---- 14. Item 267 STT / power telemetry: cached from the existing transfer, zero extra mailbox writes ----
    // One PM tick sends exactly the existing messages (setup: GetDriverIfVersion + SetDriverDramAddrHigh/Low +
    // TransferTable(DpmClocks); step: TransferTable(SmuMetrics)). No new message id is emitted, and the nine new
    // PmState fields are populated from that same SmuMetrics_t copy.
    {
        Fixture f;
        f.mode = 0;                                     // telemetry only: no clock messages
        f.init();
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        const ip::PmState &pm = ip::smu13State();
        CHECK_EQ(pm.vddTdc, 25001);
        CHECK_EQ(pm.socTdc, 25002);
        CHECK_EQ(pm.vddEdc, 25003);
        CHECK_EQ(pm.socEdc, 25004);
        CHECK_EQ(pm.skinTemp, 25005);
        CHECK_EQ(pm.deviceState, 3);
        CHECK_EQ(pm.curTemp, 25006);
        CHECK_EQ(pm.filterAlpha, 25007);
        CHECK_EQ(pm.avgSocketMw, static_cast<int>(kSocketMwAvg));
        // setup messages + the one SmuMetrics transfer = 5 messages; no STT-specific mailbox message exists.
        CHECK_EQ(f.countMsg(0x03u, 0u), 1u);            // GetDriverIfVersion
        CHECK_EQ(f.countMsg(0x0Du, 0x80u), 1u);         // SetDriverDramAddrHigh of MC 0x8001200000
        CHECK_EQ(f.countMsg(0x0Eu, 0x01200000u), 1u);   // SetDriverDramAddrLow of MC 0x8001200000
        CHECK_EQ(f.countMsg(kMsgTransferTableSmu2Dram, 4u), 1u);
        CHECK_EQ(f.countMsg(kMsgTransferTableSmu2Dram, 7u), 1u);
        CHECK_EQ(f.msgs.size(), 5u);
        const size_t firstTickMsgs = f.msgs.size();
        // Every later tick adds exactly one message: the existing SmuMetrics transfer (table 7).
        CHECK_EQ(ip::smu13Tick(), Status::Ok);
        CHECK_EQ(f.msgs.size(), firstTickMsgs + 1u);
        CHECK_EQ(f.msgs.back().first, kMsgTransferTableSmu2Dram);
        CHECK_EQ(f.msgs.back().second, 7u);
        CHECK_EQ(pm.skinTemp, 25005);                   // still populated on the next tick
        CHECK_EQ(pm.vddTdc, 25001);
        f.destroy();
    }

    printf("test_smu13_dpm: OK\n");
    return 0;
}
