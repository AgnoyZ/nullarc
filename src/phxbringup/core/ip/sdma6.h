// SPDX-License-Identifier: MIT
// ip/sdma6.h — SDMA 6.0.1 (gfx1103 / Phoenix) stop, resume, quiesce, and timeout recovery state machine.
//
// Pure phx_core header (no OS headers, no STL, no RTTI/exceptions). All register offsets match the
// GC 11.0.1 / SDMA 6.0.1 hardware map verified in docs/GFXOFF-SDMA6-AUDIT.md and tools/phxctl/mesboot.c,
// aligned with AMD Linux sdma_v6_0.c stop/resume/soft-reset sequencing.
//
// Safety invariants:
//   * Default-OFF: boot / hwInit does NOT unhalt SDMA0 automatically (preserving legacy halt-by-default
//     behavior and avoiding RX16-class unrequested state changes until opt-in unhalt / GFXOFF is armed).
//   * Non-destructive stop/quiesce: when SDMA0 is active (F32.HALT == 0), suspend/quiesce/softReset
//     snapshots ring/doorbell/RPTR/WPTR/CNTL/CGCG/IB state, drains in-flight work (RPTR == WPTR and
//     SDMA0_STATUS_REG idle bits) within bounded microsecond polls, disables RB/IB/doorbell cleanly,
//     halts F32 with readback flush, and preserves ring/doorbell/pointer state for clean resume.
//   * Fail-closed recovery: any drain timeout, invalid BAR decode (0xFFFFFFFF), or readback mismatch
//     during stop/resume/recovery forces F32 back to HALT, increments the fault counter, latches
//     recovery fault state, and invokes the optional GFXOFF fail-closed auto-disarm callback so GFX
//     never parks behind a wedged or half-resumed SDMA0 engine.
#pragma once

#include "../os_iface.h"
#include "../phx_err.h"
#include "../phx_atomic.h"

