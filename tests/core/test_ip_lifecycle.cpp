// SPDX-License-Identifier: MIT
// test_ip_lifecycle.cpp — the IP table and the Device's iterative traversals over the 780M's exact DAG.
//   Gfx11 -> {Smu13, Psp13, Mes11}   Mes11 -> {Psp13}   Sdma6 -> {Mes11, Psp13}
//   Dcn314 -> {Smu13}   Vcn4 -> {Smu13, Psp13}   Smu13 -> {}   Psp13 -> {}
//   1. the DAG: every block after all of its dependencies, the two roots first; suspend is the exact reverse,
//      resume the forward order again;
//   2. the states: Off -> Early -> Ready -> Suspended -> Ready -> Off, per block, by the traversal that moved it;
//   3. a failing hw_init unwinds what it already moved, in reverse, and the device stays Early;
//   4. the PSP's TOS flag is telemetry, never a bring-up veto: a down flag is recorded and the device still runs;
//   5. a cycle in the table is refused at init (a copy of the table with Mes11 -> Gfx11 added);
//   6. Vcn4::hw_init leaves VCN power-gated (live 4A5DC6E3 cold-boot behaviour): no PowerUpVcn (0x07) at boot and
//      no PowerDownVcn (0x06) on suspend until something explicitly powers it;
//   7. Gfx11::soft_reset is the kill-all under rlcLock: the live register sequence, and nothing else moved;
//   8. a soft reset walks the Ready blocks forward and marks each one reset; suspend skips non-Ready blocks;
//   9. init refuses a block the shell left without state (NoResources), and frees the locks;
//  10. the production binder (what the v2 shell calls) binds all seven blocks -- SDMA included -- so init succeeds
//      and both traversals run. The shell's own six-block copy is what made Device::init refuse the device.
#include "os_sim_harness.h"
#include "phx_ip.h"

#include <string>
#include <string.h>
#include <vector>

using namespace phx;
using namespace phx::test;

// ---- the fake firmware and registers -------------------------------------------------------------------------------
struct IpLog {
    std::vector<std::string> events;          // "block:what", in call order
    std::vector<std::pair<uint32_t, uint32_t>> smu;   // every SMU message (msg, arg)
    uint32_t rlcSafeMode = 0, sqCmd = 0;
    std::vector<uint32_t> sqCmds;
    bool tosReady = true;
    bool refuseVcn = false;
    int failHwInit = -1;                      // a block index whose hw_init fails
    uint32_t timerPeriods = 0;                // phx_os_timer_periodic calls (periods seen)
    bool timerStopped = false;
    void add(const char *b, const char *what) { events.push_back(std::string(b) + ":" + what); }
};

// Which block the test's spy ops wrap: the real Ops, with the event recorded around each call.
struct Spy {
    ip::Ops real;        // the block's own ops (what the unit built)
    void *ctx;           // the block's state (what the Bind installed): the key the ops are called with
    const char *name;
    int index;
    IpLog *log;
    // The traversals hand each op its block's REAL ctx (blocks hand it to each other too: Vcn4 -> Smu13), so
    // the spy is found from that ctx, never substituted for it.
    static Spy *gSpies[8];
    static Spy &of(void *c) {
        for (int i = 0; i < 8; i++) if (gSpies[i] && gSpies[i]->ctx == c) return *gSpies[i];
        CHECK(false && "op called with an unknown ctx");
        return *gSpies[0];
    }
    static Status early(void *c) { Spy &s = of(c); s.log->add(s.name, "early"); return s.real.early_init(c); }
    static Status hw(void *c) {
        Spy &s = of(c);
        if (s.log->failHwInit == s.index) { s.log->add(s.name, "hw-fail"); return Status::NotReady; }
        const Status r = s.real.hw_init(c);
        s.log->add(s.name, r == Status::Ok ? "hw" : "hw-refused");
        return r;
    }
    static Status sus(void *c) { Spy &s = of(c); s.log->add(s.name, "suspend"); return s.real.suspend(c); }
    static Status res(void *c) { Spy &s = of(c); s.log->add(s.name, "resume"); return s.real.resume(c); }
    static bool       idle(void *c) { Spy &s = of(c); return s.real.is_idle(c); }
    static Status sr(void *c) { Spy &s = of(c); s.log->add(s.name, "reset"); return s.real.soft_reset ? s.real.soft_reset(c) : Status::Ok; }
    static Status fini(void *c) { Spy &s = of(c); s.log->add(s.name, "fini"); return s.real.hw_fini(c); }
};

