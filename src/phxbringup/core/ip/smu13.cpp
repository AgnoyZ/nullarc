// SPDX-License-Identifier: MIT
// ip/smu13.cpp — the SMU 13.0.4 block: the message mailbox, the power-management policy, and clock gating.
//
// A port of the live kext's PM patch (tools/upstream34_layout/smu_pm.py: pmSend / pmTransfer / pmSetup /
// pmSetRange / pmPolicy / cgPolicy / pmTick) onto os_iface, as one IP block. What the live code spread over the
// driver -- the mailbox under smuLock, the DriverIf check, the driver table in VRAM, the three modes, the
// ondemand governor of src/amd/phx_smu_pm.h, the GFX clock-gating registers -- is here, in one place.
//
// The rules the live code keeps, kept:
//   - every message goes under smuLock (rank Smu, a LEAF held alone): the debug selector, PowerUpVcn and the PM
//     messages cannot interleave with each other;
//   - the floor is never above the PMFW's own DpmClocks MinGfxClk (phxpm::clampRange);
//   - raising a range sets SoftMax first, lowering sets HardMin first, so HardMin <= SoftMax at every step;
//   - clock gating is written inside RLC safe mode, under rlcLock (a leaf).
#include "phx_ip.h"
#include "phx_sched.h"
// The pure policy (clampRange / governorStep): header-only, no includes of its own, namespace phxpm.
#include "../../../amd/phx_smu_pm.h"

