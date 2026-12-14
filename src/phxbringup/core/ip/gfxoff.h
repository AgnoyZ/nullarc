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
static constexpr uint32_t kGfxoffRegGrbmStatus    = 0x0DE3;   // reads 0 while GFX is powered down
// SDMA0_F32_CNTL, SEG1(0x589a) = 0xA000 + 0x589a: bit 0 HALT (tools/phxctl/mesboot.c's sdma_unhalt).
static constexpr uint32_t kGfxoffRegSdma0F32Cntl  = 0x0A000 + 0x589A;   // 0xF89A
static constexpr uint32_t kGfxoffSdmaHaltBit      = 1u << 0;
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

    Status init(phx_os_ctx *os, GfxoffIo *io, bool enabled, uint32_t idleMs);
    void   destroy();

    void   setEnabled(bool on);   // 0 -> send DisallowGfxOff and restore the non-GFXOFF state at once
    void   setIdleMs(uint32_t ms) { idleMs_ = ms; }
    void   shutdown();            // sleep/teardown: never leave GFX parked behind us

    // A refcounted active hold. Every Held/Failed answer must be paired with allow().
    Hold   disallow();
    void   allow();
    // The periodic idle evaluation (the shell's PM tick). Ok = allowed or nothing to do; Busy = a safety gate
    // refused (SDMA halted / SMU refused, error counted); NotReady = gate off, not ready, held or not yet idle.
    Status tick(uint64_t nowNs, bool queuesIdle, bool vcnActive, bool resetting);

    // Read-only diagnostics (debug.phx_gfxoff_*).
    bool     enabled();
    bool     allowed();
    int32_t  state();
    int32_t  refcount();
    uint32_t entries();   // AllowGfxOff sent
    uint32_t errors();    // refused gates / failed SMU messages
    uint32_t wakes();     // DisallowGfxOff sent
    int32_t  sdmaOk();    // 1 unhalted, 0 halted, -1 not read yet

private:
    Status  powerUpLocked();             // DisallowGfxOff + wait for GRBM_STATUS (lock_ held)
    Status  armAndAllowLocked(uint64_t nowNs);   // RLC_PG arm + AllowGfxOff (lock_ held)

    phx_os_ctx   *os_ = nullptr;
    GfxoffIo     *io_ = nullptr;
    phx_os_mutex *lock_ = nullptr;
    volatile int32_t enabled_ = 0;       // atomic: read lock-free on the default-off fast path
    uint32_t      idleMs_ = kGfxoffDefaultIdleMs;
    int64_t       refcount_ = 0;         // under lock_
    uint64_t      lastUseNs_ = 0;        // under lock_
    int32_t       state_ = 0;            // State, under lock_
    int32_t       sdmaOk_ = -1;          // under lock_
    uint32_t      entries_ = 0, errors_ = 0, wakes_ = 0;   // under lock_
    bool          allowed_ = false;      // under lock_: AllowGfxOff is outstanding
};

} // namespace phx::ip
} // namespace phx