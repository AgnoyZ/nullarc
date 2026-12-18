// SPDX-License-Identifier: MIT
// ip/gfxoff.h — opt-in idle GFXOFF for the GC 11.0.1 / RLC 4.1 block (Phoenix), fail-closed.
//
// The mechanism is the one the upstream PR #25 bring-up proved on this hardware: once every ring has been idle
// for a while, arm the RLC's power gating (RLC_PG_CNTL, RLC_PG_DELAY_3) inside RLC safe mode and send the PMFW
// AllowGfxOff (0x19); before anything touches a GC register or a ring again, send DisallowGfxOff (0x1A) and wait
// for GRBM_STATUS to read back non-zero (GFX is powered).
//
// What this layer adds over that patch is the two safety properties Item #67 requires:
//   * DEFAULT OFF: debug.phx_gfxoff = 0 means no SMU message and no RLC write ever leaves this object, so boot
//     and runtime register traffic are byte-identical to v0.4.0;
//   * FAIL CLOSED: GFXOFF is only ever allowed when the SMU/GFX/MES blocks are Ready, both scheduler queues are
//     adopted, no hold is active (submission, reset/watchdog, VCN power, debug MMIO), and SDMA0_F32_CNTL.HALT is
//     clear. A halted SDMA never answers the RLC's CGCG gate (mesboot's sdma_unhalt note), so allowing GFXOFF
//     with it halted is refused with Status::Busy -- never a retry loop, never a partial arm.
//
// Locking: lock_ is rank Client, so the SMU leaf may be taken under it (ranks ascend Client -> Smu). A caller
// must therefore not already hold a rank-Client-or-higher lock when it takes a hold; the shell takes holds at
// the user-client selector / scheduler boundary, before gpuLock or any BoTable lock. MMIO and SMU calls happen
// under lock_ so enable/disable transitions are serialized; delayUs is a bounded busy wait.
#pragma once

#include "../os_iface.h"
#include "../phx_err.h"
#include "../phx_atomic.h"