namespace phx {
namespace ip {

// ---- SDMA 6.0.1 register dword offsets (GC 11.0.1 / Phoenix, BAR0 absolute dword indices) ---------------
// Segment 0 base = 0x1260, Segment 1 base = 0xA000 (verified in gfxoff.h, mesboot.c, bringup3.sh).
static constexpr uint32_t kSdma6RegF32Cntl          = 0x0A000 + 0x589A;  // 0xF89A  SDMA0_F32_CNTL
static constexpr uint32_t kSdma6RegCntl             = 0x1260 + 0x001C;   // 0x127C  SDMA0_CNTL
static constexpr uint32_t kSdma6RegStatus           = 0x1260 + 0x0025;   // 0x1285  SDMA0_STATUS_REG
static constexpr uint32_t kSdma6RegRlcCgcgCtrl      = 0x1260 + 0x005C;   // 0x12BC  SDMA0_RLC_CGCG_CTRL
static constexpr uint32_t kSdma6RegGfxRbCntl        = 0x1260 + 0x0080;   // 0x12E0  SDMA0_GFX_RB_CNTL
static constexpr uint32_t kSdma6RegGfxRbBase        = 0x1260 + 0x0081;   // 0x12E1  SDMA0_GFX_RB_BASE
static constexpr uint32_t kSdma6RegGfxRbBaseHi      = 0x1260 + 0x0082;   // 0x12E2  SDMA0_GFX_RB_BASE_HI
static constexpr uint32_t kSdma6RegGfxRbRptr        = 0x1260 + 0x0083;   // 0x12E3  SDMA0_GFX_RB_RPTR
static constexpr uint32_t kSdma6RegGfxRbRptrHi      = 0x1260 + 0x0084;   // 0x12E4  SDMA0_GFX_RB_RPTR_HI
static constexpr uint32_t kSdma6RegGfxRbWptr        = 0x1260 + 0x0085;   // 0x12E5  SDMA0_GFX_RB_WPTR
static constexpr uint32_t kSdma6RegGfxRbWptrHi      = 0x1260 + 0x0086;   // 0x12E6  SDMA0_GFX_RB_WPTR_HI
static constexpr uint32_t kSdma6RegGfxRbRptrAddrHi  = 0x1260 + 0x0088;   // 0x12E8  SDMA0_GFX_RB_RPTR_ADDR_HI
static constexpr uint32_t kSdma6RegGfxRbRptrAddrLo  = 0x1260 + 0x0089;   // 0x12E9  SDMA0_GFX_RB_RPTR_ADDR_LO
static constexpr uint32_t kSdma6RegGfxIbCntl        = 0x1260 + 0x008A;   // 0x12EA  SDMA0_GFX_IB_CNTL
static constexpr uint32_t kSdma6RegGfxDoorbell      = 0x1260 + 0x0092;   // 0x12F2  SDMA0_GFX_DOORBELL
static constexpr uint32_t kSdma6RegGfxDoorbellOff   = 0x1260 + 0x00AC;   // 0x130C  SDMA0_GFX_DOORBELL_OFFSET
static constexpr uint32_t kSdma6RegGfxWptrPollAddrHi = 0x1260 + 0x00B2;  // 0x1312  SDMA0_GFX_RB_WPTR_POLL_ADDR_HI
static constexpr uint32_t kSdma6RegGfxWptrPollAddrLo = 0x1260 + 0x00B3;  // 0x1313  SDMA0_GFX_RB_WPTR_POLL_ADDR_LO
static constexpr uint32_t kSdma6RegGfxMinorPtrUpd   = 0x1260 + 0x00B5;   // 0x1315  SDMA0_GFX_MINOR_PTR_UPDATE
static constexpr uint32_t kSdma6RegGrbmStatus       = 0x1260 + 0x0DA4;   // 0x2004  GRBM_STATUS

// ---- Control & status bit masks (SDMA 6.0.1 / Linux sdma_v6_0.c) ---------------------------------------
static constexpr uint32_t kSdma6F32HaltBit          = 1u << 0;           // SDMA0_F32_CNTL.HALT
static constexpr uint32_t kSdma6F32SoftResetBit     = 1u << 1;           // SDMA0_F32_CNTL.TH1_RESET / soft reset
static constexpr uint32_t kSdma6CntlAutoCtxSwEn     = 1u << 28;          // SDMA0_CNTL bit 28 (Linux resume)
static constexpr uint32_t kSdma6RlcCgcgIntEn        = 1u << 1;           // SDMA0_RLC_CGCG_CTRL.CGCG_INT_ENABLE
static constexpr uint32_t kSdma6RbEnableBit         = 1u << 0;           // SDMA0_GFX_RB_CNTL.RB_ENABLE
static constexpr uint32_t kSdma6IbEnableBit         = 1u << 0;           // SDMA0_GFX_IB_CNTL.IB_ENABLE
static constexpr uint32_t kSdma6DoorbellEnableBit   = 1u << 28;          // SDMA0_GFX_DOORBELL.ENABLE
// SDMA0_STATUS_REG (0x1285): bit 0 IDLE (1=idle), bit 1 REG_IDLE, bit 2 RB_EMPTY, bit 3 RB_FULL,
// bit 11 CGCG_FENCE. On live 780M hardware (docs/GFXOFF-SDMA6-AUDIT.md), idle full-power reads 0x46DEE557
// (bit 0 = 1, bit 1 = 1, bit 2 = 1).
static constexpr uint32_t kSdma6StatusIdleBit       = 1u << 0;
static constexpr uint32_t kSdma6StatusRegIdleBit    = 1u << 1;
static constexpr uint32_t kSdma6StatusRbEmptyBit    = 1u << 2;
static constexpr uint32_t kSdma6StatusIdleMask      = kSdma6StatusIdleBit | kSdma6StatusRegIdleBit;
static constexpr uint32_t kSdma6StatusCgcgFenceBit  = 1u << 11;

// ---- Bounded timeouts (kept well under PHX_OS_MAX_DELAY_UNDER_LOCK_US per single spin) -----------------
static constexpr uint32_t kSdma6DefaultDrainPolls   = 200u;   // 200 * 10 us = 2 ms max ring/idle drain
static constexpr uint32_t kSdma6DefaultPollDelayUs  = 10u;
static constexpr uint32_t kSdma6DefaultResetDelayUs = 20u;    // settle after F32 halt/reset write

// Saved SDMA0 queue/engine registers across quiesce -> GFXOFF/suspend -> resume or recovery.
struct Sdma6SavedState {
    bool     valid = false;
    bool     wasUnhalted = false;
    bool     rbWasEnabled = false;
    bool     ibWasEnabled = false;
    bool     doorbellWasEnabled = false;
    uint32_t f32Cntl = 0;
    uint32_t cntl = 0;
    uint32_t rlcCgcg = 0;
    uint32_t rbCntl = 0;
    uint32_t rbBase = 0;
    uint32_t rbBaseHi = 0;
    uint32_t rbRptr = 0;
    uint32_t rbRptrHi = 0;
    uint32_t rbWptr = 0;
    uint32_t rbWptrHi = 0;
    uint32_t rptrAddrLo = 0;
    uint32_t rptrAddrHi = 0;
    uint32_t wptrPollAddrLo = 0;
    uint32_t wptrPollAddrHi = 0;
    uint32_t ibCntl = 0;
    uint32_t doorbell = 0;
    uint32_t doorbellOffset = 0;
};

enum class Sdma6Fault : uint32_t {
    None             = 0,
    InvalidBarDecode = 1,   // GRBM_STATUS or SDMA0 reg returned 0xFFFFFFFF (or GRBM == 0)
    DrainTimeout     = 2,   // RPTR != WPTR or SDMA0_STATUS_REG did not report idle within bound
    HaltVerifyFailed = 3,   // SDMA0_F32_CNTL.HALT did not stick after stop/halt write
    ResumeVerifyFail = 4,   // F32/CNTL/CGCG/RB/IB/doorbell/WPTR readback mismatch on resume
    ResetTimeout     = 5,   // Engine did not settle/unhalt cleanly during recovery reset
};

struct Sdma6Stats {
    uint32_t stops = 0;
    uint32_t resumes = 0;
    uint32_t recoveries = 0;
    uint32_t faults = 0;
    uint32_t drainTimeouts = 0;
    uint32_t gfxoffDisarms = 0;
    uint32_t lastFault = 0;  // Sdma6Fault
    bool     halted = true;
    bool     quiesced = false;
    bool     faultLatched = false;
    bool     savedValid = false;
};

// Optional fail-closed callback invoked whenever SDMA6 stop/resume/recovery hits a fault so the
// GFXOFF controller immediately disarms (enabled=0, Refusal::FaultDisabled, gfxoff_disabled_by_fault).
typedef void (*Sdma6FaultHook)(void *ctx, Sdma6Fault fault);

// Pure MMIO abstraction (implemented by os_iface in production, or mocked directly in unit tests).
// Note: non-virtual destructor avoids emitting a deleting destructor (`operator delete` / `_ZdlPv`),
// keeping the pure kernel core free of C++ runtime symbols (gate K1/K3).
class Sdma6Io {
public:
    virtual uint32_t rd(uint32_t reg) = 0;
    virtual void     wr(uint32_t reg, uint32_t val) = 0;
    virtual void     delayUs(uint32_t us) = 0;

protected:
    ~Sdma6Io() {}
};

// SDMA 6.0.1 lifecycle & recovery controller.
class Sdma6Controller {
public:
    void init(Sdma6Io *io,
              uint32_t drainPolls = kSdma6DefaultDrainPolls,
              uint32_t pollDelayUs = kSdma6DefaultPollDelayUs);
    void setFaultHook(Sdma6FaultHook hook, void *ctx);

