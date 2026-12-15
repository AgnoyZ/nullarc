// SPDX-License-Identifier: MIT
// ip/fw_stage_bootstrap.h — bounded, root-only, boot-latched PSP firmware staging (Item #77 Stage 2).
//
// Replaces the bringup5.sh debug-selector half (psp ring/TOC/TMR, the 17 LOAD_IP_FW blobs, AUTOLOAD_RLC and
// the three SMU messages) with one fixed state machine over an injected IO seam. The hardware sequence, the
// firmware table, every offset and every size are constants in this module: there is no caller-supplied
// address, offset, firmware type, opcode or filesystem path anywhere in the kernel API.
//
// Phases (strictly monotonic; Done and Failed are terminal latches):
//   Idle      slot 0 (the TOC, exactly 2304 bytes) is staged sequentially through STAGE_CHUNK
//   Busy      PRELUDE is running: pspDestroy -> pspCreate -> pspLoadToc -> pspSetupTmr
//   TmrReady  slots 1..17 are staged sequentially and loaded one by one through LOAD_ENTRY
//   Done      all 17 entries loaded, AUTOLOAD_RLC and SMU 0x3/0x2/0x16 succeeded, 2 s settle elapsed
//   Failed    a seam error latched; every mutating operation is refused for the rest of the boot
//
// Once Done or Failed is latched, every mutating operation fails closed with Status::Busy (the shell maps that
// to kIOReturnExclusiveAccess / kIOReturnBusy as appropriate) and performs ZERO IO callbacks. Argument and phase
// refusals also perform zero IO and do not latch, so a corrected call can still proceed.
#pragma once

#include <stdint.h>

#include "../os_iface.h"
#include "../phx_err.h"

namespace phx {
namespace ip {

// The proven layout offsets (tools/phxctl/PhxUpstream34Layout.h and bringup5.sh).
static constexpr uint64_t kFwTocOffset     = 0x4000000ull;
static constexpr uint64_t kFwTmrOffset     = 0x8000000ull;
static constexpr uint64_t kFwTmrBytes      = 0x4000000ull;
static constexpr uint64_t kFwBufOffset     = 0x4000000ull;
static constexpr uint64_t kFwBufSize       = 0x1000000ull;
static constexpr uint32_t kFwTocBytes      = 2304u;
static constexpr uint32_t kFwTocFileOffset = 256u;
static constexpr uint32_t kFwChunkMax      = 4096u;
static constexpr uint32_t kFwRingSize      = 0x1100000u;
static constexpr uint32_t kFwEntryCount    = 17u;
static constexpr uint32_t kFwFinalDelayMs  = 2000u;
static constexpr uint32_t kFwTocSlot       = 0u;

static constexpr uint32_t kFwSmuGetDriverIfVersion = 0x03u;
static constexpr uint32_t kFwSmuGetPmfwVersion     = 0x02u;
static constexpr uint32_t kFwSmuEnableGfxImu       = 0x16u;

// One fixed LOAD_IP_FW entry, byte-for-byte the `L` lines of bringup5.sh (slot = entry_index + 1).
struct FwEntry {
    const char *file;        // linux-firmware file name (the CLI reads it; the kernel never sees a path)
    uint32_t fileOffset;     // byte offset inside the file (bringup5.sh's first numeric field)
    uint32_t fwType;         // PSP FW_TYPE
    uint32_t bufOffset;      // offset inside fw_buf (PHX_VRAM_FWBUF_OFF)
    uint32_t size;           // bytes to stage and LOAD_IP_FW
};

// Live geometry derived from the kernel's own framebuffer registers (phx-fb-*).
struct FwStageGeometry {
    uint64_t mcBase = 0;
    uint64_t fbPhys = 0;
    uint64_t fbBytes = 0;
    uint64_t apertureBytes = 0;
    uint64_t tocMc = 0;      // mcBase + kFwTocOffset
    uint64_t tmrMc = 0;      // mcBase + kFwTmrOffset
    uint64_t tmrPa = 0;      // fbPhys + kFwTmrOffset
};

// The injected hardware seam. Every callback is raw hardware work and returns Ok on success. The shell maps a
// non-Ok return to a failure and the state machine latches Failed. No callback holds a core lock; delayMs runs
// with no mutex or GFXOFF hold held.
class FwStageIo {
public:
    virtual ~FwStageIo() {}
    virtual Status writeFwBuf(uint32_t offset, const void *data, uint32_t len) = 0;
    virtual Status pspDestroy() = 0;
    virtual Status pspCreate(uint32_t ringSize) = 0;
    virtual Status pspLoadToc(uint64_t tocMc, uint32_t size) = 0;
    virtual Status pspSetupTmr(uint64_t tmrMc, uint32_t size, uint64_t tmrPa) = 0;
    virtual Status pspLoadIpFw(uint32_t fwType, uint64_t mcAddr, uint32_t size) = 0;
    virtual Status pspAutoloadRlc() = 0;
    virtual Status smuSend(uint32_t msg, uint32_t param) = 0;
    virtual void   delayMs(uint32_t ms) = 0;
};

// Stable selector STATUS words.
enum class FwStagePhase : uint32_t {
    Idle = 0,
    Busy = 1,
    TmrReady = 2,
    Done = 3,
    Failed = 4,
};

enum FwStageStep : uint32_t {
    StepNone = 0,
    StepStageToc = 1,
    StepPrelude = 2,
    StepStageEntry = 3,
    StepLoadEntry = 4,
    StepFinalize = 5,
};

class FwStageBootstrap {
public:
    // Binds the seam and validates the geometry. BadArgument for a null seam; Unsupported for a geometry that
    // is not the proven layout (geometryValid() then stays false and no operation touches the seam).
    Status init(FwStageIo *io, const FwStageGeometry &live);

