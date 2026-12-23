// SPDX-License-Identifier: MIT
// phx_ip.h — the IP block layer of phx_core (blueprint §2.4). OS-agnostic: no IOKit, no STL, fixed capacity,
// talking to the OS only through os_iface.h.
//
// What moves here from the live PhxBringup.cpp:
//   the bring-up's blocks, each its own braces today (PSP boot, MES, SMU messages, the GC rings, DCN, VCN)
//     -> one Ops table per block (ip/ip_table.cpp) and one Device that walks them in dependency order
//   doDbgSmu / smuMessage / the SMU PM patch (tools/upstream34_layout/smu_pm.py) -> Smu13 (ip/smu13.cpp)
//   PowerUpVcn (tools/upstream34_layout/vcn_power.py)                            -> Vcn4::hw_init (ip/vcn4.cpp)
//   killWaves (SQ_CMD inside RLC safe mode)                                        -> Gfx11::soft_reset (ip/gfx11.cpp)
//
// NVRM's shape, on the 780M's DAG (src/amd/amdgpu's init sequence, gfx_v11_0 / mes_v11_0 / smu_v13_0):
//
//   Gfx11  -> Smu13, Psp13, Mes11          Mes11  -> Psp13
//   Dcn314 -> Smu13                        Vcn4   -> Smu13, Psp13
//   Sdma6  -> Mes11, Psp13                Smu13, Psp13 -> nothing
//
// early_init runs leaves first (a block after everything it depends on), hw_init the same way, suspend in REVERSE
// (a block before everything that depends on it), resume forward again, hw_fini in reverse. soft_reset calls each
// block that has a reset, in forward order. The traversal is ITERATIVE (a work list over a dependency bitmask): no
// recursion, and a cycle is refused at init rather than walked.
//
// What stays out on purpose: the DCN block is a lifecycle wrapper only (what the block needs to be brought up,
// suspended and resumed in order with the others). display/dc, DML, DRM, TTM and linuxkpi are NOT ported.
//
// Lock rule. The SMU mailbox and the RLC safe-mode sequence are each one leaf lock, held alone (ranks Smu and Rlc):
// so a block's callback may take ITS OWN leaf lock, and the caller must hold nothing of higher rank. That is why
// sched::Scheduler::softReset and its watchdog release gpuLock before calling here.
#pragma once

#include "os_iface.h"
#include "phx_err.h"
#include "phx_atomic.h"
#include "phx_sched.h"   // for sched::Aperture only: the BAR windows the blocks' registers and tables live in
#include "ip/throttler_diag.h"   // SMU 13.0.4 ThrottlerStatus bit map + transient/sustained diagnostics
#include "ip/gfx11_reset.h"      // Item 265: Gfx11ResetInputs / Gfx11ResetOutcome + the hardware recovery sequence

namespace phx {
namespace ip {

static constexpr uint32_t kMaxBlocks = 8;    // 7 on the 780M; the eighth is the invalid / "none" slot
typedef uint8_t Mask;                        // a block set, one bit per block index

enum Id : uint32_t {
    IdNone   = 0,
    IdGfx    = 1,
    IdMes    = 2,
    IdSdma   = 3,
    IdDcn    = 4,
    IdVcn    = 5,
    IdSmu    = 6,
    IdPsp    = 7,
};

// ---- a block's lifecycle = an Ops table ----------------------------------------------------------------------------
// Every callback returns Ok, or the Status that stops the traversal (the blocks that were already brought up are
// then taken down in reverse: there is no half-initialised device left behind).
struct Ops {
    Status (*early_init)(void *ctx);
    Status (*hw_init   )(void *ctx);
    Status (*suspend   )(void *ctx);
    Status (*resume    )(void *ctx);
    bool   (*is_idle   )(void *ctx);
    Status (*soft_reset)(void *ctx);
    Status (*hw_fini   )(void *ctx);
};

enum class State : uint8_t { Off = 0, Early = 1, Ready = 2, Suspended = 3 };

struct Block {
    const char *name;
    uint32_t    id;                 // Id::...
    Mask        dependsOnMask;      // bit i: this block needs block i
    Ops         ops;
    void       *ctx;                // the block's own state, handed to every callback
    State       state;
};

// ---- the device: the blocks, their order, and the SMU mailbox ----------------------------------------------------
class Device {
public:
    // What the SMU block needs from the driver: ONE message path, the live smuMessage() (the mailbox under
    // smuLock: request, poll the response, the "after" register). Returns 0 and the response, or 1 when the SMU
    // did not answer. It is this layer's only route to the firmware, so every message -- PM, PowerUpVcn,
    // the debug selector -- is serialized by the same lock.
    typedef int (*SmuMessage)(void *ctx, uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after);

