// SPDX-License-Identifier: MIT
// ip/mes11_bootstrap.h — the one-shot, in-kernel MES/KIQ/GART/queue bring-up (Item #77, B-35 / KI-05).
//
// The live boot path drives tools/phxctl/mesboot through the root-only *debug* selectors (102 VRAM read, 108
// arbitrary MMIO write, 109 arbitrary VRAM write, 110 doorbell, 111 sysmem, 112 adopt queue). Because those
// selectors are compiled behind phxdebug=1, the only way to bring the GPU's queues up was to leave phxdebug=1 in
// boot-args for the whole uptime -- which exposes arbitrary root MMIO/VRAM writes for the life of the machine.
//
// This module owns the exact same hardware sequence as tools/phxctl/mesboot.c in pure C++ over an injected IO seam
// (the GfxoffIo pattern: the algorithm is testable, the shell owns the BAR mappings), so the kernel can perform it
// once, at boot, without a single user-supplied register, VRAM address, doorbell or payload:
//
//   full.sh prelude (0x0DE0 = 1, 0xA802 = 0, 0xA803 = 0x01000000)
//   gart()                GART PTE table + GCVM L2 / invalidation / per-VMID SH_MEM config
//   mes_start()           CP_MES_CNTL pipe reset/active + the MES ucode base
//   kiq init              RLC_CP_SCHEDULERS, the KIQ MQD + HQD (me3 pipe1 queue0)
//   linux_cp_init()       B-34: CP_MEC_DOORBELL_RANGE 0x0..0x450, CP_MAX_CONTEXT 7, CP_DEVICE_ID 1 (BEFORE queues)
//   sdma_unhalt()         OPT-IN ONLY (flags bit 0): the MESBOOT_SDMA experiment, verified and fail-closed
//   sched init            the MES scheduler pipe's MQD + HQD (me3 pipe0 queue0)
//   SET_HW_RESOURCES      the MES API frame through the scheduler ring (masks from Linux's dmesg on this APU)
//   ADD_QUEUE(compute)    MES maps the legacy compute KQ (doorbell 6)
//   ADD_QUEUE(gfx)        MES maps the legacy gfx KQ (doorbell 0x116) after the RLC clear-state preamble
//
// Security properties enforced HERE, so they hold for every caller:
//   * the geometry is validated before the first write and a mismatch is refused with zero writes;
//   * `bootstrap()` latches on its FIRST call, before the first register write, so a second call can never
//     re-program a live GPU (the shell additionally serialises concurrent callers and returns EBUSY/Exclusive);
//   * the only input is a bounded flag word: 0 (the safe default) or UnhaltSdma. Unknown bits are refused;
//   * there is no address, offset, opcode or payload parameter anywhere in the API.
#pragma once

#include <stdint.h>

#include "../os_iface.h"
#include "../phx_err.h"