Spy *Spy::gSpies[8];
static void unspy() { for (int i = 0; i < 8; i++) Spy::gSpies[i] = nullptr; }

struct IpDev {
    phx_os_ctx *os = nullptr;
    std::vector<uint8_t> fb, db;
    sched::Aperture aper;
    ip::Device dev;
    IpLog log;
    Spy spies[8];
    uint32_t mesWb = 0, mesRptr = 0;
    // the events a traversal produced, as "a,b,c"
    std::string join(size_t from) {
        std::string r;
        for (size_t i = from; i < log.events.size(); i++) { if (i > from) r += ','; r += log.events[i]; }
        return r;
    }
    // the mailbox: the live smuMessage's shape. Answers Result_OK, and on TransferTableSmu2Dram writes the table.
    static int smuMessage(void *cv, uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after) {
        IpDev *d = static_cast<IpDev *>(cv);
        d->log.smu.push_back({msg, arg});
        if (after) *after = msg == 0x03 ? 8u : 0u;          // GetDriverIfVersion -> DriverIf 8
        if (msg == 0x06 || msg == 0x07) {                   // PowerDownVcn / PowerUpVcn
            if (d->log.refuseVcn) { *resp = 0xFCu; return 1; }
            *resp = 0x01u; return 0;
        }
        if (msg == 0x0F) {                                 // TransferTableSmu2Dram
            uint16_t *t = reinterpret_cast<uint16_t *>(d->fb.data() + 0x1200000);
            for (uint32_t i = 0; i < 2048; i++) t[i] = 0;
            if (arg == 7) {                                 // SmuMetrics: 160 bytes
                t[0] = 1200;   // GfxclkFrequency MHz
                t[1] = 800;    // SocclkFrequency
                t[4] = 1200;   // MemclkFrequency
                t[6] = 8000;   // GfxActivity centi-% = 80 %
                t[12] = 900;   // Power[0] VDDCR_VDD mW
                t[13] = 300;   // Power[1] VDDCR_SOC mW
                t[40] = 6500;  // GfxTemperature centi-C
                t[41] = 5500;  // SocTemperature
                t[42] = 1;     // ThrottlerStatus
                t[43] = 4500;  // CurrentSocketPower mW
                reinterpret_cast<uint32_t *>(t)[23] = 42000;   // ApuPower (offset 92)
                t[60] = 1100;  // AverageGfxclkFrequency
                t[61] = 1000;  // AverageFclkFrequency
                t[62] = 7000;  // AverageGfxActivity centi-% = 70 %
                t[63] = 950;   // AverageSocclkFrequency
                t[68] = 4300;  // AverageSocketPower
                t[69] = 3000;  // AverageCorePower
                for (uint32_t i = 0; i < 8; i++) t[70 + i] = static_cast<uint16_t>(1000 + i * 100);  // C0[0..7]
            } else if (arg == 4) {                          // DpmClocks: MinGfxClk uint32 at +296, MaxGfxClk at +300
                uint8_t *dpm = d->fb.data() + 0x1200000;
                const uint32_t lo = 400, hi = 2200;
                for (uint32_t i = 0; i < 4; i++) {
                    dpm[296 + i] = static_cast<uint8_t>((lo >> (8 * i)) & 0xFF);
                    dpm[300 + i] = static_cast<uint8_t>((hi >> (8 * i)) & 0xFF);
                }
            }
        }
        *resp = 0x01u; return 0;
    }
    // the shell's binding: each block gets its state, in the order the live bring-up owns it
    static Status bind(ip::Device *dev, void *cv) {
        IpDev *d = static_cast<IpDev *>(cv);
        ip::Block *b = dev->blocks;
        ip::gfx11Bind(d->os, dev->rlcLock, &b[0].ctx);
        ip::mes11Bind(&d->mesWb, &d->mesRptr, &b[1].ctx);
        b[2].ctx = &d->mesWb;                                // Sdma6: the lifecycle stub needs no state
        ip::dcn314Bind(&b[3].ctx);
        ip::vcn4Bind(dev, 0, &b[4].ctx);
        ip::PmConfig cfg{};
        cfg.periodMs = 0;                                    // no timer in this test: the ticks are the test's
        ip::smu13Bind(dev, d->os, &d->aper, 0x8000000000ull, cfg, &b[5].ctx);
        ip::psp13Bind(d->os, &b[6].ctx);
        return Status::Ok;
    }
    // What the production v2 shell calls: core's one binding of the table's seven blocks.
    static Status productionBind(ip::Device *dev, void *cv) {
        IpDev *d = static_cast<IpDev *>(cv);
        ip::BindParams p{};
        p.os = d->os;
        p.rlcLock = dev->rlcLock;
        p.aperture = &d->aper;
        p.mcBase = 0x8000000000ull;
        p.pm.periodMs = 0;
        return ip::bind780m(dev, p);
    }
    // ---- the register spies: RLC safe mode, SQ_CMD, the PSP's TOS flag -----------------------------------------
    // one read hook per hooked register (the hook carries the user pointer, not the register)
    static uint32_t readTos(void *cv) { return static_cast<IpDev *>(cv)->log.tosReady ? 0x80000000u : 0u; }
    static uint32_t readRlc(void *cv) { return static_cast<IpDev *>(cv)->log.rlcSafeMode & 1u; }   // bit 0: still entering
    static void writeRlc(void *cv, uint32_t val) {
        IpDev *d = static_cast<IpDev *>(cv);
        d->log.rlcSafeMode = val;
        d->log.add("reg", val == 3 ? "rlc-enter" : "rlc-exit");
    }
    static void writeSq(void *cv, uint32_t val) {
        IpDev *d = static_cast<IpDev *>(cv);
        d->log.sqCmd = val; d->log.sqCmds.push_back(val); d->log.add("reg", "sq-cmd");
    }
    void init(bool tos = true, bool production = false) {
        struct phx_os_pci_info info{};
        info.bar5_len = 256ull << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 20;
        phx_os_sim_configure(os, &cfg);
        phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, readRlc, writeRlc, this);
        phx_os_sim_mmio_hook(os, ip::kRegSqCmd, nullptr, writeSq, this);
        phx_os_sim_mmio_hook(os, 0x16080, readTos, nullptr, this);
        fb.assign(64u << 20, 0); db.assign(4096, 0);
        aper = sched::Aperture{fb.data(), fb.size(), db.data(), db.size()};
        log.tosReady = tos;
        unspy();
        CHECK_EQ(dev.init(os, this, smuMessage, production ? productionBind : bind, this), Status::Ok);
        // wrap every block's Ops in the spy
        static const char *names[8] = {"gfx", "mes", "sdma", "dcn", "vcn", "smu", "psp"};
        for (uint32_t i = 0; i < dev.count; i++) {
            spies[i] = Spy{dev.blocks[i].ops, dev.blocks[i].ctx, names[i], static_cast<int>(i), &log};
            Spy::gSpies[i] = &spies[i];
            dev.blocks[i].ops.early_init = Spy::early; dev.blocks[i].ops.hw_init = Spy::hw;
            dev.blocks[i].ops.suspend = Spy::sus; dev.blocks[i].ops.resume = Spy::res;
            dev.blocks[i].ops.is_idle = Spy::idle;
            dev.blocks[i].ops.soft_reset = Spy::sr; dev.blocks[i].ops.hw_fini = Spy::fini;
        }
    }
    void destroy() {
        unspy();
        dev.destroy();
        phx_os_ctx_destroy(os);
    }
};