    // Check if SDMA0 hardware is currently idle (halted, or RPTR==WPTR and STATUS_REG idle bits set).
    bool isIdle() const;

    // Drain in-flight ring work (if RB_ENABLE is set) within bounded timeout, verify STATUS_REG idle.
    Status drainAndWaitIdle();

    // Full SDMA0 stop/quiesce sequence (Linux sdma_v6_0_gfx_stop + halt):
    //   1. Validate live BAR decode (GRBM_STATUS != 0/0xFFFFFFFF; SDMA regs != 0xFFFFFFFF).
    //   2. Snapshot full queue/ring/doorbell/RPTR/WPTR/CNTL/CGCG state into saved_.
    //   3. If SDMA0 is already halted and RB/IB/doorbell disabled, record halted snapshot and return Ok.
    //   4. Drain active ring (RPTR == WPTR & STATUS_REG idle) within bounded poll budget.
    //   5. Disable IB_CNTL, RB_CNTL, and DOORBELL (with readback flush after each critical write).
    //   6. Assert SDMA0_F32_CNTL.HALT and verify readback.
    // On any fault: force HALT best-effort, latch fault, invoke fault hook (GFXOFF auto-disarm).
    Status stop();

    // Full SDMA0 resume sequence (Linux sdma_v6_0_gfx_resume_instance):
    //   - If saved_.valid && !saved_.wasUnhalted and !forceUnhalt: keep SDMA0 halted (default-off parity).
    //   - Otherwise: validate live BAR decode, restore ring base/RPTR/WPTR (WPTR inside MINOR_PTR_UPDATE
    //     1->0 window), restore RPTR WB & WPTR poll addresses, restore DOORBELL_OFFSET & DOORBELL (if active),
    //     restore SDMA0_CNTL (bit 28) & SDMA0_RLC_CGCG_CTRL (bit 1), clear SDMA0_F32_CNTL.HALT, restore
    //     RB_CNTL / IB_CNTL if previously enabled, and verify readback of every critical control register.
    // On any mismatch or invalid decode: roll back to HALT + disabled RB/IB/doorbell, latch fault,
    // and invoke fault hook (GFXOFF auto-disarm).
    Status resume(bool forceUnhalt = false);

