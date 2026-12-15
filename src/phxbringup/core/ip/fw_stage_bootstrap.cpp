// SPDX-License-Identifier: MIT
// ip/fw_stage_bootstrap.cpp — the bringup5.sh firmware sequence in a closed, boot-latched state machine.
#include "fw_stage_bootstrap.h"

namespace phx {
namespace ip {

namespace {

// The 17 LOAD_IP_FW entries of tools/phxctl/bringup5.sh, in the exact order and with the exact values.
const FwEntry kEntries[kFwEntryCount] = {
    {"gc_11_0_1_pfp.bin",    256u,   2u,  0x000000u, 263168u},
    {"gc_11_0_1_me.bin",     256u,   1u,  0x100000u, 263168u},
    {"gc_11_0_1_mec.bin",    256u,   4u,  0x200000u, 267008u},
    {"sdma_6_0_1.bin",       256u,   71u, 0x380000u, 17408u},
    {"sdma_6_0_1.bin",       17664u, 72u, 0x3C0000u, 16896u},
    {"gc_11_0_1_mes_2.bin",  256u,   33u, 0x400000u, 135648u},
    {"gc_11_0_1_mes_2.bin",  135904u, 34u, 0x440000u, 131072u},
    {"gc_11_0_1_mes1.bin",   256u,   81u, 0x480000u, 104272u},
    {"gc_11_0_1_mes1.bin",   104528u, 82u, 0x4C0000u, 131072u},
    {"gc_11_0_1_imu.bin",    256u,   68u, 0x500000u, 66048u},
    {"gc_11_0_1_imu.bin",    66304u, 69u, 0x600000u, 66048u},
    {"gc_11_0_1_rlc.bin",    25344u, 20u, 0x700000u, 2560u},
    {"gc_11_0_1_rlc.bin",    27904u, 21u, 0x720000u, 21104u},
    {"gc_11_0_1_rlc.bin",    49008u, 26u, 0x800000u, 66048u},
    {"gc_11_0_1_rlc.bin",    115056u, 48u, 0x840000u, 33280u},
    {"gc_11_0_1_rlc.bin",    148336u, 25u, 0x880000u, 8704u},
    {"gc_11_0_1_rlc.bin",    256u,   8u,  0x300000u, 25088u},
};

constexpr uint32_t kTocBufOffset = 0u;

} // namespace

const FwEntry *FwStageBootstrap::entries() { return kEntries; }

const FwEntry &FwStageBootstrap::entry(uint32_t index) { return kEntries[index < kFwEntryCount ? index : 0u]; }

FwStageGeometry FwStageBootstrap::derive(const FwStageGeometry &live) {
    FwStageGeometry g = live;
    g.tocMc = live.mcBase + kFwTocOffset;
    g.tmrMc = live.mcBase + kFwTmrOffset;
    g.tmrPa = live.fbPhys + kFwTmrOffset;
    return g;
}

bool FwStageBootstrap::geometryValid(const FwStageGeometry &g) {
    // The same contract as tools/phxctl/PhxUpstream34Layout.h phx34_plan: the live 780M layout, and enough
    // address space for the TOC/TMR/fw_buf windows this module writes.
    const uint64_t limit = 1ull << 48;
    if (!g.fbPhys || g.mcBase != 0x8000000000ull || !g.fbBytes) return false;
    if ((g.mcBase | g.fbPhys | g.fbBytes) & 0xffffffull) return false;
    if (g.mcBase >= limit || g.fbPhys >= limit || g.fbBytes > limit - g.mcBase ||
        g.fbBytes > limit - g.fbPhys)
        return false;
    if (g.apertureBytes != 0x10000000ull || g.apertureBytes > g.fbBytes) return false;
    if (kFwTmrOffset + kFwTmrBytes > g.apertureBytes) return false;
    if (kFwBufOffset + kFwBufSize > g.apertureBytes) return false;
    if (g.tocMc != g.mcBase + kFwTocOffset) return false;
    if (g.tmrMc != g.mcBase + kFwTmrOffset) return false;
    if (g.tmrPa != g.fbPhys + kFwTmrOffset) return false;
    return true;
}

void FwStageBootstrap::reset() {
    io_ = nullptr;
    geom_ = FwStageGeometry{};
    ready_ = false;
    geometryValid_ = false;
    phase_ = FwStagePhase::Idle;
    loadedMask_ = 0;
    for (uint32_t i = 0; i <= kFwEntryCount; i++) staged_[i] = 0;
    lastStep_ = StepNone;
    lastError_ = Status::Ok;
}

Status FwStageBootstrap::init(FwStageIo *io, const FwStageGeometry &live) {
    reset();
    if (!io) return Status::BadArgument;
    io_ = io;
    const FwStageGeometry g = derive(live);
    geom_ = g;
    geometryValid_ = geometryValid(g);
    if (!geometryValid_) return Status::Unsupported;
    ready_ = true;
    return Status::Ok;
}

Status FwStageBootstrap::fail(Status s, uint32_t step) {
    if (s == Status::Ok) s = Status::Faulted;
    lastError_ = s;
    lastStep_ = step;
    phase_ = FwStagePhase::Failed;
    return s;
}

uint32_t FwStageBootstrap::loadedEntries() const {
    uint32_t n = 0;
    for (uint32_t i = 0; i < kFwEntryCount; i++) if (loadedMask_ & (1u << i)) n++;
    return n;
}

Status FwStageBootstrap::stageChunk(uint32_t slot, uint32_t relOffset, const void *data, uint32_t len) {
    if (latchedRefuse()) return Status::Busy;    // terminal latch: zero IO, never a second staging pass
    if (!ready_ || !geometryValid_) return Status::Unsupported;
    if (!data || len == 0 || len > kFwChunkMax || slot > kFwEntryCount) return Status::BadArgument;

    uint32_t bufOffset = 0;
    uint32_t size = 0;
    bool toc = false;
    if (slot == kFwTocSlot) {
        if (phase_ != FwStagePhase::Idle) return Status::BadArgument;
        toc = true;
        bufOffset = kTocBufOffset;
        size = kFwTocBytes;
    } else {
        if (phase_ != FwStagePhase::TmrReady) return Status::NotReady;
        const FwEntry &e = kEntries[slot - 1u];
        if (loadedMask_ & (1u << (slot - 1u))) return Status::Busy;
        bufOffset = e.bufOffset;
        size = e.size;
    }
    if (relOffset > size || len > size - relOffset) return Status::BadArgument;
    if (relOffset != staged_[slot]) return Status::BadArgument;   // gap, overlap or out of order

    const uint32_t step = toc ? StepStageToc : StepStageEntry;
    lastStep_ = step;
    const Status r = io_->writeFwBuf(bufOffset + relOffset, data, len);
    if (r != Status::Ok) return fail(r, step);
    staged_[slot] += len;
    return Status::Ok;
}

Status FwStageBootstrap::prelude() {
    if (latchedRefuse()) return Status::Busy;
    if (!ready_ || !geometryValid_) return Status::Unsupported;
    if (phase_ != FwStagePhase::Idle) return Status::Busy;       // one prelude per boot, even while TmrReady
    if (staged_[kFwTocSlot] != kFwTocBytes) return Status::NotReady;

    phase_ = FwStagePhase::Busy;
    lastStep_ = StepPrelude;
    Status r = io_->pspDestroy();
    if (r == Status::Ok) r = io_->pspCreate(kFwRingSize);
    if (r == Status::Ok) r = io_->pspLoadToc(geom_.tocMc, kFwTocBytes);
    if (r == Status::Ok) r = io_->pspSetupTmr(geom_.tmrMc, kFwTmrBytes, geom_.tmrPa);
    if (r != Status::Ok) return fail(r, StepPrelude);
    phase_ = FwStagePhase::TmrReady;
    return Status::Ok;
}

Status FwStageBootstrap::loadEntry(uint32_t index) {
    if (latchedRefuse()) return Status::Busy;
    if (!ready_ || !geometryValid_) return Status::Unsupported;
    if (index >= kFwEntryCount) return Status::BadArgument;
    if (phase_ != FwStagePhase::TmrReady) return Status::NotReady;
    const uint32_t bit = 1u << index;
    if (loadedMask_ & bit) return Status::Busy;                  // duplicate load: refused, zero IO
    const FwEntry &e = kEntries[index];
    if (staged_[index + 1u] != e.size) return Status::NotReady;

    lastStep_ = StepLoadEntry;
    const Status r = io_->pspLoadIpFw(e.fwType, geom_.mcBase + kFwBufOffset + e.bufOffset, e.size);
    if (r != Status::Ok) return fail(r, StepLoadEntry);
    loadedMask_ |= bit;
    return Status::Ok;
}

Status FwStageBootstrap::finalize() {
    if (latchedRefuse()) return Status::Busy;
    if (!ready_ || !geometryValid_) return Status::Unsupported;
    if (phase_ != FwStagePhase::TmrReady) return Status::NotReady;
    if (loadedMask_ != ((1u << kFwEntryCount) - 1u)) return Status::NotReady;

    lastStep_ = StepFinalize;
    Status r = io_->pspAutoloadRlc();
    if (r == Status::Ok) r = io_->smuSend(kFwSmuGetDriverIfVersion, 0u);
    if (r == Status::Ok) r = io_->smuSend(kFwSmuGetPmfwVersion, 0u);
    if (r == Status::Ok) r = io_->smuSend(kFwSmuEnableGfxImu, 1u);
    if (r != Status::Ok) return fail(r, StepFinalize);
    io_->delayMs(kFwFinalDelayMs);   // bringup5.sh's `sleep 2`, with no mutex or GFXOFF hold held
    phase_ = FwStagePhase::Done;
    return Status::Ok;
}

} // namespace ip
} // namespace phx
