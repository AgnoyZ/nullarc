#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 opt-in: SMU 13.0.4 power-management telemetry and GFX clock policy (upstream PR #14, composed on the
UMA-staged driver).

Nothing here edits the baseline. `candidate_driver()` is a deterministic transform of the *already staged*
PhxBringup.cpp (the output of build34_uma_stage.stage_driver() without this flag); every anchor must match exactly
once or it refuses. `candidate_abi()` does the same for the staged PhxNativeABI.h. It never builds, installs or loads a
kext and touches no hardware.

What it adds (all behind debug.phx_pm_*, none of it changes hardware until a sysctl asks):
  - telemetry: every phx_pm_ms the SMU copies its metrics table (SmuMetrics_t) into one VRAM page and the values are
    published as sysctls (GFX clock and load, package / core / APU power, temperature, throttler). phx_pm_ms = 0 is off.
  - clock policy: phx_pm_mode 0 (default) leaves the PMFW alone, 1 auto range, 2 kext governor (src/amd/phx_smu_pm.h).
    The floor is always the PMFW's own minimum (a HardMin above it cut the power on battery upstream).
  - clock gating: phx_pm_cg, OFF by default here (upstream has it on). It rewrites six GFX registers inside RLC safe
    mode, a path this driver shares with the hang watchdog, so on this fork it is a separate explicit opt-in.