namespace phx {
namespace ip {

// The one optional, audited flag. mesboot's MESBOOT_SDMA: SDMA0 stays HALTED unless this is explicitly set, because
// the ACEMAGIC RX16 reset three times with it running and the cause is still unknown (mesboot.c sdma_unhalt).
static constexpr uint32_t kBootFlagUnhaltSdma = 1u << 0;
static constexpr uint32_t kBootFlagsKnown    = kBootFlagUnhaltSdma;

// The proven VRAM layout (tools/phxctl/mesboot.c and PhxUpstream34Layout.h). Every offset is inside the BAR0
// aperture; init() refuses a geometry that cannot hold them.
static constexpr uint64_t kBootGartVa      = 0x7FFF00000000ull;   // GART_VA: context-0 VA window
static constexpr uint64_t kBootGartPtOff   = 0x2400000ull;        // GART_PT: the flat PTE table
static constexpr uint64_t kBootGartEntries = 32768ull;            // GART_N
static constexpr uint64_t kBootDefaultOff  = 0x2440000ull;        // the dedicated zero page after the table
static constexpr uint64_t kBootPageBytes   = 4096ull;
static constexpr uint64_t kBootKiqRingOff  = 0x2500000ull;        // 4 KiB
static constexpr uint64_t kBootKiqWbOff    = 0x2501000ull;
static constexpr uint64_t kBootKiqMqdOff   = 0x2502000ull;        // 2 KiB
static constexpr uint64_t kBootKiqEopOff   = 0x2503000ull;
static constexpr uint64_t kBootSchRingOff  = 0x2510000ull;        // 4 KiB
static constexpr uint64_t kBootSchWbOff    = 0x2511000ull;
static constexpr uint64_t kBootSchMqdOff   = 0x2512000ull;
static constexpr uint64_t kBootSchEopOff   = 0x2513000ull;
static constexpr uint64_t kBootCmpRingOff  = 0x2540000ull;        // 4 KiB
static constexpr uint64_t kBootCmpWbOff    = 0x2541000ull;
static constexpr uint64_t kBootCmpMqdOff   = 0x2542000ull;
static constexpr uint64_t kBootCmpEopOff   = 0x2543000ull;
static constexpr uint64_t kBootCmpFenceOff = 0x2550000ull;        // the adopted compute queue's fence page
static constexpr uint64_t kBootGfxRingOff  = 0x2570000ull;        // 8 KiB (2048 dw)
static constexpr uint64_t kBootGfxRingDw   = 2048ull;
static constexpr uint64_t kBootGfxWbOff    = 0x2574000ull;
static constexpr uint64_t kBootGfxMqdOff   = 0x2575000ull;
static constexpr uint64_t kBootGfxCsbOff   = 0x2576000ull;
static constexpr uint64_t kBootGfxFenceOff = 0x2580000ull;
static constexpr uint32_t kBootCsbDwords   = 960u;
static constexpr uint64_t kBootMaxOff      = 0x2600000ull;        // the whole layout lives below this offset

// Queue doorbells (dword indexes in BAR2; the doorbell BYTE offset is four times each).
static constexpr uint32_t kBootDbCompute   = 6u;
static constexpr uint32_t kBootDbSched     = 0x16u;
static constexpr uint32_t kBootDbKiq       = 0x18u;
static constexpr uint32_t kBootDbGfx       = 0x116u;

// ---- geometry the shell publishes (read from the live registers at start) -------------------------------------------
// The layout contract tools/phxctl/PhxUpstream34Layout.h proves on the 780M. init() checks the derived fields, so a
// device whose registers disagree fails closed before any write.
struct BootGeometry {
    uint64_t mcBase = 0;             // phx-fb-mc-base
    uint64_t fbPhys = 0;             // phx-fb-phys
    uint64_t fbBytes = 0;            // phx-fb-size
    uint64_t apertureBytes = 0;      // phx-fb-aper-len (BAR0)
    uint64_t tablePhysical = 0;      // fbPhys + kBootGartPtOff
    uint64_t defaultPhysical = 0;    // fbPhys + kBootDefaultOff
    uint64_t tmrPhysical = 0;        // fbPhys + 0x8000000 (layout TMR; reported, not written here)
    uint32_t systemLow = 0;          // mcBase >> 18
    uint32_t systemHigh = 0;         // (mcBase + fbBytes - 1) >> 18
};

// One ADOPTED queue's geometry, as the shell hands it to Scheduler::adopt after bootstrap() succeeds.
struct BootQueue {
    uint64_t ringOff = 0;            // VRAM byte offset
    uint64_t ringDw = 0;
    uint64_t wbOff = 0;              // +0 rptr, +16 wptr shadow
    uint64_t dbByte = 0;             // BAR2 byte offset
    uint64_t wptr = 0;               // starting write pointer (dwords)
    uint64_t fenceOff = 0;           // VRAM fence page
};

// ---- the hardware seam ---------------------------------------------------------------------------------------------
// Every callback is raw hardware work. The shell implements it over the BAR0/BAR2 mappings and the MMIO backend;
// the offline tests implement it over a recording fake. No callback may take a lock of rank above NONE (the shell
// calls it with the GFXOFF hold only), and sleepUs is allowed to sleep (no mutex is held).
class BootIo {
public:
    virtual ~BootIo() {}
    virtual uint32_t rd(uint32_t reg) = 0;
    virtual void     wr(uint32_t reg, uint32_t value) = 0;
    virtual void     vramWr(uint64_t byteOff, uint32_t value) = 0;
    virtual uint32_t vramRd(uint64_t byteOff) = 0;
    virtual void     doorbell(uint64_t byteOff, uint64_t value) = 0;
    virtual void     delayUs(uint32_t us) = 0;      // bounded spin (register settle)
    virtual void     sleepUs(uint32_t us) = 0;      // yield (the multi-millisecond waits)
};

// Why bootstrap() refused, before it could write anything. The shell maps NotRoot to kIOReturnNotPrivileged and
// AlreadyLatched to kIOReturnExclusiveAccess/kIOReturnBusy.
enum class BootAccess : uint8_t {
    Ok = 0,
    NotReady = 1,        // init() was never called or the geometry was refused
    NotRoot = 2,         // root-only, exactly like selector 125 (vcnStageFw)
    AlreadyLatched = 3,  // one-shot: this boot already ran (or failed) the sequence
    BadFlags = 4,        // an unknown flag bit; fail closed, never mask it
};

// The pure access predicate (tested offline): root, not yet latched, only known flags.
inline BootAccess bootAccess(bool root, bool latched, uint32_t flags) {
    if (!root) return BootAccess::NotRoot;
    if (flags & ~kBootFlagsKnown) return BootAccess::BadFlags;
    if (latched) return BootAccess::AlreadyLatched;
    return BootAccess::Ok;
}

class MesBootstrap {
public:
    // Phase the sequence reached (published for diagnostics; stable numbers).
    enum class Phase : uint32_t {
        None = 0, Gart = 1, Mes = 2, Kiq = 3, CpInit = 4, Sched = 5, HwResources = 6,
        Compute = 7, Gfx = 8, Done = 9,
    };