    Block       blocks[kMaxBlocks]{};
    uint32_t    count = 0;          // blocks in use
    phx_os_ctx *os = nullptr;
    phx_os_mutex *smuLock = nullptr;   // rank Smu: a leaf, held alone
    phx_os_mutex *rlcLock = nullptr;   // rank Rlc: a leaf, held alone
    void       *smuCtx = nullptr;      // the mailbox's owner
    SmuMessage  smuMessage = nullptr;
    State       deviceState = State::Off;

    // What the shell knows and this layer does not: where the BAR0 / BAR2 apertures are, which writeback is the
    // MES ring's, the PM configuration. Called by init() once the leaf locks exist (the blocks take rlcLock),
    // to run the blocks' *Bind functions -- each hands a block its state. A block left without state makes
    // init() fail: it could not be traversed.
    typedef Status (*Bind)(Device *dev, void *ctx);

    // Registers the 780M's seven blocks with their Ops and DAG, allocates the two leaf locks, calls `bind`, and
    // checks every block has its state. Ok / BadArgument / NoMemory / NoResources (a block unbound).
    Status init(phx_os_ctx *ctx, void *smuCtx, SmuMessage message, Bind bind, void *bindCtx);
    void   destroy();

    // ---- the traversals (iterative) -----------------------------------------------------------------------------
    Status earlyInitAll();
    Status hwInitAll();
    // Reverse order: a block before everything that depends on it. Blocks that are not Ready are skipped.
    Status suspendAll();
    // Forward order. Blocks that are Suspended are resumed; Ready ones are left alone.
    Status resumeAll();
    // Every block with a reset, forward order. On a block's failure the traversal stops and says so. The caller
    // holds NO lock of rank above a leaf (blocks take smuLock / rlcLock).
    Status softReset();
    // Reverse order, to Off. Never fails: a fini that cannot run leaves that block Ready and says so.
    Status hwFiniAll();