namespace phx {
namespace ip {

// GC 11.0.1 / RLC 4.1 dword offsets in BAR0 (the live v1 build used the same numbers; PR #25:
// `rreg(0xec43) != 1` -> `wreg(0xec43, 1)` and `wreg(0xec78, 0x1388)` inside RLC safe mode):
static constexpr uint32_t kGfxoffRegRlcPgCntl     = 0xEC43;   // RLC_PG_CNTL
static constexpr uint32_t kGfxoffRlcPgCntlGfxOn   = 0x00000001;   // GFX_POWER_GATING_ENABLE
static constexpr uint32_t kGfxoffRegRlcPgDelay3   = 0xEC78;   // RLC_PG_DELAY_3
static constexpr uint32_t kGfxoffRlcPgDelay3Gc1101 = 0x00001388;  // RLC_PG_DELAY_3_DEFAULT_GC_11_0_1
static constexpr uint32_t kGfxoffRegRlcSafeMode   = 0x0A000 + 0x0980;   // the live kRegRlcSafeMode (0xA980)
static constexpr uint32_t kGfxoffRlcSafeModeEnter = 0x3;
static constexpr uint32_t kGfxoffRlcSafeModeExit  = 0x1;
// GC 11.0.1 GRBM_STATUS is segment 0 (0x1260) + mmGRBM_STATUS (0x0DA4) = 0x2004 (phxctl.c gc_regs, mesboot.c):
// it reads 0 while the GC power domain is off and non-zero (0x302c / 0xA800302C) once GFX is powered. 0x0DE3 is
// NOT GRBM_STATUS: it is the HDP flush read-back barrier (backend_iokit.cpp kGrbmStatus, vcnboot.cpp).
static constexpr uint32_t kGfxoffRegGrbmStatus    = 0x1260 + 0x0DA4;   // 0x2004
// SDMA0 (GC segment 0; absolute dword indexes, as tools/phxctl/mesboot.c and phxctl.c use them).
static constexpr uint32_t kGfxoffRegSdma0F32Cntl  = 0x0A000 + 0x589A;   // 0xF89A, bit 0 HALT (SEG1(0x589a))
static constexpr uint32_t kGfxoffSdmaHaltBit      = 1u << 0;
static constexpr uint32_t kGfxoffRegSdma0Cntl     = 0x1260 + 0x001C;   // 0x127C; bit 28 is Linux's init value
static constexpr uint32_t kGfxoffSdmaCntlCgcg     = 1u << 28;          // 0x10002440 after sdma_v6_0_gfx_resume
static constexpr uint32_t kGfxoffRegSdma0RlcCgcg  = 0x1260 + 0x005C;   // 0x12BC; bit 1 CGCG_INT_ENABLE
static constexpr uint32_t kGfxoffSdmaCgcgIntEn    = 1u << 1;
static constexpr uint32_t kGfxoffRegSdma0Status   = 0x1260 + 0x0025;   // 0x1285; bit 11 CGCG_FENCE
static constexpr uint32_t kGfxoffSdmaCgcgFence    = 1u << 11;
static constexpr uint32_t kGfxoffRegSdma0RbCntl   = 0x1260 + 0x0080;   // 0x12E0 (mesboot sdma_write RB_CNTL)
// PPSMC message ids (smu_v13_0_4_ppsmc.h, the live PhxNativeABI.h names).
static constexpr uint32_t kGfxoffMsgAllowGfxOff   = 0x19;    // PHX_PPSMC_AllowGfxOff
static constexpr uint32_t kGfxoffMsgDisallowGfxOff = 0x1A;   // PHX_PPSMC_DisallowGfxOff
static constexpr uint32_t kGfxoffSmuResultOk      = 0x01;
// Bounded polls: 5000 x 10 us = 50 ms for GFX to come back (the v1 gfxOn budget), 1000 x 1 us for safe mode.
static constexpr uint32_t kGfxoffGrbmPolls        = 5000;
static constexpr uint32_t kGfxoffGrbmDelayUs      = 10;
static constexpr uint32_t kGfxoffSafeModePolls    = 1000;
static constexpr uint32_t kGfxoffDefaultIdleMs    = 500;

// What the controller needs from the device. Every callback runs with lock_ held, so it must not take a mutex of
// rank Client or above; smu() takes the SMU leaf alone, rd/wr are raw BAR0 dwords, delayUs is a bounded spin.
class GfxoffIo {
public:
    virtual ~GfxoffIo() {}
    virtual bool     smu(uint32_t msg, uint32_t arg) = 0;   // true only on the PMFW's Result_OK
    virtual uint32_t rd(uint32_t reg) = 0;
    virtual void     wr(uint32_t reg, uint32_t val) = 0;
    virtual void     delayUs(uint32_t us) = 0;
    // SMU/GFX/MES are Ready, both queues adopted, device awake and not faulted/resetting.
    virtual bool     ready() = 0;
};

class Gfxoff {
public:
    // debug.phx_gfxoff_state values (read-only sysctl).
    enum class State : int32_t {
        Disabled = 0,   // gate 0 (default): GFXOFF is off, GFX is powered
        Armed    = 1,   // gate 1: waiting for an idle window (or a hold is active)
        Allowed  = 2,   // AllowGfxOff sent: the PMFW may power GFX down
        Refused  = 3,   // a safety gate refused (SDMA halted / SMU error); GFX stays powered
    };
    // What disallow() did: NotNeeded = gate off, no hold taken; Held = GFX proven up; Failed = a hold was taken
    // (the caller must still allow()) but GFX could not be proven up.
    enum class Hold : uint8_t { NotNeeded = 0, Held = 1, Failed = 2 };
    // The last refusal/success reason (debug.phx_gfxoff_reason). Stable numbers for diagnostics and the Stage 2
    // harness. None = no refusal since init / last successful arm.
    enum class Refusal : int32_t {
        None = 0,
        SdmaHalted = 1,          // SDMA0_F32_CNTL.HALT still set: RLC CGCG gate cannot be answered
        SdmaCgcgNotReady = 2,    // F32 unhalted, but SDMA0_CNTL bit 28 / RLC_CGCG_CTRL bit 1 missing
        SmuDisallowFailed = 3,   // DisallowGfxOff (0x1A) refused / mailbox failed
        GfxWakeTimeout = 4,      // GRBM_STATUS never became a plausible powered value
        SmuAllowFailed = 5,      // AllowGfxOff (0x19) refused / mailbox failed
        RlcArmUnverified = 6,    // RLC safe mode did not enter, or PG_CNTL/PG_DELAY_3 readback mismatch
        FaultDisabled = 7,       // GPU hang/soft-reset tripped fail-closed disable (gate latched 0)
    };
    // The SDMA0 state last sampled by tick() (gate on only; valid=false until first sample). Read-only telemetry;
    // only F32 HALT and the two CGCG control bits gate arming, the rest is published for preflight/audit.
    struct SdmaDiag {
        bool     sampled = false;
        uint32_t f32 = 0;      // SDMA0_F32_CNTL (0xF89A)
        uint32_t cntl = 0;     // SDMA0_CNTL (0x127C)
        uint32_t cgcg = 0;     // SDMA0_RLC_CGCG_CTRL (0x12BC)
        uint32_t status = 0;   // SDMA0_STATUS_REG (0x1285)
        uint32_t rbCntl = 0;   // SDMA0_GFX_RB_CNTL (0x12E0)
    };