Differences from the upstream PR, each deliberate for this driver:
  - additive only: PHX_KEXT_BUILD stays 34 and the build34 identity is untouched; gpuRetired(), retireQueueLocked()
    and the queue retirement are not touched at all (upstream's branch carried an older lock-free gpuRetired()).
  - smuLock: every SMU message still goes through smuMessage(), which holds smuLock for the whole exchange. The PM
    tick therefore cannot interleave with doDbgSmu(), PowerUpVcn / PowerDownVcn (--with-vcn-power) or bringup5.sh's
    own messages; the module adds no second lock and no register access outside that path.
  - rlcLock: killWaves() (the hang watchdog) and cgPolicy() (the PM tick) both enter RLC safe mode, which is one state
    for the whole GFX block; rlcLock serializes them from enter to exit. killWaves keeps its exact instruction sequence.
  - the table page: 0x1200000 (18 MiB), one page between the PSP ring/cmd/fence (17 MiB + 36 KiB) and the TMR (20 MiB).
    pspRing() refuses a ring that would cover it, and pmSetup() refuses to start if the page lies inside a live ring,
    so neither side can be the one that finds the overlap second.
  - stop(): the timer is stopped before anything it uses is released, and the range the kext set is handed back.
"""
import hashlib

DRIVER = 'src/phxbringup/PhxBringup.cpp'
ABI = 'src/phxbringup/PhxNativeABI.h'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def _once(source, old, new, what):
    if source.count(old) != 1:
        raise ValueError('SMU PM anchor drift: ' + what)
    return source.replace(old, new, 1)


# ---- PhxNativeABI.h -------------------------------------------------------------------------------------------
ABI_ANCHOR = '#define PHX_PPSMC_SetHardMinFclkByFreq 0x23u\n'
ABI_INSERT = ABI_ANCHOR + '''/* driver table (smu_v13_0_set_driver_table_location / smu_cmn_update_table) */
#define PHX_PPSMC_SetDriverDramAddrHigh 0x0Du
#define PHX_PPSMC_SetDriverDramAddrLow  0x0Eu
#define PHX_PPSMC_TransferTableSmu2Dram 0x0Fu
#define PHX_PPSMC_Result_OK             0x01u
#define PHX_SMU13_0_4_DRIVER_IF_VERSION 8u     /* SMU13_0_4_DRIVER_IF_VERSION, smu13_driver_if_v13_0_4.h */
#define PHX_SMU_TABLE_DPMCLOCKS   4u
#define PHX_SMU_TABLE_SMU_METRICS 7u
/* One VRAM page the SMU writes its tables into (Linux keeps the driver table in VRAM too). 18 MiB: between the PSP
 * ring/cmd/fence (17 MiB + 36 KiB) and the TMR (20 MiB), inside the region the bring-up already owns. */
#define PHX_VRAM_SMU_TABLE_OFF 0x1200000ull

/* SmuMetrics_t of smu13_driver_if_v13_0_4.h (DriverIf 8), byte for byte. Units as there: MHz, mW, centi-%, centi-C. */
struct phx_smu13_0_4_metrics {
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
/* DpmClocks_t: only the GFX range is read (MinGfxClk at +296, MaxGfxClk at +300, 304 bytes in all). */
#define PHX_SMU_DPMCLOCKS_SIZE        304u
#define PHX_SMU_DPMCLOCKS_MINGFX_OFF  296u
#ifdef __cplusplus
static_assert(sizeof(phx_smu13_0_4_metrics) == 160, "SmuMetrics_t is 160 bytes");
static_assert(__builtin_offsetof(phx_smu13_0_4_metrics, ApuPower) == 92, "ApuPower at 92");
static_assert(__builtin_offsetof(phx_smu13_0_4_metrics, AverageGfxclkFrequency) == 120, "averages at 120");
static_assert(__builtin_offsetof(phx_smu13_0_4_metrics, MetricsCounter) == 156, "MetricsCounter at 156");
#endif
'''


def candidate_abi(source):
    """PhxNativeABI.h (plain, or staged with --with-vcn-power) plus the SMU 13.0.4 table/metrics definitions.

    The insert repeats its own anchor, so "the anchor matches once" cannot by itself tell a staged header from a plain
    one: a header that already carries the block is refused rather than given a second copy."""
    text = source.decode()
    if '#define PHX_VRAM_SMU_TABLE_OFF' in text:
        raise ValueError('SMU PM anchor drift: PPSMC message id block already carries the SMU table definitions')
    return _once(text, ABI_ANCHOR, ABI_INSERT, 'PPSMC message id block').encode()


# ---- PhxBringup.cpp: sysctls and state -----------------------------------------------------------------------
SYSCTL_ANCHOR = '''// GC 11.0.1 registers (segment 0 base 0x1260, segment 1 base 0xa000)
static constexpr uint32_t kRegSqCmd = 0x1260 + 0x111b, kRegRlcSafeMode = 0xa000 + 0x0980;
'''
SYSCTL_INSERT = '''// debug.phx_pm_*: SMU 13.0.4 power management. Every phx_pm_ms the SMU copies its metrics table (SmuMetrics_t) into
// one VRAM page (Linux smu_cmn_update_table) and the values below are refreshed. phx_pm_mode picks the GFX clock policy:
// 0 = leave the PMFW defaults (telemetry only), 1 = auto (Linux AMD_DPM_FORCED_LEVEL_AUTO: HardMin = min, SoftMax = max,
// the PMFW scales inside), 2 = governor (the kext moves SoftMax with the GFX load, for PMFWs that do not scale on their
// own). phx_pm_gfx_max lowers the ceiling (MHz, 0 = the PMFW's DPM table). The floor is always the PMFW's own minimum:
// a HardMin above it keeps the PMFW from pulling GFXCLK down when the package reaches its PPT/TDC limits, and on battery
// the EC then cut the power (ACEMAGIC RX16, 2026-11-12: twice, HardMin 2600 under GPU load, ThrottlerStatus
// FPPT|SPPT|TDC_VDD, package peaks ~60 W; the same load with the PMFW's own choice ran through).
static int gPmMs = 250;
static int gPmMode = 0;
static int gPmGfxMax = 0;
static int gPmUp = 70;          // governor: GFX busy % that goes straight to the top of the range
static int gPmTarget = 50;      // governor: busy % a lower cap is sized for (cap = cap * busy / target)
static int gPmStepDown = 300;   // governor: MHz the cap may fall per tick
// debug.phx_pm_cg: GFX clock gating as Linux sets it on GC 11.0.1 (gfx_v11_0_update_gfx_clock_gating): medium grain
// (RLC_CGTT_MGCG_OVERRIDE) and coarse grain + light sleep (RLC_CGCG_CGLS_CTRL and _3D), the CP's WPTR poll and GUI idle
// interrupts CGCG waits on, and SDMA0's CGCG, inside RLC safe mode. The bring-up leaves every override set, so the GFX
// clocks never stop. Checked every 16th PM tick and set again if a GPU re-init cleared it; 0 restores the old values.
// 0 here by default (upstream: on): it rewrites six GFX registers through the RLC safe-mode path the hang watchdog
// shares, so on this driver it is its own explicit opt-in, separate from telemetry and the clock policy.
static int gPmCg = 0;
static struct {
    int state;                  // 0 not started, 1 running, -1 not SMU 13.0.4, -2 no VRAM window, -3 driver table refused, -4 gave up
    int dpmMin, dpmMax;         // the PMFW's GFX range (DpmClocks_t MinGfxClk / MaxGfxClk)
    int gfxclk, gfxclkAvg, busy, busyAvg, fclkAvg, socclk, memclk;
    int socketMw, socketMwAvg, coreMwAvg, apuMw, vddMw, socMw;
    int gfxTemp, socTemp, throttler, c0;
    int hardMin, softMax;       // what the kext last sent (0 = nothing)
    int updates, errors, vramWasZero;
    int cgState, cgApplies;     // GFX clock gating: 1 on, 0 off; times it was (re)applied
} gPm;
SYSCTL_INT(_debug, OID_AUTO, phx_pm_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmMs, 0, "SMU metrics period, ms (0 off)");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_mode, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmMode, 0,
           "GFX clock policy: 0 PMFW defaults, 1 auto range, 2 kext governor");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_gfx_max, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmGfxMax, 0, "GFX ceiling, MHz (0 DPM table)");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_up, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmUp, 0, "governor: busy % that jumps to max");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_target, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmTarget, 0, "governor: busy % to size the cap for");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_step_down, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmStepDown, 0, "governor: MHz down per tick");
#define PHX_PM_RO(name, field, desc) \\
    SYSCTL_INT(_debug, OID_AUTO, name, CTLFLAG_RD | CTLFLAG_LOCKED, &gPm.field, 0, desc)
PHX_PM_RO(phx_pm_state, state, "1 running, 0 not started, <0 off (see PhxBringup log)");
PHX_PM_RO(phx_pm_dpm_min, dpmMin, "PMFW GFX minimum, MHz");
PHX_PM_RO(phx_pm_dpm_max, dpmMax, "PMFW GFX maximum, MHz");
PHX_PM_RO(phx_pm_gfxclk, gfxclk, "GFX clock, MHz");
PHX_PM_RO(phx_pm_gfxclk_avg, gfxclkAvg, "GFX clock, filtered, MHz");
PHX_PM_RO(phx_pm_busy, busy, "GFX activity, %");
PHX_PM_RO(phx_pm_busy_avg, busyAvg, "GFX activity, filtered, %");
PHX_PM_RO(phx_pm_fclk_avg, fclkAvg, "fabric clock, filtered, MHz");
PHX_PM_RO(phx_pm_socclk, socclk, "SoC clock, MHz");
PHX_PM_RO(phx_pm_memclk, memclk, "memory clock, MHz");
PHX_PM_RO(phx_pm_socket_mw, socketMw, "package power, mW");
PHX_PM_RO(phx_pm_socket_mw_avg, socketMwAvg, "package power, filtered, mW");
PHX_PM_RO(phx_pm_core_mw_avg, coreMwAvg, "CPU cores power, filtered, mW");
PHX_PM_RO(phx_pm_apu_mw, apuMw, "APU power, mW");
PHX_PM_RO(phx_pm_vdd_mw, vddMw, "VDDCR_VDD rail power, mW");
PHX_PM_RO(phx_pm_soc_mw, socMw, "VDDCR_SOC rail power, mW");
PHX_PM_RO(phx_pm_gfx_temp, gfxTemp, "GFX temperature, centi-C");
PHX_PM_RO(phx_pm_soc_temp, socTemp, "SoC temperature, centi-C");
PHX_PM_RO(phx_pm_throttler, throttler, "ThrottlerStatus bits");
PHX_PM_RO(phx_pm_c0, c0, "mean AverageCoreC0Residency of the 8 cores (PMFW units)");
PHX_PM_RO(phx_pm_hardmin, hardMin, "GFX HardMin last sent, MHz");
PHX_PM_RO(phx_pm_softmax, softMax, "GFX SoftMax last sent, MHz");
PHX_PM_RO(phx_pm_updates, updates, "metrics tables read");
PHX_PM_RO(phx_pm_errors, errors, "SMU messages that failed");
PHX_PM_RO(phx_pm_vram_was_zero, vramWasZero, "the table page was clear before first use");
PHX_PM_RO(phx_pm_cg_state, cgState, "GFX clock gating: 1 on, 0 off");
PHX_PM_RO(phx_pm_cg_applies, cgApplies, "times GFX clock gating was (re)applied");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_cg, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmCg, 0, "GFX clock gating (MGCG + CGCG/CGLS): 1 on, 0 off");
static struct sysctl_oid *const kPmOids[] = {
    &sysctl__debug_phx_pm_ms, &sysctl__debug_phx_pm_mode, &sysctl__debug_phx_pm_gfx_max,
    &sysctl__debug_phx_pm_up, &sysctl__debug_phx_pm_target, &sysctl__debug_phx_pm_step_down,
    &sysctl__debug_phx_pm_state, &sysctl__debug_phx_pm_dpm_min, &sysctl__debug_phx_pm_dpm_max,
    &sysctl__debug_phx_pm_gfxclk, &sysctl__debug_phx_pm_gfxclk_avg, &sysctl__debug_phx_pm_busy,
    &sysctl__debug_phx_pm_busy_avg, &sysctl__debug_phx_pm_fclk_avg, &sysctl__debug_phx_pm_socclk,
    &sysctl__debug_phx_pm_memclk, &sysctl__debug_phx_pm_socket_mw, &sysctl__debug_phx_pm_socket_mw_avg,
    &sysctl__debug_phx_pm_core_mw_avg, &sysctl__debug_phx_pm_apu_mw, &sysctl__debug_phx_pm_vdd_mw,
    &sysctl__debug_phx_pm_soc_mw, &sysctl__debug_phx_pm_gfx_temp, &sysctl__debug_phx_pm_soc_temp,
    &sysctl__debug_phx_pm_throttler, &sysctl__debug_phx_pm_c0, &sysctl__debug_phx_pm_hardmin,
    &sysctl__debug_phx_pm_softmax, &sysctl__debug_phx_pm_updates, &sysctl__debug_phx_pm_errors,
    &sysctl__debug_phx_pm_vram_was_zero, &sysctl__debug_phx_pm_cg_state, &sysctl__debug_phx_pm_cg_applies,
    &sysctl__debug_phx_pm_cg,
};
''' + SYSCTL_ANCHOR

# ---- includes: phx_smu_pm.h sits in src/amd, next to phx_topology.h ------------------------------------------
INCLUDE_ANCHOR = '#include "PhxNativeABI.h"\n#include "PhxUmaPool.h"\n'
INCLUDE_INSERT = '#include "PhxNativeABI.h"\n#include "../amd/phx_smu_pm.h"\n#include "PhxUmaPool.h"\n'

# ---- class members -------------------------------------------------------------------------------------------
MEMBERS_ANCHOR = '    IOLock *gpuLock{nullptr};\n'
MEMBERS_INSERT = '''    IOLock *gpuLock{nullptr};
    // RLC safe mode is one state for the whole GFX block: the hang watchdog (killWaves) and the PM tick (cgPolicy) run
    // on separate thread calls, so entering and leaving it is serialized.
    IOLock *rlcLock{nullptr};
    void rlcSafeMode(bool enter) const;
    bool cgOn{false}, cgSaved{false};
    uint32_t cgOld[6]{};
    uint32_t cgChecks{0};
    void cgPolicy();
'''
PM_MEMBERS_ANCHOR = '    bool debug{false};\n    bool smuUsed{false};\n'
PM_MEMBERS_INSERT = '''    // SMU 13.0.4 power management (debug.phx_pm_*): metrics telemetry and the GFX clock policy, on their own timer
    thread_call_t pmCall{nullptr};
    volatile bool pmStop{false}, pmResync{false};
    bool pmReady{false}, pmDead{false};
    uint16_t pciDeviceId{0};
    uint32_t pmFails{0}, pmResets{0}, pmTicks{0};
    int pmModeApplied{0}, pmCap{0};
    static void pmTick(thread_call_param_t self, thread_call_param_t);
    void pmStep();
    bool pmSetup();
    IOReturn pmTransfer(uint32_t tableId, void *out, uint32_t len);
    bool pmSend(uint32_t msg, uint32_t arg);
    bool pmSetRange(int lo, int hi);
    void pmPolicy(const phx_smu13_0_4_metrics &m);
    bool debug{false};
    bool smuUsed{false};
'''

# ---- start(): the PCI device id, the lock, the timer --------------------------------------------------------
PCIID_ANCHOR = '        uint16_t d = pci->configRead16(2);\n'
PCIID_INSERT = '        uint16_t d = pci->configRead16(2);\n        pciDeviceId = d;\n'

LOCK_ANCHOR = '    smuLock = IOLockAlloc();\n    gpuLock = IOLockAlloc();\n'
LOCK_INSERT = '    smuLock = IOLockAlloc();\n    gpuLock = IOLockAlloc();\n    rlcLock = IOLockAlloc();\n'

TIMER_ANCHOR = '''        thread_call_enter_delayed(hangCall, d);
    }
    registerService();
    return true;
'''
TIMER_INSERT = '''        thread_call_enter_delayed(hangCall, d);
    }
    // power management starts 15 s in: telemetry only unless debug.phx_pm_mode asks for more
    pmCall = thread_call_allocate(pmTick, this);
    if (pmCall) {
        uint64_t d;
        clock_interval_to_deadline(15000, kMillisecondScale, &d);
        thread_call_enter_delayed(pmCall, d);
    }
    registerService();
    return true;
'''

# ---- stop(): the timer first, then the range is handed back, then the sysctls and the lock ----------------
STOP_TIMER_ANCHOR = '''        thread_call_free(hangCall);
        hangCall = nullptr;
    }
'''
STOP_TIMER_INSERT = '''        thread_call_free(hangCall);
        hangCall = nullptr;
    }
    if (pmCall) {
        pmStop = true;
        thread_call_cancel_wait(pmCall);
        thread_call_free(pmCall);
        pmCall = nullptr;
        // hand the PMFW its own range back (through smuMessage, under smuLock; smuLock and mmio are still ours here)
        if (pmReady && pmModeApplied && gPm.dpmMax)
            pmSetRange(gPm.dpmMin, gPm.dpmMax);
    }
'''

SYSCTL_UNREGISTER_ANCHOR = '        gSysctlUp = 0;\n    }\n'
SYSCTL_UNREGISTER_INSERT = '''        for (struct sysctl_oid *o : kPmOids)
            sysctl_unregister_oid(o);
''' + SYSCTL_UNREGISTER_ANCHOR

LOCK_FREE_ANCHOR = '''    if (gpuLock) {
        IOLockFree(gpuLock);
        gpuLock = nullptr;
    }
'''
LOCK_FREE_INSERT = '''    if (gpuLock) {
        IOLockFree(gpuLock);
        gpuLock = nullptr;
    }
    if (rlcLock) {
        IOLockFree(rlcLock);
        rlcLock = nullptr;
    }
'''

# ---- sleep / wake: the SMU may have lost the driver table address -------------------------------------------
SLEEP_ANCHOR = '''        IOLog("PhxBringup: powerStateDidChange from sleep (state 1)\\n");
        isSleeping = false;
'''
SLEEP_INSERT = '''        IOLog("PhxBringup: powerStateDidChange from sleep (state 1)\\n");
        pmResync = true;          // the SMU may have lost the driver table address and our limits
        isSleeping = false;
'''

# ---- killWaves(): the same instruction sequence, through the shared rlcLock -------------------------------
KILLWAVES_ANCHOR = '''void PhxBringup::killWaves(uint32_t vmid, bool all) {
    wreg(kRegRlcSafeMode, 0x3);                        // CMD | MESSAGE 1: enter
    for (int i = 0; i < 1000 && (rreg(kRegRlcSafeMode) & 1); i++)
        IODelay(1);
    wreg(kRegSqCmd, 0x13u | (all ? 0u : (0x80u | (vmid & 0xfu) << 28)));
    wreg(kRegRlcSafeMode, 0x1);                        // CMD, MESSAGE 0: exit
    OSIncrementAtomic(&gHangKills);
}
'''
KILLWAVES_INSERT = '''// gfx_v11_0_set_safe_mode / gfx_v11_0_unset_safe_mode; rlcLock is held from enter to exit
void PhxBringup::rlcSafeMode(bool enter) const {
    if (enter) {
        if (rlcLock)
            IOLockLock(rlcLock);
        wreg(kRegRlcSafeMode, 0x3);                    // CMD | MESSAGE 1: enter
        for (int i = 0; i < 1000 && (rreg(kRegRlcSafeMode) & 1); i++)
            IODelay(1);
    } else {
        wreg(kRegRlcSafeMode, 0x1);                    // CMD, MESSAGE 0: exit
        if (rlcLock)
            IOLockUnlock(rlcLock);
    }
}

void PhxBringup::killWaves(uint32_t vmid, bool all) {
    rlcSafeMode(true);
    wreg(kRegSqCmd, 0x13u | (all ? 0u : (0x80u | (vmid & 0xfu) << 28)));
    rlcSafeMode(false);
    OSIncrementAtomic(&gHangKills);
}
'''

# ---- pspRing(): a ring may not cover the table page ---------------------------------------------------------
PSP_ANCHOR = '''                   PHX_VRAM_FWBUF_OFF + PHX_VRAM_FWBUF_SIZE > fbAperLen) {
            r = kIOReturnBadArgument;        // ring+cmd+fence must sit below the TMR; fw_buf must fit the aperture
'''
PSP_INSERT = '''                   PHX_VRAM_FWBUF_OFF + PHX_VRAM_FWBUF_SIZE > fbAperLen ||
                   (carveOffset <= PHX_VRAM_SMU_TABLE_OFF &&
                    PHX_VRAM_SMU_TABLE_OFF < carveOffset + PHX_PSP_FENCE_REL + 0x1000)) {
            // ring+cmd+fence must sit below the TMR and clear of the SMU table page; fw_buf must fit the aperture
            r = kIOReturnBadArgument;
'''

# ---- the PM code itself, right before claimSession() --------------------------------------------------------
PM_ANCHOR = 'bool PhxBringup::claimSession() { return OSCompareAndSwap(0, 1, &sessionOpen); }\n'
PM_INSERT = '''// ---- power management (SMU 13.0.4) ----------------------------------------------------------------------------
// The sequence of Linux smu_v13_0_4_ppt.c / smu_v13_0.c: the driver table's MC address goes to the SMU once
// (SetDriverDramAddrHigh/Low), then TransferTableSmu2Dram(table id) has the PMFW write a table there. The table page is
// VRAM (the UMA carve-out); the CPU reads it through BAR0, like the PSP fence.
// Every message goes through smuMessage(), which holds smuLock for the whole exchange: this cannot interleave with
// doDbgSmu(), PowerUpVcn / PowerDownVcn or the bring-up's own messages.

bool PhxBringup::pmSend(uint32_t msg, uint32_t arg) {
    uint32_t resp = 0, after = 0;
    if (smuMessage(msg, arg, &resp, &after) == kIOReturnSuccess && resp == PHX_PPSMC_Result_OK)
        return true;
    gPm.errors++;
    if (gPm.errors <= 8)
        IOLog("PhxBringup: pm: SMU msg 0x%x arg %u -> resp 0x%x\\n", msg, arg, resp);
    return false;
}

IOReturn PhxBringup::pmTransfer(uint32_t tableId, void *out, uint32_t len) {
    if (!pmSend(PHX_PPSMC_TransferTableSmu2Dram, tableId))
        return kIOReturnError;
    volatile const uint32_t *src =
        reinterpret_cast<volatile const uint32_t *>(fbAper->getVirtualAddress() + PHX_VRAM_SMU_TABLE_OFF);
    uint32_t *dst = static_cast<uint32_t *>(out);
    for (uint32_t i = 0; i < len / 4; i++)
        dst[i] = src[i];
    return kIOReturnSuccess;
}

// True when the table page lies inside a VRAM region something else on this driver owns. pspRing() already refuses a
// ring that would cover the page, but it can run at any time (bringup5.sh, phxctl), so the check is made again here
// before the page is first cleared: whichever side runs second is the one that finds the overlap. The fixed regions
// (console framebuffer, TMR, fw_buf, the MES rings, VCN, the high-UMA pool) are all clear of 0x1200000 by the layout
// (tools/upstream34_layout/smu_pm.py keeps the table and tests/test_build34_smu_pm.py proves it); the one movable
// region is the PSP ring, so that is what is checked.
static bool pmTablePageOwned(uint64_t ringOff) {
    if (!ringOff)
        return false;   // no ring exists
    const uint64_t page = PHX_VRAM_SMU_TABLE_OFF, pageEnd = page + 4096 - 1;
    const uint64_t ringEnd = ringOff + PHX_PSP_FENCE_REL + 0x1000 - 1;   // ring + cmd buffer + fence, as pspRing() lays them out
    return page <= ringEnd && ringOff <= pageEnd;
}

bool PhxBringup::pmSetup() {
    // SMU 13.0.4 only: Phoenix 0x15bf / 0x15c8 and this 780M (0x1900). Raphael (0x164e) speaks SMU 13.0.5.
    if (pciDeviceId != 0x15bf && pciDeviceId != 0x15c8 && pciDeviceId != 0x1900) {
        gPm.state = -1;
        pmDead = true;
        return false;
    }
    if (!mmio || !fbAper || !fbMcBase || PHX_VRAM_SMU_TABLE_OFF + 4096 > fbAperLen) {
        gPm.state = -2;
        pmDead = true;
        return false;
    }
    // the page lies inside a region something else owns (a ring created after this started, ...): stay off
    if (pmTablePageOwned(ringOff)) {
        IOLog("PhxBringup: pm: SMU table page 0x%llx is inside an owned VRAM region (ring at 0x%llx): telemetry off\\n",
              (unsigned long long)PHX_VRAM_SMU_TABLE_OFF, (unsigned long long)ringOff);
        gPm.state = -2;
        pmDead = true;
        return false;
    }
    uint32_t ifv = 0, after = 0;
    if (smuMessage(PHX_PPSMC_GetDriverIfVersion, 0, &ifv, &after) != kIOReturnSuccess || ifv != PHX_PPSMC_Result_OK ||
        after != PHX_SMU13_0_4_DRIVER_IF_VERSION) {
        IOLog("PhxBringup: pm: DriverIf resp 0x%x version %u, want %u: off\\n", ifv, after,
              PHX_SMU13_0_4_DRIVER_IF_VERSION);
        gPm.state = -1;
        pmDead = true;
        return false;
    }
    volatile uint32_t *page =
        reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + PHX_VRAM_SMU_TABLE_OFF);
    uint32_t nonzero = 0;
    for (uint32_t i = 0; i < 1024; i++)
        nonzero |= page[i];
    gPm.vramWasZero = nonzero == 0;
    for (uint32_t i = 0; i < 1024; i++)
        page[i] = 0;
    __asm__ __volatile__("sfence" ::: "memory");
    (void)page[0];
    hdpFlush();
    const uint64_t mc = fbMcBase + PHX_VRAM_SMU_TABLE_OFF;
    if (!pmSend(PHX_PPSMC_SetDriverDramAddrHigh, static_cast<uint32_t>(mc >> 32)) ||
        !pmSend(PHX_PPSMC_SetDriverDramAddrLow, static_cast<uint32_t>(mc))) {
        gPm.state = -3;
        if (++pmResets >= 5)
            pmDead = true;
        return false;
    }
    // the GFX range the PMFW allows (Linux smu_v13_0_4_set_fine_grain_gfx_freq_parameters)
    uint32_t dpm[PHX_SMU_DPMCLOCKS_SIZE / 4];
    if (pmTransfer(PHX_SMU_TABLE_DPMCLOCKS, dpm, sizeof(dpm)) == kIOReturnSuccess) {
        uint32_t lo = dpm[PHX_SMU_DPMCLOCKS_MINGFX_OFF / 4], hi = dpm[PHX_SMU_DPMCLOCKS_MINGFX_OFF / 4 + 1];
        if (lo >= 100 && hi <= 4000 && lo < hi) {
            gPm.dpmMin = static_cast<int>(lo);
            gPm.dpmMax = static_cast<int>(hi);
        }
    }
    IOLog("PhxBringup: pm: driver table at MC 0x%llx (page was %s), GFX DPM %d..%d MHz\\n",
          (unsigned long long)mc, gPm.vramWasZero ? "clear" : "dirty", gPm.dpmMin, gPm.dpmMax);
    pmReady = true;
    pmFails = 0;
    gPm.state = 1;
    return true;
}

// HardMin <= SoftMax at every step: raising, the ceiling goes first; lowering, the floor.
// lo and hi are MHz inside the PMFW's own range (phxpm::clampRange, dpmMin >= 100), so never negative
bool PhxBringup::pmSetRange(int lo, int hi) {
    const uint32_t ulo = static_cast<uint32_t>(lo > 0 ? lo : 0), uhi = static_cast<uint32_t>(hi > 0 ? hi : 0);
    bool ok;
    if (lo > gPm.softMax && gPm.softMax)
        ok = pmSend(PHX_PPSMC_SetSoftMaxGfxClk, uhi) && pmSend(PHX_PPSMC_SetHardMinGfxClk, ulo);
    else
        ok = pmSend(PHX_PPSMC_SetHardMinGfxClk, ulo) && pmSend(PHX_PPSMC_SetSoftMaxGfxClk, uhi);
    if (ok) {
        gPm.hardMin = lo;
        gPm.softMax = hi;
    }
    return ok;
}

void PhxBringup::pmPolicy(const phx_smu13_0_4_metrics &m) {
    const int mode = gPmMode;
    // clocks only once the GFX block is powered and driven, and only inside the PMFW's own range
    if (!gpuReady() || !gPm.dpmMax)
        return;
    if (mode != 1 && mode != 2) {
        if (pmModeApplied && pmSetRange(gPm.dpmMin, gPm.dpmMax))
            pmModeApplied = 0;
        pmCap = 0;
        return;
    }
    const phxpm::Range r = phxpm::clampRange(0, gPmGfxMax, gPm.dpmMin, gPm.dpmMax);
    const int lo = r.lo, hi = r.hi;
    if (mode == 1) {
        // as Linux AUTO: set the range, re-assert it every ~10 s in case a GFX power-up reset it
        const uint32_t every = static_cast<uint32_t>(10000 / (gPmMs > 50 ? gPmMs : 50));
        if (pmModeApplied != 1 || gPm.hardMin != lo || gPm.softMax != hi || (every && pmTicks % every == 0))
            if (pmSetRange(lo, hi))
                pmModeApplied = 1;
        pmCap = 0;
        return;
    }
    // mode 2: an ondemand governor on the SoftMax (phx_smu_pm.h)
    const int want = phxpm::governorStep(pmCap, m.GfxActivity / 100, r, gPmUp, gPmTarget, gPmStepDown);
    if (pmModeApplied != 2 || gPm.hardMin != lo) {
        if (pmSetRange(lo, want)) {
            pmModeApplied = 2;
            pmCap = want;
        }
    } else if (want != gPm.softMax) {
        if (pmSend(PHX_PPSMC_SetSoftMaxGfxClk, static_cast<uint32_t>(want))) {   // floor unchanged: one message
            gPm.softMax = want;
            pmCap = want;
        }
    }
}

void PhxBringup::pmStep() {
    if (pmResync) {
        pmResync = false;
        pmReady = false;
        pmModeApplied = 0;
        pmCap = 0;
        gPm.hardMin = gPm.softMax = 0;
    }
    if (pmDead || (!pmReady && !pmSetup()))
        return;
    phx_smu13_0_4_metrics m;
    if (pmTransfer(PHX_SMU_TABLE_SMU_METRICS, &m, sizeof(m)) != kIOReturnSuccess) {
        // a busy PMFW answers 0xFC now and then; ten misses in a row: send the table address again, five such
        // resets: give up rather than keep the mailbox busy
        if (++pmFails >= 10) {
            pmReady = false;
            if (++pmResets >= 5) {
                IOLog("PhxBringup: pm: metrics table keeps failing, telemetry off\\n");
                gPm.state = -4;
                pmDead = true;
            }
        }
        return;
    }
    pmFails = 0;
    pmTicks++;
    gPm.updates++;
    gPm.gfxclk = m.GfxclkFrequency;
    gPm.gfxclkAvg = m.AverageGfxclkFrequency;
    gPm.busy = m.GfxActivity / 100;
    gPm.busyAvg = m.AverageGfxActivity / 100;
    gPm.fclkAvg = m.AverageFclkFrequency;
    gPm.socclk = m.SocclkFrequency;
    gPm.memclk = m.MemclkFrequency;
    gPm.socketMw = m.CurrentSocketPower;
    gPm.socketMwAvg = m.AverageSocketPower;
    gPm.coreMwAvg = m.AverageCorePower;
    gPm.apuMw = static_cast<int>(m.ApuPower);
    gPm.vddMw = m.Power[0];
    gPm.socMw = m.Power[1];
    gPm.gfxTemp = m.GfxTemperature;
    gPm.socTemp = m.SocTemperature;
    gPm.throttler = m.ThrottlerStatus;
    uint32_t c0 = 0;
    for (uint16_t r : m.AverageCoreC0Residency)
        c0 += r;
    gPm.c0 = static_cast<int>(c0 / 8);
    pmPolicy(m);
    cgPolicy();
}

// RLC_CGTT_MGCG_OVERRIDE, RLC_CGCG_CGLS_CTRL, RLC_CGCG_CGLS_CTRL_3D, CP_RB_WPTR_POLL_CNTL, CP_INT_CNTL_RING0,
// SDMA0_RLC_CGCG_CTRL (dwords, GC 11.0.1 / SDMA 6.0.1)
static constexpr uint32_t kCgRegs[6] = {0xEC48, 0xEC49, 0xECC5, 0x21C2, 0x306A, 0x12BC};
static constexpr uint32_t kCgMgcgOverrideOn = 0x000600c1;   // what Linux leaves: MGCG/CGCG/CGLS overrides clear
static constexpr uint32_t kCgCgcgCglsCtrlOn = 0x0000363f;   // CGCG_EN | CGLS_EN, Linux's idle threshold and CGLS rep

// From the PM tick: GFX clock gating on/off as debug.phx_pm_cg asks (off unless asked for).
void PhxBringup::cgPolicy() {
    if (!mmio || !gpuReady())
        return;
    const bool want = gPmCg == 1;
    if (want && cgOn && (++cgChecks & 15))
        return;                                   // on: look at the override register every 16th tick
    if (want) {
        if (cgOn && rreg(kCgRegs[0]) == kCgMgcgOverrideOn)
            return;
        if (!cgSaved) {
            for (int i = 0; i < 6; i++)
                cgOld[i] = rreg(kCgRegs[i]);
            cgSaved = true;
        }
        rlcSafeMode(true);
        wreg(kCgRegs[0], kCgMgcgOverrideOn);
        wreg(kCgRegs[1], kCgCgcgCglsCtrlOn);
        wreg(kCgRegs[2], kCgCgcgCglsCtrlOn);
        wreg(kCgRegs[3], 0x00900100);             // CP_RB_WPTR_POLL_CNTL: poll frequency 0x100, idle poll count 0x90
        wreg(kCgRegs[4], rreg(kCgRegs[4]) | 0x003c0000);   // CNTX_BUSY/EMPTY, CMP_BUSY, GFX_IDLE interrupt enables
        wreg(kCgRegs[5], rreg(kCgRegs[5]) | 0x2);           // SDMA0 CGCG enable
        rlcSafeMode(false);
        cgOn = true;
        gPm.cgState = 1;
        gPm.cgApplies++;
        IOLog("PhxBringup: clock gating on (MGCG override 0x%x -> 0x%x)\\n", cgOld[0], rreg(kCgRegs[0]));
    } else if (cgOn) {
        rlcSafeMode(true);
        for (int i = 0; i < 6; i++)
            wreg(kCgRegs[i], cgOld[i]);
        rlcSafeMode(false);
        cgOn = false;
        gPm.cgState = 0;
        IOLog("PhxBringup: clock gating off\\n");
    }
}

void PhxBringup::pmTick(thread_call_param_t self, thread_call_param_t) {
    PhxBringup *me = static_cast<PhxBringup *>(self);
    int ms = gPmMs;
    if (ms > 0 && !me->isSleeping)
        me->pmStep();
    if (me->pmStop || me->pmDead)
        return;
    if (ms <= 0)
        ms = 1000;          // off: look again in a second
    else if (ms < 50)
        ms = 50;
    uint64_t d;
    clock_interval_to_deadline(static_cast<uint32_t>(ms), kMillisecondScale, &d);
    thread_call_enter_delayed(me->pmCall, d);
}

''' + PM_ANCHOR

# ---- newUserClient(): the sysctls, after whichever optional module registered last --------------------------
SYSCTL_REGISTER_ANCHOR = '    }\n    if (type != PHXN_UC_TYPE)\n'
SYSCTL_REGISTER_INSERT = '''        for (struct sysctl_oid *o : kPmOids)
            sysctl_register_oid(o);
''' + SYSCTL_REGISTER_ANCHOR

REPLACEMENTS = [
    (INCLUDE_ANCHOR, INCLUDE_INSERT),
    (SYSCTL_ANCHOR, SYSCTL_INSERT),
    (MEMBERS_ANCHOR, MEMBERS_INSERT),
    (PM_MEMBERS_ANCHOR, PM_MEMBERS_INSERT),
    (PCIID_ANCHOR, PCIID_INSERT),
    (LOCK_ANCHOR, LOCK_INSERT),
    (TIMER_ANCHOR, TIMER_INSERT),
    (STOP_TIMER_ANCHOR, STOP_TIMER_INSERT),
    (SYSCTL_UNREGISTER_ANCHOR, SYSCTL_UNREGISTER_INSERT),
    (LOCK_FREE_ANCHOR, LOCK_FREE_INSERT),
    (SLEEP_ANCHOR, SLEEP_INSERT),
    (KILLWAVES_ANCHOR, KILLWAVES_INSERT),
    (PSP_ANCHOR, PSP_INSERT),
    (PM_ANCHOR, PM_INSERT),
    (SYSCTL_REGISTER_ANCHOR, SYSCTL_REGISTER_INSERT),
]


def candidate_driver(staged):
    """Apply the SMU PM delta to an already UMA-staged PhxBringup.cpp; refuse any anchor drift."""
    text = staged if isinstance(staged, str) else staged.decode()
    for old, new in REPLACEMENTS:
        text = _once(text, old, new, old[:70].strip().splitlines()[0][:60])
    return text.encode()


def candidate_sources(driver, abi):
    """(driver, abi) already staged; returns (driver, abi) with SMU PM added."""
    return candidate_driver(driver), candidate_abi(abi)


# what must be true of the staged text whatever else was composed on it: the page is clear of everything build34 uses.
# Everything below BAR0 is listed as a closed range; the table page must also sit below UMA_POOL_BASE, where the pool,
# the discovery TMR and the top reserve begin.
PHX_VRAM_SMU_TABLE_OFF = 0x1200000
TABLE_PAGE_BYTES = 4096
# (first, last byte inclusive, what): the VRAM regions build34 owns, each from its source of truth
# (tools/phxctl/mesboot.c, vcnboot.cpp / vcndecode.cpp, bringup5.sh, PhxNativeABI.h, PhxUmaPool.h). Mutually disjoint.
BUILD34_VRAM_REGIONS = (
    (0x0, 0xFA0000 - 1, 'console framebuffer (phx-fb-phys; the PSP ring must sit above it)'),
    (0x1100000, 0x1100000 + 0x4000 + 0x400 + 0x8000 + 0x1000 - 1, 'PSP ring + cmd + fence (bringup5.sh create 0x1100000)'),
    (0x1400000, 0x1400000 + 0x1000000 - 1, 'TMR (PHX_VRAM_TMR_OFF.._CAP)'),
    (0x2400000, 0x2400000 + 32768 * 8 - 1, 'GART flat PTE table (32768 entries of 8 bytes)'),
    (0x2440000, 0x2440000 + 0x1000 - 1, 'GART zero page (PHX34_DEFAULT_OFFSET)'),
    (0x2500000, 0x2503FFF, 'KIQ ring + WB + MQD + EOP'),
    (0x2510000, 0x2513FFF, 'MES scheduler ring + WB + MQD + EOP'),
    (0x2520000, 0x2520FFF, 'TESTBUF'),
    (0x2530000, 0x2533FFF, 'MEC (compute) test ring + WB + MQD + EOP'),
    (0x2540000, 0x2543FFF, 'compute queue ring + WB + MQD + EOP (adopted)'),
    (0x2550000, 0x2550000 + 0x500 - 1, 'compute fence + 1 KiB hardware timestamp ring (adoptQueue in[5])'),
    (0x2570000, 0x2570000 + 2048 * 4 - 1, 'gfx ring'),
    (0x2574000, 0x2574000 + 32 - 1, 'gfx WB'),
    (0x2575000, 0x2575000 + 0x800 - 1, 'gfx MQD'),
    (0x2576000, 0x2576000 + 0x1000 - 1, 'gfx CSB'),
    (0x2580000, 0x2580000 + 0x500 - 1, 'gfx fence + 1 KiB hardware timestamp ring (adoptQueue in[5] = 0x2580000 | 1)'),
    (0x0C400000, 0x0C4A2000 - 1, "VCN windows: stack + context + fw shared + ring (vcnboot / vcndecode)"),
    (0x0C500000, 0x0C500000 + (32 << 20) - 1, 'VCN decode arena, DPB included (vcndecode, 32 MiB)'),
    (0x4000000, 0x4000000 + 0x1000000 - 1, 'fw_buf (PHX_VRAM_FWBUF_OFF.._SIZE)'),
    (0x10000000, 0x10000000 + (64 << 20) - 1, 'PhxUmaPool: the pilot window {bar0Bytes, 64 MiB}'),
)
# Not regions of the driver's layout, so not listed above:
#   - mesboot's SDMA test ring (0x2000000, `mesboot sdmasys`) lies inside the TMR cap window 0x1400000..0x23FFFFF, which
#     covers it here;
#   - the PhxUmaPool pilot window is the first 64 MiB of the full high-UMA pool; that pool is stated as a lower bound.
# Windows whose end the hardware decides (both start at or above BAR0's end, far above the table page):
#   - the full high-UMA pool is {bar0Bytes, upperLimit - bar0Bytes}, 256 MiB and up (PhxUmaPool.h planHighUmaWindows);
#   - the IP-discovery TMR it excludes lies at (memsize_mb << 20) - 64 KiB, or where DRIVER_SCRATCH0/1 say: at least
#     512 MiB on any UMA size the admission accepts (>= 512 MiB, from classifyDiscoveryProbe).
# Both begin above the end of BAR0 (256 MiB), which is the last address the table page is checked against here.
UMA_POOL_BASE = 0x10000000            # kExpectedBar0Bytes: no fixed region of the layout is at or above it
BAR0_BYTES = 0x10000000
VCN_ARENA_END = 0x0C500000 + (32 << 20)


def overlaps(first, last, region_first, region_last):
    return first <= region_last and region_first <= last


def tablePageClear(regions=BUILD34_VRAM_REGIONS, umaPoolBase=UMA_POOL_BASE):
    """True when the one SMU table page overlaps none of the given VRAM regions and lies below the high-UMA pool."""
    page, end = PHX_VRAM_SMU_TABLE_OFF, PHX_VRAM_SMU_TABLE_OFF + TABLE_PAGE_BYTES - 1
    if end >= umaPoolBase:
        return False
    return not [what for first, last, what in regions if overlaps(page, end, first, last)]