    Block *find(uint32_t id);
    const Block *find(uint32_t id) const;
    // How many blocks are in each of the traversals' orders (tests).
    uint32_t orderCount() const { return count; }

private:
    // forward = leaves first (a block after its dependencies); !forward = the reverse of that.
    // Fills order[] with the block indexes and returns false on a cycle.
    bool topoSort(uint32_t *order, bool forward) const;
    // Runs one Ops member over the blocks, in `order`, moving each from `from` to `to`. On a failure, what this
    // traversal already moved is taken back with `undo`, in reverse. A member is named by which FIELD of Ops it
    // is (a pointer to a function-pointer field, not to a member function).
    typedef Status (*Ops::*Member)(void *);
    Status run(Member fn, const uint32_t *order, uint32_t n, State from, State to, Member undo);
};

// ---- the blocks (one unit each) ------------------------------------------------------------------------------------
// Each builds its Ops table around the caller's state. The functions are the table's entries; nothing else of a
// block is exported.
Ops gfx11Ops();      // ip/gfx11.cpp
Ops mes11Ops();      // ip/mes11.cpp
Ops sdma6Ops();      // ip/sdma6.cpp
Ops dcn314Ops();     // ip/dcn314.cpp  (lifecycle only)
Ops vcn4Ops();       // ip/vcn4.cpp
Ops smu13Ops();      // ip/smu13.cpp
Ops psp13Ops();      // ip/psp13.cpp

// gfx_v11_0_ring_soft_recovery, the live killWaves(): SQ_CMD kill of one VMID's waves (all = false) or of every
// wave, inside RLC safe mode. Call it under NOTHING but rlcLock (a leaf): the caller (the scheduler's watchdog)
// releases gpuLock first. Returns Ok / NotReady, and does the live 1000 x 1 us safe-mode poll (which may run
// under a lock: each delay is under the cap).
static constexpr uint32_t kRegSqCmd      = 0x1260 + 0x111b;
static constexpr uint32_t kRegRlcSafeMode = 0xa000 + 0x0980;
Status gfxKillWaves(phx_os_ctx *os, uint32_t vmid, bool all);
// The Gfx block's debug.phx_hang_kills counter (atomic read: the watchdog increments it).
uint32_t gfx11Kills();
// The Gfx11 block's own state (its RLC lock is the Device's). The scheduler's Ops::killWaves is this: the block's
// soft_reset body with one VMID. Takes rlcLock itself; the caller holds nothing above a leaf.
Status gfxKillWavesLocked(void *ctx, uint32_t vmid, bool all);
// Installs each block's state: what the Device's blocks[].ctx point at. Called before the traversals.
void gfx11Bind(phx_os_ctx *os, phx_os_mutex *rlcLock, void **ctxOut);
// Item 265: installs the GFX11 hardware recovery seam (BootIo over the shell's mappings + the proven layout) and
// reads the last recovery outcome for telemetry. The reset plan for the scheduler is derived from the outcome's
// gfxPreambleDwords / gfxWptrAfter by the shell's Ops::softReset.
void gfx11BindReset(BootIo *io, const Gfx11ResetInputs &in);
bool gfx11LastReset(Gfx11ResetOutcome *out);
void psp13Bind(phx_os_ctx *os, void **ctxOut);
// The TOS response flag as last observed by psp13's hw_init (telemetry only: the block never refuses bring-up).
bool psp13TosUp();
void vcn4Bind(Device *dev, uint32_t instance, void **ctxOut);
void mes11Bind(const volatile uint32_t *wb, volatile uint32_t *rptr, void **ctxOut);   // the firmware ring's wptr / rptr
void dcn314Bind(void **ctxOut);
// SDMA6 block binding: hands out the block's state (passing os binds MMIO stop/resume/recovery; the
// no-os overload keeps legacy standalone callers working without an MMIO context).
void sdma6Bind(phx_os_ctx *os, void **ctxOut);
void sdma6Bind(void **ctxOut);

// ---- SMU 13.0.4: the PM policy's knobs and what it reports (the debug.phx_pm_* of the live kext) ----------------
struct PmConfig {
    int mode    = 0;      // 0 PMFW default, 1 fixed range re-asserted every ~10 s, 2 governor on SoftMax
    int gfxMax  = 0;      // mode 1/2: the ceiling asked for (0 = the PMFW's own)
    int gfxMin  = 0;      // mode 1/2: the floor asked for (0 = the PMFW's own MinGfxClk; clamped into the DPM range)
    int up      = 70;     // governor: busy at or above this % -> the ceiling (the live phx_pm_up default)
    int target  = 50;     // governor: the load to hold (the live phx_pm_target default)
    int stepDown = 300;   // governor: the most the ceiling may fall per tick, MHz (the live phx_pm_step_down)
    int cg      = 0;      // 1: GFX clock gating on
    int periodMs = 100;   // the block's own timer when > 0 (the shell owns the timer and passes 0)
    int tickMs  = 100;    // the period the owner calls smu13Tick() at: mode 1's ~10 s re-assert cadence
    uint16_t pciDeviceId = 0;   // the provider's device id; 0 = unknown (DriverIf handshake is then the only gate)
    // Opt-in STAPM == sPPT == fPPT leveling (debug.phx_pm_power_limit_mw). DEFAULT 0: disabled, and the default
    // path issues ZERO mailbox writes for it. A non-zero value must be inside [15000, 65000] mW or it is refused
    // with BadArgument (never a write). See smu13SetPowerLimit() for the verified-opcode gate.
    int powerLimitMw   = 0;   // the target limit in mW; 0 = disabled
    int powerLimitHold = 0;   // 0 = one-shot write only; 1 = re-apply every ~2 s if the EC overwrites it
};
// ---- the one production binding of the 780M's seven blocks --------------------------------------------------------
// Device::init refuses a block whose ctx is null. Keeping the block list here -- next to the table that registers the
// blocks -- means a shell cannot silently omit one: the earlier v2 shell bound six of seven (SDMA missing), so
// init answered NoResources before start() could publish the service. The shell supplies only what it alone knows.
struct BindParams {
    phx_os_ctx *os = nullptr;
    phx_os_mutex *rlcLock = nullptr;
    const sched::Aperture *aperture = nullptr;
    uint64_t mcBase = 0;
    PmConfig pm{};
    // Item 265: the shell's hardware seam for the GFX11 recovery sequence (BootIo; NULL leaves gfx11::soft_reset as
    // the wave kill alone, which is what block-level tests exercise).
    BootIo *bootIo = nullptr;
};
Status bind780m(Device *dev, const BindParams &p);

struct PmState {
    int      state = 0;       // 1 running; -1 DriverIf mismatch, -2 table page not ours, -3 mailbox, -4 metrics
    int      dpmMin = 0, dpmMax = 0;   // the GFX range the PMFW allows (MHz)
    int      hardMin = 0, softMax = 0; // what is in force
    int      cap = 0;         // the governor's SoftMax
    int      modeApplied = 0;
    uint32_t ticks = 0, updates = 0, errors = 0;
    // The live pmStep()'s SmuMetrics_t fields (smu_pm.py:530-558): instantaneous and averaged clocks, activity,
    // power, temperatures and the per-core C0 mean. Units: MHz, mW, centi-%, centi-C.
    int      gfxclk = 0, gfxclkAvg = 0, busy = 0, busyAvg = 0;
    int      fclkAvg = 0, socclk = 0, memclk = 0;
    int      socketMw = 0, socketMwAvg = 0, coreMwAvg = 0, apuMw = 0, vddMw = 0, socMw = 0;
    int      gfxTemp = 0, socTemp = 0;
    uint16_t throttler = 0;
    ThrottlerDiag throttlerDiag;   // per-boot mask/count/consecutive diagnostics for EDC_GFX vs hard bits
    int      c0 = 0;
    int      vramWasZero = 0;  // the SMU table page was clear before first use
    int      cgState = 0;
    uint32_t cgApplies = 0;
    // ---- the SMU power-limit telemetry the leveling feature reads back (read-only sysctls) ------------------
    // StapmOpnLimit / StapmCurrentLimit of SmuMetrics_t (smu13_driver_if_v13_0_4.h: +88 / +90, uint16_t each).
    // UNIT: WATTS, as the header's //[W] comment says. Verified on the ThinkBook 16 G6+ AHP (PhxBringup
    // 33E38673): debug.phx_pm_stapm_opn_mw reads 54 and debug.phx_pm_stapm_cur_mw reads 50 for a 50 W sustained
    // limit, while CurrentSocketPower beside them is in the tens of thousands (mW). Linux's Phoenix reader
    // (METRICS_SS_APU_SHARE) divides ApuPower[mW] by this field and is an upstream unit bug; Yellow Carp divides
    // ApuPower by 1000 first and agrees with the hardware. The members and their sysctl names keep an _mw suffix
    // ONLY because renaming them would change the shipped kext's UUID; read them as Watts. Raw, unscaled.
    int      stapmOpnMw = 0;      // m.StapmOpnLimit, in W: the STAPM platform limit the PMFW is holding
    int      stapmCurMw = 0;      // m.StapmCurrentLimit, in W: the STAPM limit currently in force
    // ---- Item 267: read-only SMU13 STT / power telemetry (cached SmuMetrics_t fields, no extra polling) -----
    // Every field is copied from the same Metrics transfer step() already performs; zero new SMU mailbox writes.
    // Offsets in SmuMetrics_t (smu13_driver_if_v13_0_4.h, DriverIf 8) are static_asserted in ip/smu13.cpp.
    // Raw uint16 values, unscaled: SkinTemp / CurTemp centi-C; DeviceState / FilterAlphaValue raw; AverageSocketPower
    // mW (the same field as socketMwAvg); Vdd/Soc TDC/EDC raw (the DriverIf 8 header unit is mA).
    int      skinTemp = 0;        // +112, centi-C
    int      deviceState = 0;     // +114, raw PMFW device state
    int      curTemp = 0;         // +116, centi-C
    int      filterAlpha = 0;     // +118, raw filter alpha value
    int      avgSocketMw = 0;     // +136, mW (alias of socketMwAvg)
    int      vddTdc = 0;          // +100, raw (mA)
    int      socTdc = 0;          // +102, raw (mA)
    int      vddEdc = 0;          // +104, raw (mA)
    int      socEdc = 0;          // +106, raw (mA)
    // ---- opt-in power-limit leveling (default 0: nothing is ever sent) --------------------------------------
    // appliedMw is the value a completed SetStapmLimit/SetFastLimit/SetSlowLimit sequence accepted (0 = none).
    // errors counts refused/failed sequences; holdArmed is 1 while the ~2 s re-apply is active, and it is
    // CLEARED on the first mailbox failure so a broken firmware can never be retried in a loop.
    // With the opcode gate closed (the shipped configuration) all four stay 0: nothing is ever applied.
    int      powerLimitAppliedMw = 0;
    uint32_t powerLimitErrors = 0;
    int      powerLimitHoldArmed = 0;
    uint32_t powerLimitWrites = 0;   // mailbox messages this feature has sent (3 per applied sequence)
};

// ---- Smu13's public face: what the shell binds, what dependents ask for ---------------------------------------------
void        smu13Bind(Device *dev, phx_os_ctx *os, const sched::Aperture *aperture, uint64_t mcBase,
                     const PmConfig &cfg, void **ctxOut);
const PmState &smu13State();
PmConfig   &smu13Config();
// One PM tick, owned by the shell's timer: the live pmStep() with the counted PM gate held around it. The
// shell sets PmConfig::periodMs = 0 so the block runs no timer of its own (one timer, one gate). Ok, or
// NotReady when the block is not up / asleep / dead. Takes the SMU leaf lock only, never a lock of higher rank.
Status smu13Tick();
// True while opt-in GFXOFF has AllowGfxOff outstanding: the next PM tick still transfers SMU metrics and runs
// the SMU clock-range policy, but skips cgPolicy (raw reads/writes of RLC/CP/SDMA GC registers) so a parked GFX
// is never touched. Default false, so the default-off path is byte-identical. Shell-only, set from the PM tick.
void smu13SetGfxParked(bool parked);
// PowerUpVcn / PowerDownVcn (the live vcn_power.py: msg 0x07 / 0x06, arg = inst << 16), through the ONE mailbox.
// `ctx` is the Smu13 block's state. Ok / NotReady (the table is not set up) / Faulted (the SMU refused).
Status smuPowerVcn(void *ctx, bool up, uint32_t inst);
// ---- opt-in SMU power-limit leveling: STAPM == sPPT == fPPT, in mW ------------------------------------------------
// debug.phx_pm_power_limit_mw writes through this. `mw` == 0 DISABLES leveling: no message is sent and the
// firmware's current state is left untouched. A non-zero `mw` outside [kPowerLimitMinMw, kPowerLimitMaxMw] is
// refused with BadArgument BEFORE anything is sent (the shell turns that into a logged, counted drop, never an
// EAGAIN -- XNU's sysctl_root() spins forever on EAGAIN).
//
// HARD GATE, and it is currently CLOSED: a valid in-range `mw` answers Unsupported and sends nothing. AMD's
// smu_v13_0_4_ppsmc.h -- the header for this exact IP -- defines no STAPM/fPPT/sPPT setter; its 0x14/0x15/0x16
// are SetSoftMinFclk / SetSoftMinVcn / EnableGfxImu. RyzenAdj sends those same ids for stapm/fast/slow on
// FAM_PHOENIX, which on this part would issue unrelated messages (0x16 would ask the PMFW to power up GFX). No
// authoritative source for this IP agrees on an id, so none is trusted. Only when the gate is opened (with a
// citation, see docs/SMU13-POWER-LEVELING.md) does a valid value send SetStapmLimit, SetFastLimit, SetSlowLimit
// under the one SMU leaf lock, aborting the sequence on the first non-OK response with one error, the re-apply
// disarmed and Faulted returned.
static constexpr int kPowerLimitMinMw = 15000;
static constexpr int kPowerLimitMaxMw = 65000;
Status smu13SetPowerLimit(int mw);

} // namespace phx::ip
} // namespace phx