namespace phx {
namespace ip {

// ---- the live constants (smu_v13_0_4_ppsmc.h, smu13_driver_if_v13_0_4.h) --------------------------------------
static constexpr uint32_t kMsgGetDriverIfVersion   = 0x03u;
static constexpr uint32_t kMsgSetDriverDramAddrHigh = 0x0Du;
static constexpr uint32_t kMsgSetDriverDramAddrLow  = 0x0Eu;
static constexpr uint32_t kMsgTransferTableSmu2Dram = 0x0Fu;
static constexpr uint32_t kMsgSetSoftMaxGfxClk     = 0x1Bu;
static constexpr uint32_t kMsgSetHardMinGfxClk     = 0x1Cu;
static constexpr uint32_t kMsgPowerDownVcn         = 0x06u;   // tools/upstream34_layout/vcn_power.py
static constexpr uint32_t kMsgPowerUpVcn           = 0x07u;
static constexpr uint32_t kResultOk                = 0x01u;
static constexpr uint32_t kDriverIfVersion         = 8u;      // PHX_SMU13_0_4_DRIVER_IF_VERSION
static constexpr uint32_t kTableSmuMetrics         = 7u;
static constexpr uint32_t kTableDpmClocks          = 4u;
static constexpr uint32_t kDpmClocksBytes          = 304u;
static constexpr uint32_t kDpmClocksMinGfxOff      = 296u;
static constexpr uint64_t kSmuTableVramOff         = 0x1200000ull;   // the table page (BAR0 / MC offset)

// ---- opt-in STAPM / fPPT / sPPT leveling: the opcode table and its verification gate ------------------------------
// The mailbox is the MP1 one this file already speaks (`send()`: MP1_SMN_C2PMSG_66 request / _90 response /
// _82 argument, per Linux smu_v13_0_4_init_msg_ctl and RyzenAdj's TYPE_MP1 for FAM_PHOENIX). The question this
// table answers is the MESSAGE ID, and on Phoenix it is NOT settled:
//
//   * AMD's smu_v13_0_4_ppsmc.h -- the header generated for exactly this IP (SMU 13.0.4, Phoenix 1) -- defines
//     no STAPM/fPPT/sPPT setter anywhere in 0x01..0x30 (PPSMC_Message_Count == 0x31). Its 0x14/0x15/0x16 are
//     SetSoftMinFclk / SetSoftMinVcn / EnableGfxImu.
//   * RyzenAdj's set_stapm_limit/set_fast_limit/set_slow_limit send 0x14/0x15/0x16 to the MP1 mailbox on
//     FAM_PHOENIX. Taken literally on Phoenix that is a clock-range message, another clock-range message, and a
//     GFX IMU power-up.
//   * Linux's smu_v13_0_4_ppt_funcs assigns no set_power_limit at all, and its message map has no such entry.
//
// So there is no opcode that an authoritative source for this part agrees on. Guessing one here would put an
// unrelated firmware command on the wire, and 0x16 would ask the PMFW to power up GFX. Until a verified id
// exists, the feature stays compiled and fully tested but TRANSMITS NOTHING: kPowerLimitOpcodesVerified is the
// single switch, and smu13SetPowerLimit() refuses with Unsupported while it is false. Flip it only with a
// citation for this IP in docs/SMU13-POWER-LEVELING.md and an opcode a reviewer can check.
//
// The switch is a macro so ONE offline test binary can compile this same source with it forced on and prove the
// sequence order and the fail-closed abort on a refused message (test_smu13_power_limit). The production build
// never defines it, so the shipped kext keeps the gate closed and sends nothing -- and with the gate closed the
// transmit code below is not even compiled (see the #if around powerLimitApply).
#ifndef PHX_POWER_LIMIT_OPCODES_VERIFIED
#define PHX_POWER_LIMIT_OPCODES_VERIFIED 0
#endif

#if PHX_POWER_LIMIT_OPCODES_VERIFIED
// STAPM, then fPPT, then sPPT: the order the task's contract fixes. These ids are still NOT verified for SMU
// 13.0.4 -- they are what RyzenAdj sends, and AMD's header for this IP defines other messages there. They exist
// only so the offline test can prove the sequence shape; see docs/SMU13-POWER-LEVELING.md before believing them.
static constexpr uint32_t kMsgSetStapmLimit = 0x14u;   // ppsmc 0x14 is SetSoftMinFclk
static constexpr uint32_t kMsgSetFastLimit  = 0x15u;   // ppsmc 0x15 is SetSoftMinVcn
static constexpr uint32_t kMsgSetSlowLimit  = 0x16u;   // ppsmc 0x16 is EnableGfxImu
#endif

// RLC_CGTT_MGCG_OVERRIDE, RLC_CGCG_CGLS_CTRL, RLC_CGCG_CGLS_CTRL_3D, CP_RB_WPTR_POLL_CNTL, CP_INT_CNTL_RING0,
// SDMA0_RLC_CGCG_CTRL (dwords, GC 11.0.1 / SDMA 6.0.1): the live kCgRegs
static const uint32_t kCgRegs[6] = {0xEC48, 0xEC49, 0xECC5, 0x21C2, 0x306A, 0x12BC};
static constexpr uint32_t kCgMgcgOverrideOn   = 0x000600c1;   // what Linux leaves: MGCG/CGCG/CGLS overrides clear
static constexpr uint32_t kCgCgcgCglsCtrlOn   = 0x0000363f;   // CGCG_EN | CGLS_EN, Linux's idle threshold and CGLS rep

// ---- the state ----------------------------------------------------------------------------------------------------
struct Smu {
    Device      *dev;
    phx_os_ctx  *os;
    const sched::Aperture *aper;   // BAR0: the table page is reached through it (the live fbAper)
    uint64_t     mcBase;       // = fbMcBase: BAR0 offset X is the GPU address mcBase + X
    PmConfig     cfg;
    PmState      pm;
    // the setup / resync bookkeeping of the live code
    bool   ready = false, dead = false, resync = false;
    uint32_t fails = 0, resets = 0;
    uint32_t cgChecks = 0;
    bool   cgOn = false, cgSaved = false;
    bool   gfxParked = false;   // opt-in GFXOFF has AllowGfxOff outstanding: no GC register access
    uint32_t cgOld[6] = {};
    void  *timer = nullptr;
    bool   sleeping = false;
    // opt-in power-limit leveling: the tick the last successful write happened on, so the hold re-applies on a
    // ~2 s cadence of the owner's ticks rather than on every one.
    uint32_t plAppliedTick = 0;
    // the blocks that depend on this one and ask it for something at hw_init: Vcn4
    void (*onPowerUpVcn)(void *ctx, bool ok);
    void  *vcnCtx;
};
static Smu g;

// Defined with the rest of the leveling code below; step() calls it every tick (a no-op unless leveling is on).
static void powerLimitHoldTick(Smu &s);

// The BAR0 aperture is the scheduler's type (phx_sched.h): what the shell maps; the pure layer only loads and
// stores through it.

// ---- the mailbox: ONE message path, under smuLock -----------------------------------------------------------------
// The live smuMessage(): request, poll the response, read the "after" register. The Device carries the OS side
// of it (the registers, the polling), the block carries the lock.
static bool send(Smu &s, uint32_t msg, uint32_t arg, uint32_t *resp = nullptr, uint32_t *after = nullptr) {
    if (!s.dev || !s.dev->smuMessage) return false;
    uint32_t r = 0, a = 0;
    phx_os_mutex_lock(s.dev->smuLock);
    const int rc = s.dev->smuMessage(s.dev->smuCtx, msg, arg, &r, &a);
    phx_os_mutex_unlock(s.dev->smuLock);
    if (rc != 0 || r != kResultOk) {
        s.pm.errors++;
        if (s.pm.errors <= 8) phx_os_log(s.os, PHX_OS_LOG_ERROR, "smu13: msg 0x%x arg %u -> resp 0x%x", msg, arg, r);
        if (resp) *resp = r;
        if (after) *after = a;
        return false;
    }
    if (resp) *resp = r;
    if (after) *after = a;
    return true;
}

// TransferTableSmu2Dram(tableId): the PMFW writes the table into the driver table page, which is read through
// BAR0. The page must already be ours (pmTablePageOwned in the live code: the shell checked the layout).
static Status transfer(Smu &s, uint32_t tableId, void *out, uint32_t len) {
    if (!send(s, kMsgTransferTableSmu2Dram, tableId)) return Status::Faulted;
    const volatile uint32_t *src = reinterpret_cast<const volatile uint32_t *>(s.aper->fb + kSmuTableVramOff);
    uint8_t *dst = static_cast<uint8_t *>(out);
    // The destination is a caller's object -- SmuMetrics_t is 15 uint16_t fields and a few uint32_t ones. A store
    // through `uint32_t *` is not allowed to alias a uint16_t member under C++ strict aliasing, and Clang's TBAA
    // does exactly that: at -O2/-Os it deleted every uint16_t load in step() and wrote the zero from `Metrics m{}`
    // (live 6CDF4F65, __ZN3phx2ipL4stepERNS0_3SmuE: `xorl %eax, %eax; movq %rax, 0x64(%rbx)..`). Copying the
    // dword through a `uint8_t *` + memcpy is the C++17-blessed way to make bytes land in an object of any type.
    for (uint32_t i = 0; i < len / 4; i++) {
        const uint32_t w = src[i];
        __builtin_memcpy(dst + i * 4, &w, 4);
    }
    return Status::Ok;
}

// ---- the policy: the live pmPolicy's clock part, over phxpm --------------------------------------------------------
// HardMin <= SoftMax at every step: raising, the ceiling goes first; lowering, the floor.
static bool setRange(Smu &s, int lo, int hi) {
    const uint32_t ulo = static_cast<uint32_t>(lo > 0 ? lo : 0), uhi = static_cast<uint32_t>(hi > 0 ? hi : 0);
    const bool ok = (lo > s.pm.softMax && s.pm.softMax)
                        ? send(s, kMsgSetSoftMaxGfxClk, uhi) && send(s, kMsgSetHardMinGfxClk, ulo)
                        : send(s, kMsgSetHardMinGfxClk, ulo) && send(s, kMsgSetSoftMaxGfxClk, uhi);
    if (ok) { s.pm.hardMin = lo; s.pm.softMax = hi; }
    return ok;
}

// One tick of the clock policy. `busy` is GfxActivity in %, `gfxclk` the current GFX clock.
static void clockPolicy(Smu &s, int busy) {
    const int mode = s.cfg.mode;
    if (!s.pm.dpmMax) return;                       // clocks only inside the PMFW's own range
    if (mode != 1 && mode != 2) {                   // 0: the PMFW's own range again
        if (s.pm.modeApplied && setRange(s, s.pm.dpmMin, s.pm.dpmMax)) s.pm.modeApplied = 0;
        s.pm.cap = 0;
        return;
    }
    const phxpm::Range r = phxpm::clampRange(s.cfg.gfxMin, s.cfg.gfxMax, s.pm.dpmMin, s.pm.dpmMax);
    const int lo = r.lo, hi = r.hi;
    if (mode == 1) {
        // as Linux AUTO: set the range, re-assert it every ~10 s in case a GFX power-up reset it. The cadence is
        // in TICKS, so it must use the period the owner actually calls smu13Tick() at (tickMs), not periodMs:
        // the shell owns the timer and sets periodMs = 0 on purpose.
        const uint32_t period = static_cast<uint32_t>(s.cfg.tickMs > 50 ? s.cfg.tickMs : 50);
        const uint32_t every = static_cast<uint32_t>(10000 / period);
        if (s.pm.modeApplied != 1 || s.pm.hardMin != lo || s.pm.softMax != hi || (every && s.pm.ticks % every == 0))
            if (setRange(s, lo, hi)) s.pm.modeApplied = 1;
        s.pm.cap = 0;
        return;
    }
    // mode 2: an ondemand governor on the SoftMax (phx_smu_pm.h)
    const int want = phxpm::governorStep(s.pm.cap, busy, r, s.cfg.up, s.cfg.target, s.cfg.stepDown);
    if (s.pm.modeApplied != 2 || s.pm.hardMin != lo) {
        if (setRange(s, lo, want)) { s.pm.modeApplied = 2; s.pm.cap = want; }
    } else if (want != s.pm.softMax) {
        if (send(s, kMsgSetSoftMaxGfxClk, static_cast<uint32_t>(want))) {   // floor unchanged: one message
            s.pm.softMax = want;
            s.pm.cap = want;
        }
    }
}

// ---- clock gating: the live cgPolicy -----------------------------------------------------------------------------
static void rlcSafeMode(Smu &s, bool enter) {
    // the RLC lock is the Gfx11 block's leaf: taken here, held alone
    phx_os_mutex_lock(s.dev->rlcLock);
    phx_os_mmio_write(s.os, kRegRlcSafeMode, enter ? 0x3u : 0x1u);
    if (enter) for (uint32_t i = 0; i < 1000 && (phx_os_mmio_read(s.os, kRegRlcSafeMode) & 1); i++) phx_os_delay_us(s.os, 1);
    phx_os_mutex_unlock(s.dev->rlcLock);
}

static void cgPolicy(Smu &s) {
    // A parked GFX must not see raw GC MMIO (not even the 16-tick override read) and must not be re-programmed
    // from a powered-down read-back. The clock-range SMU policy and telemetry still run; the next tick after a
    // wake re-checks the override register and re-applies if the power cycle reset it.
    if (s.gfxParked) return;
    const bool want = s.cfg.cg == 1;
    if (want && s.cgOn && (++s.cgChecks & 15)) return;   // on: look at the override register every 16th tick
    if (want) {
        if (s.cgOn && phx_os_mmio_read(s.os, kCgRegs[0]) == kCgMgcgOverrideOn) return;
        if (!s.cgSaved) {
            for (int i = 0; i < 6; i++) s.cgOld[i] = phx_os_mmio_read(s.os, kCgRegs[i]);
            s.cgSaved = true;
        }
        rlcSafeMode(s, true);
        phx_os_mmio_write(s.os, kCgRegs[0], kCgMgcgOverrideOn);
        phx_os_mmio_write(s.os, kCgRegs[1], kCgCgcgCglsCtrlOn);
        phx_os_mmio_write(s.os, kCgRegs[2], kCgCgcgCglsCtrlOn);
        phx_os_mmio_write(s.os, kCgRegs[3], 0x00900100);                          // CP_RB_WPTR_POLL_CNTL
        phx_os_mmio_write(s.os, kCgRegs[4], phx_os_mmio_read(s.os, kCgRegs[4]) | 0x003c0000u);
        phx_os_mmio_write(s.os, kCgRegs[5], phx_os_mmio_read(s.os, kCgRegs[5]) | 0x2u);
        rlcSafeMode(s, false);
        s.cgOn = true;
        s.pm.cgState = 1;
        s.pm.cgApplies++;
        return;
    }
    if (s.cgOn) {
        rlcSafeMode(s, true);
        for (int i = 0; i < 6; i++) phx_os_mmio_write(s.os, kCgRegs[i], s.cgOld[i]);
        rlcSafeMode(s, false);
        s.cgOn = false;
        s.pm.cgState = 0;
    }
}

// SmuMetrics_t of smu13_driver_if_v13_0_4.h (DriverIf 8), byte for byte, as the live kext's PM patch states
// it (tools/upstream34_layout/smu_pm.py). Units as there: MHz, mW, centi-%, centi-C.
struct Metrics {
    uint16_t GfxclkFrequency, SocclkFrequency, VclkFrequency, DclkFrequency, MemclkFrequency, spare;
    uint16_t GfxActivity, UvdActivity;
    uint16_t Voltage[2], Current[2], Power[2];          /* [0] VDDCR_VDD, [1] VDDCR_SOC */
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
static_assert(__builtin_offsetof(Metrics, ApuPower) == 92, "ApuPower at 92");
static_assert(__builtin_offsetof(Metrics, AverageGfxclkFrequency) == 120, "averages at 120");
static_assert(__builtin_offsetof(Metrics, MetricsCounter) == 156, "MetricsCounter at 156");
// The two power-limit telemetry fields. Checked against AMD's smu13_driver_if_v13_0_4.h compiled on this host:
// ThrottlerStatus +84, CurrentSocketPower +86, StapmOpnLimit +88, StapmCurrentLimit +90. A struct that drifted
// would make debug.phx_pm_stapm_opn_mw report some other field's value, so the offsets are pinned here.
static_assert(__builtin_offsetof(Metrics, ThrottlerStatus) == 84, "ThrottlerStatus at 84");
static_assert(__builtin_offsetof(Metrics, CurrentSocketPower) == 86, "CurrentSocketPower at 86");
static_assert(__builtin_offsetof(Metrics, StapmOpnLimit) == 88, "StapmOpnLimit at 88");
static_assert(__builtin_offsetof(Metrics, StapmCurrentLimit) == 90, "StapmCurrentLimit at 90");
// Item 267: the read-only STT / power telemetry fields. Every offset is pinned against the DriverIf 8
// SmuMetrics_t layout (the same header the existing asserts above were cross-checked against): Vdd/Soc TDC/EDC at
// +100..+106, SkinTemp / DeviceState / CurTemp / FilterAlphaValue at +112..+118, AverageSocketPower at +136.
static_assert(__builtin_offsetof(Metrics, VddTdcValue) == 100, "VddTdcValue at 100");
static_assert(__builtin_offsetof(Metrics, SocTdcValue) == 102, "SocTdcValue at 102");
static_assert(__builtin_offsetof(Metrics, VddEdcValue) == 104, "VddEdcValue at 104");
static_assert(__builtin_offsetof(Metrics, SocEdcValue) == 106, "SocEdcValue at 106");
static_assert(__builtin_offsetof(Metrics, SkinTemp) == 112, "SkinTemp at 112");
static_assert(__builtin_offsetof(Metrics, DeviceState) == 114, "DeviceState at 114");
static_assert(__builtin_offsetof(Metrics, CurTemp) == 116, "CurTemp at 116");
static_assert(__builtin_offsetof(Metrics, FilterAlphaValue) == 118, "FilterAlphaValue at 118");
static_assert(__builtin_offsetof(Metrics, AverageSocketPower) == 136, "AverageSocketPower at 136");

// ---- setup: the live pmSetup() --------------------------------------------------------------------------------------
static bool setup(Smu &s) {
    if (s.dead) return false;
    // SMU 13.0.4 only (the live pmSetup's first gate): Phoenix 0x15bf / 0x15c8 and this 780M (0x1900). Raphael
    // 0x164e speaks SMU 13.0.5. 0 = the owner did not say; the DriverIf handshake below is then the gate.
    if (s.cfg.pciDeviceId && s.cfg.pciDeviceId != 0x15bf && s.cfg.pciDeviceId != 0x15c8 &&
        s.cfg.pciDeviceId != 0x1900) {
        s.pm.state = -1;
        s.dead = true;
        return false;
    }
    if (!s.os || !s.aper || !s.mcBase || kSmuTableVramOff + 4096 > s.aper->fbBytes) { s.pm.state = -2; s.dead = true; return false; }
    uint32_t ifv = 0, after = 0;
    if (!send(s, kMsgGetDriverIfVersion, 0, &ifv, &after) || after != kDriverIfVersion) {
        phx_os_log(s.os, PHX_OS_LOG_ERROR, "smu13: DriverIf resp 0x%x version %u, want %u: off", ifv, after, kDriverIfVersion);
        s.pm.state = -1; s.dead = true; return false;
    }
    volatile uint32_t *page = reinterpret_cast<volatile uint32_t *>(s.aper->fb + kSmuTableVramOff);
    uint32_t nonzero = 0;
    for (uint32_t i = 0; i < 1024; i++) nonzero |= page[i];
    const bool wasClear = nonzero == 0;
    s.pm.vramWasZero = wasClear ? 1 : 0;
    for (uint32_t i = 0; i < 1024; i++) page[i] = 0;
    phx::atomic_sfence();
    (void)page[0];
    phx_os_cache_maint(s.os, PHX_OS_CACHE_WC_DRAIN, nullptr, 0);   // hdpFlush()
    const uint64_t mc = s.mcBase + kSmuTableVramOff;
    if (!send(s, kMsgSetDriverDramAddrHigh, static_cast<uint32_t>(mc >> 32)) ||
        !send(s, kMsgSetDriverDramAddrLow, static_cast<uint32_t>(mc))) {
        s.pm.state = -3;
        if (++s.resets >= 5) s.dead = true;
        return false;
    }
    // the GFX range the PMFW allows (Linux smu_v13_0_4_set_fine_grain_gfx_freq_parameters). DpmClocks_t is an
    // array of 32-bit MHz entries: MinGfxClk at +296 and MaxGfxClk at +300 (tools/upstream34_layout/smu_pm.py:
    // "MinGfxClk at +296, MaxGfxClk at +300, 304 bytes in all"), not two uint16 at +296/+298: reading +298 as a
    // uint16 reads the high half of MinGfxClk (0 for every real clock), which leaves the range empty.
    static_assert(kDpmClocksBytes % 4 == 0, "DpmClocks_t is an array of 32-bit entries");
    uint32_t dpm[kDpmClocksBytes / 4];
    if (transfer(s, kTableDpmClocks, dpm, sizeof(dpm)) == Status::Ok) {
        const uint32_t lo = dpm[kDpmClocksMinGfxOff / 4], hi = dpm[kDpmClocksMinGfxOff / 4 + 1];
        if (lo >= 100 && hi <= 4000 && lo < hi) { s.pm.dpmMin = static_cast<int>(lo); s.pm.dpmMax = static_cast<int>(hi); }
    }
    phx_os_log(s.os, PHX_OS_LOG_INFO, "smu13: driver table at MC 0x%llx (page was %s), GFX DPM %d..%d MHz",
               static_cast<unsigned long long>(mc), wasClear ? "clear" : "dirty", s.pm.dpmMin, s.pm.dpmMax);
    (void)wasClear;
    s.ready = true;
    s.fails = 0;
    s.pm.state = 1;
    return true;
}

// ---- the step: the live pmStep() ------------------------------------------------------------------------------------
// One periodic call, the live pmStep().
static void step(Smu &s) {
    if (s.resync) {
        s.resync = false; s.ready = false; s.pm.modeApplied = 0; s.pm.cap = 0;
        s.pm.hardMin = s.pm.softMax = 0;
    }
    if (s.dead || (!s.ready && !setup(s))) return;
    Metrics m{};
    if (transfer(s, kTableSmuMetrics, &m, sizeof(m)) != Status::Ok) {
        // a busy PMFW answers 0xFC now and then; ten misses in a row: send the table address again, five such
        // resets: give up rather than keep the mailbox busy
        if (++s.fails >= 10) {
            s.ready = false;
            if (++s.resets >= 5) { s.pm.state = -4; s.dead = true; }
        }
        return;
    }
    s.fails = 0;
    s.pm.ticks++;
    s.pm.updates++;
    // what the live pmStep records for the sysctls (smu_pm.py:530-558, field for field)
    s.pm.gfxclk = m.GfxclkFrequency;
    s.pm.gfxclkAvg = m.AverageGfxclkFrequency;
    s.pm.busy = m.GfxActivity / 100;
    s.pm.busyAvg = m.AverageGfxActivity / 100;
    s.pm.fclkAvg = m.AverageFclkFrequency;
    s.pm.socclk = m.SocclkFrequency;
    s.pm.memclk = m.MemclkFrequency;
    s.pm.socketMw = m.CurrentSocketPower;
    s.pm.socketMwAvg = m.AverageSocketPower;
    s.pm.coreMwAvg = m.AverageCorePower;
    s.pm.apuMw = static_cast<int>(m.ApuPower);
    s.pm.vddMw = m.Power[0];
    s.pm.socMw = m.Power[1];
    s.pm.gfxTemp = m.GfxTemperature;
    s.pm.socTemp = m.SocTemperature;
    s.pm.throttler = m.ThrottlerStatus;
    s.pm.throttlerDiag.observe(m.ThrottlerStatus);
    // The SMU's own power limits, read back for the leveling feature's telemetry. Raw SmuMetrics_t values at the
    // verified offsets (+88 / +90, static_asserted below): no scaling. These are WATTS on this firmware, settled
    // on live hardware (PhxBringup 33E38673 read 54 / 50 for a 50 W limit); see PmState for the details and for
    // why the _mw suffix survives in the member and sysctl names.
    s.pm.stapmOpnMw = m.StapmOpnLimit;
    s.pm.stapmCurMw = m.StapmCurrentLimit;
    // Item 267: read-only SMU13 STT / power telemetry from the SAME Metrics transfer (no extra mailbox traffic).
    // Raw, unscaled: SkinTemp / CurTemp centi-C; DeviceState / FilterAlphaValue raw; AverageSocketPower mW (same
    // field as socketMwAvg); Vdd/Soc TDC/EDC raw (DriverIf 8 header unit mA).
    s.pm.skinTemp = m.SkinTemp;
    s.pm.deviceState = m.DeviceState;
    s.pm.curTemp = m.CurTemp;
    s.pm.filterAlpha = m.FilterAlphaValue;
    s.pm.avgSocketMw = m.AverageSocketPower;
    s.pm.vddTdc = m.VddTdcValue;
    s.pm.socTdc = m.SocTdcValue;
    s.pm.vddEdc = m.VddEdcValue;
    s.pm.socEdc = m.SocEdcValue;
    uint32_t c0 = 0;
    for (uint16_t r : m.AverageCoreC0Residency) c0 += r;
    s.pm.c0 = static_cast<int>(c0 / 8);
    clockPolicy(s, m.GfxActivity / 100);   // the live pmPolicy(m)
    cgPolicy(s);
    // Opt-in and default-off: with PmConfig::powerLimitMw == 0 this returns on its first load and touches no lock.
    powerLimitHoldTick(s);
}

// The periodic timer's entry (phx_os_timer_periodic): what the live pmTick did.
static void onTimer(void *arg) {
    Smu *s = static_cast<Smu *>(arg);
    if (s->cfg.periodMs > 0 && !s->sleeping) step(*s);
}

// ---- the Ops --------------------------------------------------------------------------------------------------------
static Status earlyInit(void *) { return Status::Ok; }

static Status hwInit(void *ctx) {
    Smu &s = *static_cast<Smu *>(ctx);
    // the mailbox answers (DriverIf 8), the table page is ours, the DPM range is known: telemetry can run
    if (!setup(s)) return Status::NotReady;
    // the periodic tick, through os_iface (the live thread_call_enter_delayed every phx_pm_ms)
    if (s.cfg.periodMs > 0 && !s.timer) {
        if (phx_os_timer_periodic(s.os, static_cast<uint32_t>(s.cfg.periodMs), onTimer, &s, &s.timer) != 0)
            return Status::Busy;
    }
    return Status::Ok;
}

static Status suspend(void *ctx) {
    Smu &s = *static_cast<Smu *>(ctx);
    s.sleeping = true;
    // the PMFW's own range again: nothing of ours is in force while asleep
    if (s.pm.modeApplied && setRange(s, s.pm.dpmMin, s.pm.dpmMax)) s.pm.modeApplied = 0;
    if (s.cgOn) { s.cfg.cg = 0; cgPolicy(s); }
    return Status::Ok;
}

static Status resume(void *ctx) {
    Smu &s = *static_cast<Smu *>(ctx);
    s.sleeping = false;
    s.resync = true;                 // the firmware may have lost the table address: set it again
    return Status::Ok;
}

static bool isIdle(void *ctx) { return static_cast<Smu *>(ctx)->pm.busy < 10; }

static Status softReset(void *ctx) {
    // a GFX reset puts the clocks back: re-assert whatever the mode asks for on the next tick
    static_cast<Smu *>(ctx)->pm.modeApplied = 0;
    return Status::Ok;
}

static Status hwFini(void *ctx) {
    Smu &s = *static_cast<Smu *>(ctx);
    if (s.timer) { phx_os_timer_periodic(s.os, 0, nullptr, nullptr, &s.timer); s.timer = nullptr; }
    s.sleeping = true;
    if (s.cgOn) { s.cfg.cg = 0; cgPolicy(s); }
    // the live stop(): only a block that came up and has a PMFW range to hand back sends anything
    if (s.ready && s.pm.modeApplied && s.pm.dpmMax) setRange(s, s.pm.dpmMin, s.pm.dpmMax);
    s.pm.modeApplied = 0;
    s.ready = false;
    return Status::Ok;
}

// ---- what the dependents ask for: PowerUpVcn / PowerDownVcn, through this block's dependency ------------------
// Vcn4::hw_init calls this (the live vcn_power.py's allow-list rows: msg 0x07 / 0x06, arg = inst << 16).
Status smuPowerVcn(void *ctx, bool up, uint32_t inst) {
    Smu *s = ctx ? static_cast<Smu *>(ctx) : &g;
    if (!s->ready && !s->dead && !setup(*s)) return Status::NotReady;
    return send(*s, up ? kMsgPowerUpVcn : kMsgPowerDownVcn, inst << 16) ? Status::Ok : Status::Faulted;
}

// ---- opt-in STAPM == sPPT == fPPT leveling -------------------------------------------------------------------------
// The gate is a PREPROCESSOR switch, not a runtime one: with it closed the transmit code below is not compiled at
// all, so the shipped kext carries neither the three message ids nor the strings the sequence logs. A runtime
// branch would leave that code (and a reviewer's doubt) in the binary even though it could never run.
#if PHX_POWER_LIMIT_OPCODES_VERIFIED
// The one place that can put the three messages on the wire. `reapply` marks the periodic hold: it must not clear
// or re-arm the hold itself, only report success/failure, so a failing firmware is disarmed exactly once.
static Status powerLimitApply(Smu &s, int mw, bool reapply) {
    if (s.dead || (!s.ready && !setup(s))) return Status::NotReady;
    // STAPM, then fPPT, then sPPT. send() takes the SMU leaf lock per message, which is the same discipline every
    // other message here follows. The first refusal aborts the rest of the sequence.
    const uint32_t arg = static_cast<uint32_t>(mw);
    const uint32_t seq[3] = {kMsgSetStapmLimit, kMsgSetFastLimit, kMsgSetSlowLimit};
    for (uint32_t i = 0; i < 3; i++) {
        s.pm.powerLimitWrites++;
        if (!send(s, seq[i], arg)) {
            // Fail closed: one error, the re-apply is disarmed so a broken firmware is never retried in a loop,
            // and the applied value drops to 0 (nothing is in force). No retry here.
            s.pm.powerLimitErrors++;
            s.pm.powerLimitAppliedMw = 0;
            s.pm.powerLimitHoldArmed = 0;
            phx_os_log(s.os, PHX_OS_LOG_ERROR,
                       "smu13: power limit %d mW refused at msg 0x%x: leveling off", mw, seq[i]);
            return Status::Faulted;
        }
    }
    s.pm.powerLimitAppliedMw = mw;
    s.plAppliedTick = s.pm.ticks;
    if (!reapply) s.pm.powerLimitHoldArmed = s.cfg.powerLimitHold ? 1 : 0;
    return Status::Ok;
}
#endif

// Bounds first, then the verification gate, then the mailbox. Nothing is written for 0, for an out-of-range value,
// or while the gate is closed -- the default path sends nothing at all.
Status smu13SetPowerLimit(int mw) {
    Smu &s = g;
    if (mw == 0) {
        // Disable: stop applying, leave whatever the firmware currently holds alone (no restore message).
        s.cfg.powerLimitMw = 0;
        s.plAppliedTick = 0;
        s.pm.powerLimitHoldArmed = 0;
        return Status::Ok;
    }
    // A value the PMFW could not be asked for is refused here, before any lock or mailbox access. The shell
    // turns BadArgument into EINVAL; EAGAIN would spin XNU's sysctl_root() forever.
    if (mw < kPowerLimitMinMw || mw > kPowerLimitMaxMw) {
        s.pm.powerLimitErrors++;
        return Status::BadArgument;
    }
#if PHX_POWER_LIMIT_OPCODES_VERIFIED
    const Status st = powerLimitApply(s, mw, false);
    if (st == Status::Ok) {
        s.cfg.powerLimitMw = mw;
        phx_os_log(s.os, PHX_OS_LOG_INFO, "smu13: STAPM/fPPT/sPPT set to %d mW (hold %d)",
                   mw, s.cfg.powerLimitHold);
    }
    return st;
#else
    // The ids are not verified for this IP (see the table above): refuse without transmitting, and without
    // counting an error -- nothing was attempted against the firmware.
    (void)s;
    return Status::Unsupported;
#endif
}

// The hold re-apply, driven from the block's own step(). Returns immediately when leveling is off (the default),
// so the default path costs one load and no lock. Re-applies at most every ~2 s and never after a failure:
// powerLimitApply() disarms the hold on the first non-OK response.
static void powerLimitHoldTick(Smu &s) {
#if PHX_POWER_LIMIT_OPCODES_VERIFIED
    if (s.cfg.powerLimitMw == 0 || !s.cfg.powerLimitHold || s.dead || s.sleeping) return;
    if (!s.pm.powerLimitHoldArmed) return;
    const uint32_t period = static_cast<uint32_t>(s.cfg.tickMs > 50 ? s.cfg.tickMs : 50);
    const uint32_t every = period ? (2000u / period) : 0;
    if (every && s.pm.ticks - s.plAppliedTick < every) return;
    // Re-send the same three messages; a refusal disarms the hold inside powerLimitApply().
    (void)powerLimitApply(s, s.cfg.powerLimitMw, true);
#else
    // Gate closed: nothing was ever applied, so the hold can never be armed and there is nothing to re-apply.
    (void)s;
#endif
}

// The block's state and the shell's view of the device.
void smu13Bind(Device *dev, phx_os_ctx *os, const sched::Aperture *aperture, uint64_t mcBase, const PmConfig &cfg, void **ctxOut) {
    g = Smu{};
    g.dev = dev; g.os = os;
    g.aper = static_cast<const sched::Aperture *>(aperture);
    g.mcBase = mcBase;
    g.cfg = cfg;
    if (ctxOut) *ctxOut = &g;
}

// The PM state as the sysctls show it (debug.phx_pm_*).
const PmState &smu13State() { return g.pm; }
PmConfig &smu13Config() { return g.cfg; }
void smu13SetGfxParked(bool parked) { g.gfxParked = parked; }

Status smu13Tick() {
    Smu &s = g;
    // No `!s.ready` here: step() itself retries setup() when the SMU is not up yet. The live pmStep() does exactly
    // this when ready == false && !dead, so a tick after adoptQueue can bring the PM telemetry up lazily even if
    // hwInitAll() could not complete synchronously (setPowerState/suspend still gate the tick).
    if (!s.dev || s.dead || s.sleeping) return Status::NotReady;
    step(s);
    return Status::Ok;
}

Ops smu13Ops() {
    Ops o{};
    o.early_init = earlyInit; o.hw_init = hwInit; o.suspend = suspend; o.resume = resume;
    o.is_idle = isIdle; o.soft_reset = softReset; o.hw_fini = hwFini;
    return o;
}

} // namespace phx::ip
} // namespace phx