    // Binds the IO seam and validates the geometry. BadArgument (with no callback invoked) when the geometry is
    // not the proven layout; the caller must not bootstrap on a refused object.
    Status init(BootIo *io, const BootGeometry &g);
    bool   ready() const { return ready_; }
    const BootGeometry &geometry() const { return geom_; }

    // One-shot. Returns:
    //   Ok          both queues programmed (the caller then ADOPTS them into its scheduler)
    //   Unsupported not root
    //   Busy        already latched this boot (success OR failure) -- never a second MES program
    //   BadArgument an unknown flag bit
    //   NotReady    init() did not succeed
    //   NotReady/Timeout/Faulted from a phase (latched; `phase()` names where)
    //   the underlying failure status
    Status bootstrap(uint32_t flags, bool root);

    bool     latched() const { return latched_; }
    bool     succeeded() const { return succeeded_; }
    // False only when the audited SDMA opt-in was requested and its read-back did not take (SDMA0 was put back in
    // halt, exactly like mesboot, and the rest of the bring-up continued). True when it was not requested at all.
    bool     sdmaVerified() const { return sdmaVerified_; }
    Phase    phase() const { return phase_; }
    uint32_t writes() const { return writes_; }
    uint32_t vramWrites() const { return vramWrites_; }
    uint32_t doorbells() const { return doorbells_; }
    uint32_t mesFence() const { return lastFence_; }

    BootQueue computeQueue() const;
    BootQueue gfxQueue() const;

    // The expected geometry, derived from one live geometry -- used by init() and by the parity tests.
    static BootGeometry derive(const BootGeometry &live);
    static bool geometryValid(const BootGeometry &g);

private:
    Status prelude();
    Status gart();
    Status mesStart();
    Status kiqInit();
    Status linuxCpInit();
    Status sdmaUnhalt();
    Status schedInit();
    Status setHwResources();
    Status addComputeQueue();
    Status addGfxQueue();
    Status fail(Status s, Phase p) { phase_ = p; return s; }

    // Helpers. No allocation, no STL, no OS calls.
    uint64_t va(uint64_t off) const { return geom_.mcBase + off; }
    void     grbmSelect(uint32_t me, uint32_t pipe, uint32_t queue, uint32_t vmid);
    void     zeroVram(uint64_t off, uint32_t dwords);
    void     mqdBuild(uint64_t mqdOff, uint64_t ringOff, uint64_t wbOff, uint64_t eopOff, uint32_t dbIndex,
                      bool doorbell);
    void     hqdProgram(uint32_t me, uint32_t pipe, uint64_t mqdOff, uint64_t ringOff, uint64_t wbOff, uint32_t pq,
                        uint32_t db);
    static uint32_t ringPq();
    Status   mesSubmit(uint32_t *pkt, uint32_t apiStatusDw);
    Status   waitFence(uint32_t seq, uint32_t *statusOut);

    BootIo      *io_ = nullptr;
    BootGeometry geom_{};
    bool         ready_ = false;
    bool         latched_ = false;
    bool         succeeded_ = false;
    bool         sdmaVerified_ = true;
    Phase        phase_ = Phase::None;
    uint32_t     flags_ = 0;
    uint32_t     schWptr_ = 0;
    uint32_t     seq_ = 0;
    uint32_t     lastFence_ = 0;
    uint32_t     writes_ = 0, vramWrites_ = 0, doorbells_ = 0;
};

} // namespace phx::ip
} // namespace phx