    Status init(phx_os_ctx *os, GfxoffIo *io, bool enabled, uint32_t idleMs);
    void   destroy();

    void   setEnabled(bool on);   // 0 -> send DisallowGfxOff and restore the non-GFXOFF state at once
    void   setIdleMs(uint32_t ms) { idleMs_ = ms; }
    void   shutdown();            // sleep/teardown: never leave GFX parked behind us
    // Fail-closed fault/reset disable: immediately disables GFXOFF (enabled=0), wakes GFX if parked,
    // and records Refusal::FaultDisabled. A caller (e.g. watchdog kill/soft-reset) must also clear the
    // sysctl gate variable so the next PM tick does not re-enable GFXOFF automatically.
    Status faultDisable();
    // Controlled, opt-in SDMA0 unhalt for Wave 3 in-kernel boot (no phxdebug=1 / no phxctl wreg):
    // verifies GFX is powered (GRBM_STATUS != 0 && != 0xFFFFFFFF), clears SDMA0_F32_CNTL.HALT,
    // sets SDMA0_CNTL bit 28 + SDMA0_RLC_CGCG_CTRL bit 1, and reads all three back. On any mismatch
    // or invalid decode, re-halts SDMA0 (fail closed) and returns Faulted/NotReady.
    // Returns Ok if SDMA0 is verified unhalted + CGCG-ready (including if already unhalted).
    Status unhaltSdma();

    // A refcounted active hold. Every Held/Failed answer must be paired with allow().
    Hold   disallow();
    void   allow();
    // The periodic idle evaluation (the shell's PM tick). Ok = allowed or nothing to do; Busy = a safety gate
    // refused (SDMA halted / SMU refused, error counted); NotReady = gate off, not ready, held or not yet idle.
    Status tick(uint64_t nowNs, bool queuesIdle, bool vcnActive, bool resetting);

    // Read-only diagnostics (debug.phx_gfxoff_*).
    bool     enabled();
    bool     allowed();
    // Lock-free, no MMIO/SMU: true while AllowGfxOff is outstanding and GFX may be parked. The shell's PM tick
    // uses this to keep the SMU clock-gating path (cgPolicy, raw GC register reads/writes) off a parked GFX.
    bool     parked();
    int32_t  state();
    int32_t  refcount();
    uint32_t entries();   // AllowGfxOff sent
    uint32_t errors();    // refused gates / failed SMU messages
    uint32_t wakes();     // DisallowGfxOff sent
    int32_t  sdmaOk();    // 1 unhalted, 0 halted, -1 not read yet
    int32_t  refusalReason();   // Refusal, last refusal/success
    // Lock-free: true if faultDisable() tripped fail-closed disable since init / last setEnabled(true).
    bool     faultDisabled();
    int32_t  lastEntryUs();     // most recent arm+AllowGfxOff latency, microseconds (0 until first entry)
    SdmaDiag sdmaDiag();        // last SDMA0 register snapshot (sampled=false when never read)

private:
    Status  powerUpLocked();             // DisallowGfxOff + wait for GRBM_STATUS (lock_ held)
    Status  armAndAllowLocked(uint64_t nowNs);   // RLC_PG arm + AllowGfxOff (lock_ held)
    void    sampleSdmaLocked();          // read the SDMA0 diagnostic snapshot (lock_ held)
    void    noteRefusalLocked(Refusal r, bool count);   // latch the reason, optionally count an error (lock_ held)

    phx_os_ctx   *os_ = nullptr;
    GfxoffIo     *io_ = nullptr;
    phx_os_mutex *lock_ = nullptr;
    volatile int32_t enabled_ = 0;       // atomic: read lock-free on the default-off fast path
    uint32_t      idleMs_ = kGfxoffDefaultIdleMs;
    int64_t       refcount_ = 0;         // under lock_
    uint64_t      lastUseNs_ = 0;        // under lock_
    int32_t       state_ = 0;            // State, under lock_
    int32_t       sdmaOk_ = -1;          // under lock_
    int32_t       refusal_ = 0;          // Refusal, under lock_
    volatile int32_t faultDisabled_ = 0; // atomic: set by faultDisable(), cleared by init()/setEnabled(true)
    int32_t       entryUs_ = 0;          // last arm latency, under lock_
    SdmaDiag      sdma_{};               // under lock_
    uint32_t      entries_ = 0, errors_ = 0, wakes_ = 0;   // under lock_
    volatile int32_t allowed_ = 0;       // atomic: AllowGfxOff is outstanding (0/1); lock_ guards transitions
};

} // namespace phx::ip
} // namespace phx