    // Timeout / hang recovery sequence (soft_reset / recovery path):
    //   1. Attempt bounded quiesce; even if drain times out, record drainTimeout and proceed with forced stop.
    //   2. Disable IB/RB/DOORBELL, assert F32 HALT (+ soft-reset pulse), settle, readback-flush.
    //   3. If a ring was active, align WPTR = RPTR inside MINOR_PTR_UPDATE 1->0 window so wedged commands
    //      are not replayed on restart (or preserve clean ring geometry without leaking doorbell/VMID state).
    //   4. If SDMA0 was unhalted before recovery (and caller requests restart), cleanly re-arm CNTL/CGCG/F32
    //      with full readback verification; otherwise keep halted.
    //   5. On any unrecoverable fault (invalid BAR decode, stuck HALT, failed verify): fail closed halted,
    //      increment fault counter, and invoke fault hook (disarming GFXOFF).
    Status recover(bool restartIfWasRunning = true);

    // Clear latched fault state after an explicit operator reset/re-arm.
    void clearFaultLatch();

    const Sdma6SavedState &savedState() const { return saved_; }
    Sdma6Stats stats() const;

private:
    bool   barAlive() const;
    void   writeFlush(uint32_t reg, uint32_t val);
    void   writeWptrWindow(uint32_t lo, uint32_t hi);
    void   forceHaltFailClosed();
    Status recordFault(Sdma6Fault f, Status st, bool disarmGfxoff);

    Sdma6Io        *io_ = nullptr;
    Sdma6FaultHook  faultHook_ = nullptr;
    void           *faultHookCtx_ = nullptr;
    uint32_t        drainPolls_ = kSdma6DefaultDrainPolls;
    uint32_t        pollDelayUs_ = kSdma6DefaultPollDelayUs;
    Sdma6SavedState saved_{};
    Sdma6Stats      stats_{};
};

// Global SDMA6 hooks wired into PhxBringup's IP DAG (ip/sdma6.cpp).
void sdma6SetFaultHook(Sdma6FaultHook hook, void *ctx);
Sdma6Stats sdma6Stats();

} // namespace phx::ip
} // namespace phx