static size_t count(const std::string &s, const char *needle) {
    size_t n = 0, p = 0;
    while ((p = s.find(needle, p)) != std::string::npos) { n++; p += 1; }
    return n;
}

int main() {
    // ---- 1-2. the DAG and the states ---------------------------------------------------------------------------
    {
        IpDev d;
        d.init();
        // the exact 780M DAG as declared (a block's mask has one bit per block INDEX: the table's order)
        const uint8_t Mes = 1u << 1, Smu = 1u << 5, Psp = 1u << 6;   // by block index (gfx 0, sdma 2, dcn 3, vcn 4)
        CHECK_EQ(d.dev.find(ip::IdGfx)->dependsOnMask, static_cast<uint8_t>(Smu | Psp | Mes));
        CHECK_EQ(d.dev.find(ip::IdMes)->dependsOnMask, static_cast<uint8_t>(Psp));
        CHECK_EQ(d.dev.find(ip::IdSdma)->dependsOnMask, static_cast<uint8_t>(Mes | Psp));
        CHECK_EQ(d.dev.find(ip::IdDcn)->dependsOnMask, static_cast<uint8_t>(Smu));
        CHECK_EQ(d.dev.find(ip::IdVcn)->dependsOnMask, static_cast<uint8_t>(Smu | Psp));
        CHECK_EQ(d.dev.find(ip::IdSmu)->dependsOnMask, 0u);
        CHECK_EQ(d.dev.find(ip::IdPsp)->dependsOnMask, 0u);
        CHECK_EQ(d.dev.count, 7u);
        CHECK(strcmp(d.dev.find(ip::IdGfx)->name, "gfx11") == 0);

        CHECK_EQ(d.dev.earlyInitAll(), Status::Ok);
        std::string e = d.join(0);
        CHECK_EQ(count(e, ":early"), 7u);
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK_EQ(static_cast<int>(d.dev.blocks[i].state), static_cast<int>(ip::State::Early));
        CHECK_EQ(static_cast<int>(d.dev.deviceState), static_cast<int>(ip::State::Early));

        const size_t h0 = d.log.events.size();
        CHECK_EQ(d.dev.hwInitAll(), Status::Ok);
        const std::string h = d.join(h0);
        // every dependency before its dependent
        CHECK(h.find("smu:hw") != std::string::npos && h.find("psp:hw") != std::string::npos);
        CHECK(h.find("smu:hw") < h.find("gfx:hw"));
        CHECK(h.find("psp:hw") < h.find("gfx:hw"));
        CHECK(h.find("mes:hw") < h.find("gfx:hw"));
        CHECK(h.find("psp:hw") < h.find("mes:hw"));
        CHECK(h.find("mes:hw") < h.find("sdma:hw"));
        CHECK(h.find("psp:hw") < h.find("sdma:hw"));
        CHECK(h.find("smu:hw") < h.find("dcn:hw"));
        CHECK(h.find("smu:hw") < h.find("vcn:hw"));
        CHECK(h.find("psp:hw") < h.find("vcn:hw"));
        // the two roots are first
        CHECK(h.rfind("smu:hw", 0) == 0 || h.rfind("psp:hw", 0) == 0);
        CHECK_EQ(count(h, ":hw"), 7u);
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK_EQ(static_cast<int>(d.dev.blocks[i].state), static_cast<int>(ip::State::Ready));

        // 6: VCN stays power-gated at boots: nothing sent PowerUpVcn (0x07)
        bool upSeen = false;
        for (auto &m : d.log.smu) if (m.first == 0x07 && m.second == 0) upSeen = true;
        CHECK(!upSeen);
        // the SMU's own setup still ran: SetDriverDramAddr is there
        bool addrSeen = false;
        for (auto &m : d.log.smu) if (m.first == 0x0E) addrSeen = true;
        CHECK(addrSeen);
        // the PM state is live: the DPM range was read by setup (ticks = 0 with no timer)
        fprintf(stderr, "\n");
        CHECK_EQ(ip::smu13State().dpmMin, 400);
        CHECK_EQ(ip::smu13State().dpmMax, 2200);

        // the exact reverse: suspend
        const size_t s0 = d.log.events.size();
        CHECK_EQ(d.dev.suspendAll(), Status::Ok);
        std::string s = d.join(s0);
        // VCN was never powered, so suspend sends no PowerDownVcn (0x06)
        bool downSeen = false;
        for (auto &m : d.log.smu) if (m.first == 0x06) downSeen = true;
        CHECK(!downSeen);
        CHECK(s.find("smu:suspend") != std::string::npos);
        CHECK(s.find("vcn:suspend") != std::string::npos);
        CHECK_EQ(count(s, ":suspend"), 7u);
        CHECK(s.find("gfx:suspend") < s.find("smu:suspend"));
        CHECK(s.find("gfx:suspend") < s.find("mes:suspend"));
        // resume: the forward order again
        const size_t r0 = d.log.events.size();
        CHECK_EQ(d.dev.resumeAll(), Status::Ok);
        std::string r = d.join(r0);
        CHECK_EQ(count(r, ":resume"), 7u);
        CHECK(r.find("smu:resume") < r.find("gfx:resume"));
        CHECK(r.find("psp:resume") < r.find("mes:resume"));
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK_EQ(static_cast<int>(d.dev.blocks[i].state), static_cast<int>(ip::State::Ready));

        // 8: soft reset walks the Ready blocks forward, and the gfx reset is the kill-all
        d.log.events.clear();
        d.log.sqCmds.clear();
        CHECK_EQ(d.dev.softReset(), Status::Ok);
        std::string sr = d.join(0);
        CHECK_EQ(count(sr, ":reset"), 7u);                   // only Gfx11 and Smu13 have a body; all are walked
        CHECK(sr.find("smu:reset") < sr.find("gfx:reset"));
        // 7: the kill-all: RLC enter, SQ_CMD 0x13 (every wave: no VMID bits), RLC exit -- under rlcLock
        CHECK_EQ(d.log.sqCmds.size(), 1u);
        CHECK_EQ(d.log.sqCmds[0], 0x13u);
        CHECK(sr.find("reg:rlc-enter") < sr.find("reg:sq-cmd"));
        CHECK(sr.find("reg:sq-cmd") < sr.find("reg:rlc-exit"));
        // the scheduler's hook is the same thing with one VMID
        CHECK_EQ(ip::gfxKillWavesLocked(d.dev.find(ip::IdGfx)->ctx, 11, false), Status::Ok);
        CHECK_EQ(d.log.sqCmds[1], 0x13u | 0x80u | (11u << 28));
        // the device survived the reset: still Ready everywhere
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK_EQ(static_cast<int>(d.dev.blocks[i].state), static_cast<int>(ip::State::Ready));

        // fini: the reverse, to Off; the timer (none here) is stopped
        const size_t f0 = d.log.events.size();
        CHECK_EQ(d.dev.hwFiniAll(), Status::Ok);
        std::string f = d.join(f0);
        CHECK_EQ(count(f, ":fini"), 7u);
        CHECK(f.find("gfx:fini") < f.find("smu:fini"));
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK_EQ(static_cast<int>(d.dev.blocks[i].state), static_cast<int>(ip::State::Off));
        CHECK_EQ(static_cast<int>(d.dev.deviceState), static_cast<int>(ip::State::Off));
        d.destroy();
    }

    // ---- 2b. lazy smu13 setup from a PM tick, and every SmuMetrics_t field the live sysctls expose -------------
    {
        IpDev d;
        d.init();
        CHECK_EQ(d.dev.earlyInitAll(), Status::Ok);
        CHECK_EQ(ip::smu13State().state, 0);               // hwInitAll never ran: the block is not up yet
        CHECK_EQ(ip::smu13Tick(), Status::Ok);              // step() sets it up lazily (no !ready gate in tick)
        const ip::PmState &pm = ip::smu13State();
        CHECK_EQ(pm.state, 1);
        CHECK_EQ(pm.dpmMin, 400);
        CHECK_EQ(pm.dpmMax, 2200);
        CHECK_EQ(pm.gfxclk, 1200);
        CHECK_EQ(pm.gfxclkAvg, 1100);
        CHECK_EQ(pm.busy, 80);
        CHECK_EQ(pm.busyAvg, 70);
        CHECK_EQ(pm.fclkAvg, 1000);
        CHECK_EQ(pm.socclk, 800);
        CHECK_EQ(pm.memclk, 1200);
        CHECK_EQ(pm.socketMw, 4500);
        CHECK_EQ(pm.socketMwAvg, 4300);
        CHECK_EQ(pm.coreMwAvg, 3000);
        CHECK_EQ(pm.apuMw, 42000);
        CHECK_EQ(pm.vddMw, 900);
        CHECK_EQ(pm.socMw, 300);
        CHECK_EQ(pm.gfxTemp, 6500);
        CHECK_EQ(pm.socTemp, 5500);
        CHECK_EQ(pm.throttler, 1);
        CHECK_EQ(pm.c0, 1350);                            // mean of 1000, 1100, ..., 1700
        CHECK_EQ(pm.vramWasZero, 1);                      // the table page was clear before first use
        d.destroy();
    }

    // ---- 3. a failing hw_init unwinds in reverse ---------------------------------------------------------------
    {
        IpDev d;
        d.init();
        CHECK_EQ(d.dev.earlyInitAll(), Status::Ok);
        d.log.failHwInit = 4;                                // Vcn4's hw_init fails
        d.log.events.clear();
        CHECK_EQ(d.dev.hwInitAll(), Status::NotReady);
        std::string h = d.join(0);
        CHECK(h.find("vcn:hw-fail") != std::string::npos);
        // what moved to Ready before the failure is back to Early, by hw_fini, in REVERSE order
        // the order is Kahn's with the lowest index first: psp, smu, mes, gfx, sdma, dcn, vcn -- so everything
        // before Vcn ran (and is unwound), and nothing is left after it to run
        CHECK(h.find("gfx:hw") != std::string::npos);
        CHECK(h.find("sdma:hw") != std::string::npos);
        CHECK(h.find("dcn:hw") != std::string::npos);
        // the unwind: a fini for every hw that ran, in the reverse of the hw order
        std::vector<std::string> hwOrder, finiOrder;
        for (auto &e : d.log.events) {
            if (e.size() > 3 && e.substr(e.size() - 3) == ":hw") hwOrder.push_back(e.substr(0, e.size() - 3));
            if (e.size() > 5 && e.substr(e.size() - 5) == ":fini") finiOrder.push_back(e.substr(0, e.size() - 5));
        }
        CHECK_EQ(hwOrder.size(), 6u);                         // psp, smu, mes, gfx, sdma, dcn: all before vcn
        CHECK_EQ(hwOrder.size(), finiOrder.size());
        for (size_t i = 0; i < hwOrder.size(); i++) CHECK(finiOrder[i] == hwOrder[hwOrder.size() - 1 - i]);
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK_EQ(static_cast<int>(d.dev.blocks[i].state), static_cast<int>(ip::State::Early));
        CHECK_EQ(static_cast<int>(d.dev.deviceState), static_cast<int>(ip::State::Early));
        d.destroy();
    }

    // ---- 4. the PSP's TOS flag is down after mesboot: recorded, never a bring-up veto -------------------------
    {
        IpDev d;
        d.init(/*tos*/ false);
        CHECK_EQ(d.dev.earlyInitAll(), Status::Ok);
        d.log.events.clear();
        CHECK_EQ(d.dev.hwInitAll(), Status::Ok);          // adoptQueue must not be bricked by a post-mesboot flag
        CHECK(!ip::psp13TosUp());                          // the observation is kept for telemetry
        std::string h = d.join(0);
        CHECK(h.find("mes:hw") != std::string::npos);
        CHECK(h.find("gfx:hw") != std::string::npos);
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK_EQ(static_cast<int>(d.dev.blocks[i].state), static_cast<int>(ip::State::Ready));
        d.destroy();
    }

    // ---- 4b. an explicit PowerUpVcn still goes through the SMU and reports its refusal --------------------------
    {
        IpDev d;
        d.init();
        d.log.refuseVcn = true;
        CHECK_EQ(d.dev.earlyInitAll(), Status::Ok);
        CHECK_EQ(d.dev.hwInitAll(), Status::Ok);          // no implicit PowerUpVcn: bring-up is unaffected
        const ip::Block *smu = d.dev.find(ip::IdSmu);
        CHECK(smu && smu->ctx);
        CHECK_EQ(ip::smuPowerVcn(smu->ctx, true, 0), Status::Faulted);   // the explicit path is honest
        d.destroy();
    }

    // ---- 5. a cycle is refused at init --------------------------------------------------------------------------
    {
        IpDev d;
        struct phx_os_pci_info info{};
        info.bar5_len = 256ull << 20;
        d.os = phx_os_ctx_create(&info);
        struct phx_os_sim_config cfg{};
        cfg.mmio_dwords = 1u << 20;
        phx_os_sim_configure(d.os, &cfg);
        // Mes11 -> Gfx11 closes a cycle: the table is a copy, the device's own stays intact
        ip::Device dev;
        CHECK_EQ(dev.init(d.os, &d, IpDev::smuMessage, [](ip::Device *dv, void *cv) -> Status { return IpDev::bind(dv, cv); }, &d), Status::Ok);
        dev.blocks[1].dependsOnMask |= 1u << ip::IdGfx;
        // the traversal refuses the cycle (every topo order is recomputed from the mask)
        CHECK_EQ(dev.hwInitAll(), Status::BadArgument);
        (void)count;
        dev.destroy();
        phx_os_ctx_destroy(d.os);
    }

    // ---- 9. a block left unbound: NoResources, and the locks are freed -------------------------------------------
    {
        IpDev d;
        struct phx_os_pci_info info{};
        info.bar5_len = 256ull << 20;
        d.os = phx_os_ctx_create(&info);
        struct phx_os_sim_config cfg{};
        cfg.mmio_dwords = 1u << 20;
        phx_os_sim_configure(d.os, &cfg);
        CHECK_EQ(d.dev.init(d.os, &d, IpDev::smuMessage, [](ip::Device *, void *) -> Status { return Status::Ok; }, &d),
                 Status::NoResources);
        CHECK(d.dev.smuLock == nullptr && d.dev.rlcLock == nullptr);
        uint32_t objs = 0; uint64_t bytes = 0;
        phx_os_sim_leaks(d.os, &objs, &bytes);
        CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
        phx_os_ctx_destroy(d.os);
    }

    // ---- 10. the production binder: seven blocks, SDMA included, the device accepts it --------------------------
    {
        IpDev d;
        d.init(true, true);
        CHECK_EQ(d.dev.count, 7u);
        // every block carries state: Device::init would have returned NoResources otherwise
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK(d.dev.blocks[i].ctx != nullptr);
        const ip::Block *sdma = d.dev.find(ip::IdSdma);
        CHECK(sdma && sdma->ctx);
        // the binder alone is enough for the traversals: nothing is left for the shell to fill in
        CHECK_EQ(d.dev.earlyInitAll(), Status::Ok);
        CHECK_EQ(d.dev.hwInitAll(), Status::Ok);
        for (uint32_t i = 0; i < d.dev.count; i++) CHECK_EQ(static_cast<int>(d.dev.blocks[i].state), static_cast<int>(ip::State::Ready));
        d.destroy();
    }

    printf("test_ip_lifecycle: OK\n");
    return 0;
}