    // Monotonic state machine. slot 0 is the TOC (Idle only); slots 1..17 are the fixed entries (TmrReady only).
    // Each STAGE_CHUNK must start exactly at the slot's staged byte count and fit inside the entry.
    Status stageChunk(uint32_t slot, uint32_t relOffset, const void *data, uint32_t len);

    // Requires a fully staged TOC (2304 bytes). Runs pspDestroy -> pspCreate(0x1100000) -> pspLoadToc ->
    // pspSetupTmr, then reaches TmrReady. Any seam failure latches Failed.
    Status prelude();

    // Requires TmrReady and a fully staged entry; loads entry index (0..16) once and sets its loaded bit.
    // A duplicate load is refused with Status::Busy (the shell maps that to kIOReturnExclusiveAccess).
    Status loadEntry(uint32_t index);

    // Requires TmrReady and all 17 bits set. Runs pspAutoloadRlc -> SMU 0x3/0 -> 0x2/0 -> 0x16/1, delays 2 s
    // with no lock held, then latches Done.
    Status finalize();

    // Read-only status.
    FwStagePhase phase() const { return phase_; }
    uint32_t loadedMask() const { return loadedMask_; }
    bool geometryValid() const { return geometryValid_; }
    bool ready() const { return ready_; }
    uint32_t lastStep() const { return lastStep_; }
    Status lastError() const { return lastError_; }
    uint32_t tocStaged() const { return staged_[0]; }
    uint32_t stagedBytes(uint32_t slot) const { return slot <= kFwEntryCount ? staged_[slot] : 0u; }
    uint32_t loadedEntries() const;
    bool latched() const { return phase_ == FwStagePhase::Done || phase_ == FwStagePhase::Failed; }

    static FwStageGeometry derive(const FwStageGeometry &live);
    static bool geometryValid(const FwStageGeometry &g);
    static const FwEntry &entry(uint32_t index);
    static const FwEntry *entries();

private:
    bool latchedRefuse() const { return phase_ == FwStagePhase::Done || phase_ == FwStagePhase::Failed; }
    Status fail(Status s, uint32_t step);
    void reset();

    FwStageIo *io_ = nullptr;
    FwStageGeometry geom_{};
    bool ready_ = false;
    bool geometryValid_ = false;
    FwStagePhase phase_ = FwStagePhase::Idle;
    uint32_t loadedMask_ = 0;
    uint32_t staged_[kFwEntryCount + 1] = {};
    uint32_t lastStep_ = StepNone;
    Status lastError_ = Status::Ok;
};

} // namespace ip
} // namespace phx
