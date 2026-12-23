// SPDX-License-Identifier: MIT
// ip/gfx11_reset.cpp — the GFX11 hardware recovery sequence (Item 265). See gfx11_reset.h for the contract, the
// Linux amdgpu references and the in-tree register provenance of every write.
#include "gfx11_reset.h"
#include "csb_gfx11.h"
#include "../phx_vm.h"
#include "../phx_atomic.h"

namespace phx {
namespace ip {

namespace {

constexpr uint32_t mesHeader(uint32_t opcode) {
    return kMesApiTypeScheduler | (opcode << 4) | (kMesApiFrameDwords << 12);
}

uint64_t vramRd64(BootIo *io, uint64_t off) {
    return static_cast<uint64_t>(io->vramRd(off)) | (static_cast<uint64_t>(io->vramRd(off + 4ull)) << 32);
}

void mesRingWrite(BootIo *io, uint32_t at, const uint32_t *pkt) {
    for (uint32_t i = 0; i < kMesApiFrameDwords; i++)
        io->vramWr(kBootSchRingOff + static_cast<uint64_t>((at + i) & (kResetMesDwords - 1u)) * 4ull, pkt[i]);
}

// One legacy queue reset through the MES scheduler ring. Returns Ok only when the MES API completion fence of the
// QUERY_STATUS frame behind the RESET frame arrived within timeoutMs AND the API status word became non-zero.
Status mesResetOne(BootIo *io, uint64_t mcBase, uint32_t queueType, uint32_t doorbellIndex,
                   uint64_t mqdOff, uint64_t wbOff, uint32_t timeoutMs, bool *okOut) {
    *okOut = false;
    // The hardware's current MES scheduler ring wptr (the shadow at SCH_WB+16, written by whoever submitted the
    // last API frame -- the in-kernel bootstrap or userspace mesboot; the layout is the same). A value this code
    // cannot have produced means the ring is not the proven layout: fail closed without writing anything.
    const uint64_t wptr = vramRd64(io, kBootSchWbOff + 16ull);
    if (wptr > 0x10000000ull || (wptr & 63ull) != 0ull) return Status::Faulted;
    uint32_t at = static_cast<uint32_t>(wptr & (kResetMesDwords - 1u));
    // A fresh, strictly increasing QUERY fence value: the previous one sits at SCH_WB+32.
    uint32_t seq = static_cast<uint32_t>(vramRd64(io, kBootSchWbOff + 32ull)) + 1u;
    if (seq == 0u) seq = 1u;
    // Clear the API status slot (SCH_WB+64) first so a stale 1 from the bring-up cannot satisfy the wait.
    for (uint32_t i = 0; i < 4u; i++) io->vramWr(kBootSchWbOff + 64ull + static_cast<uint64_t>(i) * 4ull, 0u);
    uint32_t pkt[kMesApiFrameDwords];
    buildMesResetLegacyFrame(pkt, queueType, doorbellIndex, mcBase + mqdOff, mcBase + wbOff + 16ull,
                             mcBase + kBootSchWbOff + 64ull);
    mesRingWrite(io, at, pkt);
    at = (at + kMesApiFrameDwords) & (kResetMesDwords - 1u);
    // The QUERY_STATUS frame that follows. MES executes API frames in order, so its fence arriving proves the
    // RESET frame ahead of it completed.
    for (uint32_t i = 0; i < kMesApiFrameDwords; i++) pkt[i] = 0u;
    pkt[0] = mesHeader(kMesApiQueryOpcode);
    const uint64_t fenceMc = mcBase + kBootSchWbOff + 32ull;
    pkt[2] = static_cast<uint32_t>(fenceMc);
    pkt[3] = static_cast<uint32_t>(fenceMc >> 32);
    pkt[4] = seq;
    pkt[5] = 0u;
    mesRingWrite(io, at, pkt);
    const uint64_t newWptr = wptr + 2ull * kMesApiFrameDwords;
    io->vramWr(kBootSchWbOff + 16ull, static_cast<uint32_t>(newWptr));
    io->vramWr(kBootSchWbOff + 20ull, static_cast<uint32_t>(newWptr >> 32));
    io->doorbell(static_cast<uint64_t>(kBootDbSched) * 4ull, newWptr);

    // Bounded wait: 1 ms per poll (sleepUs yields in the shell; the offline fake advances its own clock).
    const uint32_t polls = timeoutMs ? timeoutMs : 1u;
    bool fenced = false;
    for (uint32_t i = 0; i < polls; i++) {
        if (static_cast<uint32_t>(vramRd64(io, kBootSchWbOff + 32ull)) == seq) { fenced = true; break; }
        io->sleepUs(1000u);
    }
    if (!fenced) return Status::Timeout;
    if (io->vramRd(kBootSchWbOff + 64ull) == 0u) return Status::Faulted;
    *okOut = true;
    return Status::Ok;
}

// GRBM soft reset of CP + GFX, inside RLC safe mode (Linux amdgpu gfx_v11_0_soft_reset; register offsets in
// gfx11_reset.h). Enters safe mode exactly as the verified gfxKillWaves does, writes the CP|GFX reset bits, clears
// them, and polls the register until the self-clearing bits read 0. The safe mode is always left, even on failure.
Status grbmSoftReset(phx_os_ctx *os, phx_os_mutex *rlcLock, BootIo *io) {
    if (!os || !io) return Status::NotReady;
    if (rlcLock) phx_os_mutex_lock(rlcLock);
    const uint32_t mask = kGrbmSoftResetCp | kGrbmSoftResetGfx;
    io->wr(kResetRegRlcSafeMode, 0x3u);   // CMD | MESSAGE 1: enter
    bool safe = false;
    for (uint32_t i = 0; i < 1000u; i++) {
        if ((io->rd(kResetRegRlcSafeMode) & 1u) == 0u) { safe = true; break; }
        io->delayUs(1u);
    }
    Status r = Status::Ok;
    if (!safe) {
        r = Status::Timeout;   // RLC does not answer: writing GRBM_SOFT_RESET now is not permitted -> fail closed
    } else {
        io->wr(kResetRegGrbmSoftReset, mask);
        io->delayUs(50u);
        io->wr(kResetRegGrbmSoftReset, 0u);
        bool cleared = false;
        for (uint32_t i = 0; i < 100u; i++) {
            if ((io->rd(kResetRegGrbmSoftReset) & mask) == 0u) { cleared = true; break; }
            io->delayUs(10u);
        }
        if (!cleared) r = Status::Timeout;
    }
    io->wr(kResetRegRlcSafeMode, 0x1u);   // CMD, MESSAGE 0: exit (always)
    if (rlcLock) phx_os_mutex_unlock(rlcLock);
    return r;
}

} // namespace

Gfx11ResetInputs gfx11DefaultResetInputs(uint64_t mcBase) {
    Gfx11ResetInputs in{};
    in.mcBase = mcBase;
    return in;
}

void buildMesResetLegacyFrame(uint32_t pkt[kMesApiFrameDwords], uint32_t queueType, uint32_t doorbellIndex,
                              uint64_t mqdMc, uint64_t wptrMc, uint64_t statusMc) {
    for (uint32_t i = 0; i < kMesApiFrameDwords; i++) pkt[i] = 0u;
    pkt[0] = mesHeader(kMesApiResetOpcode);
    pkt[1] = kMesResetFlagQueueOnly | kMesResetFlagLegacyGfx;
    pkt[kResetMesDwDoorbell] = doorbellIndex;
    pkt[kResetMesDwQueueType] = queueType;
    pkt[kResetMesDwPipeIdLp] = 0u;
    pkt[kResetMesDwQueueIdLp] = 0u;
    pkt[kResetMesDwVmidIdLp] = 0u;
    pkt[kResetMesDwMqdLp] = static_cast<uint32_t>(mqdMc);
    pkt[kResetMesDwMqdLp + 1u] = static_cast<uint32_t>(mqdMc >> 32);
    pkt[kResetMesDwDoorbellLp] = doorbellIndex;
    pkt[kResetMesDwWptrLp] = static_cast<uint32_t>(wptrMc);
    pkt[kResetMesDwWptrLp + 1u] = static_cast<uint32_t>(wptrMc >> 32);
    // MES_API_STATUS { fence_addr, fence_value } at dw[24..27]: MES stores fence_value=1 at fence_addr when the
    // API completes. Same completion convention as mes11_bootstrap's mesSubmit.
    pkt[kResetMesDwApiStatus] = static_cast<uint32_t>(statusMc);
    pkt[kResetMesDwApiStatus + 1u] = static_cast<uint32_t>(statusMc >> 32);
    pkt[kResetMesDwApiStatus + 2u] = 1u;
    pkt[kResetMesDwApiStatus + 3u] = 0u;
}

Status gfx11HardwareReset(phx_os_ctx *os, phx_os_mutex *rlcLock, BootIo *io, const Gfx11ResetInputs &in,
                          Gfx11ResetOutcome *out) {
    if (!out) return Status::BadArgument;
    Gfx11ResetOutcome o{};
    o.status = Status::NotReady;
    *out = o;
    if (!os || !io) { *out = o; return Status::NotReady; }
    if (in.mcBase != 0x8000000000ull) { o.status = Status::BadArgument; *out = o; return Status::BadArgument; }

    // ---- 1. fences: capture the hardware state, clear the latched GCVM protection fault (write-one-to-clear) ----
    o.stage = static_cast<uint32_t>(Gfx11ResetStage::Faults);
    o.grbmStatus = io->rd(kResetRegGrbmStatus);
    o.grbmStatus2 = io->rd(kResetRegGrbmStatus2);
    o.cpStat = io->rd(kResetRegCpStat);
    o.rlcStat = io->rd(kResetRegRlcStat);
    o.faultStatus = io->rd(kResetRegVmFaultStatus);
    o.faultAddr = static_cast<uint64_t>(io->rd(kResetRegVmFaultAddrLo)) |
                  (static_cast<uint64_t>(io->rd(kResetRegVmFaultAddrHi)) << 32);
    if (o.faultStatus != 0u) io->wr(kResetRegVmFaultStatus, o.faultStatus);   // W1C: write back the latched bits

    // ---- 2. MES legacy-queue reset (the preferred path; the queues are MES legacy KQs) ---------------------------
    o.stage = static_cast<uint32_t>(Gfx11ResetStage::Mes);
    bool mesOk = false;
    bool mesGfx = false, mesCmp = false;
    const Status cmpSt = mesResetOne(io, in.mcBase, kMesQueueTypeCompute, in.cmpDoorbell, in.cmpMqdOff, in.cmpWbOff,
                                     in.mesTimeoutMs, &mesCmp);
    const Status gfxSt = mesResetOne(io, in.mcBase, kMesQueueTypeGfx, in.gfxDoorbell, in.gfxMqdOff, in.gfxWbOff,
                                     in.mesTimeoutMs, &mesGfx);
    mesOk = (cmpSt == Status::Ok && mesCmp) && (gfxSt == Status::Ok && mesGfx);
    o.mesResetOk = mesOk ? 1u : 0u;

    // ---- 3. GRBM soft reset of CP + GFX, ONLY when the MES reset was refused or unavailable ---------------------
    if (!mesOk) {
        o.stage = static_cast<uint32_t>(Gfx11ResetStage::Grbm);
        const Status gr = grbmSoftReset(os, rlcLock, io);
        if (gr != Status::Ok) {
            o.status = gr;
            *out = o;
            return gr;
        }
        o.grbmResetUsed = 1u;
    }

    // ---- 4. GCVM TLB: flush every hardware VMID now that the engines are out of reset ---------------------------
    o.stage = static_cast<uint32_t>(Gfx11ResetStage::Tlb);
    for (uint32_t vmid = vm::kFirstHwVmid; vmid < vm::kFirstHwVmid + vm::kNumHwVmids; vmid++) {
        const Status t = vm::tlbFlush(os, vmid);
        if (t == Status::Ok) o.tlbFlushed++;
        else o.tlbFailures++;
    }
    if (o.tlbFailures != 0u) {
        // A VMID whose invalidation never acked has stale translations: resuming the ring on them is not safe.
        o.status = Status::Timeout;
        *out = o;
        return Status::Timeout;
    }

    // ---- 5. re-emit the RLC clear-state preamble at the head of the gfx ring -------------------------------------
    o.stage = static_cast<uint32_t>(Gfx11ResetStage::Preamble);
    if (in.gfxRingOff + static_cast<uint64_t>(kBootCsbDwords) * 4ull > kBootMaxOff) {
        o.status = Status::BadArgument;
        *out = o;
        return Status::BadArgument;
    }
    for (uint32_t i = 0; i < kBootCsbDwords; i++)
        io->vramWr(in.gfxRingOff + static_cast<uint64_t>(i) * 4ull, kBootCsbGfx11[i]);
    o.gfxPreambleDwords = kBootCsbDwords;
    o.gfxWptrAfter = kBootCsbDwords;

    // ---- 6. post-reset snapshot for telemetry; return ------------------------------------------------------------------
    o.grbmStatusPost = io->rd(kResetRegGrbmStatus);
    o.cpStatPost = io->rd(kResetRegCpStat);
    o.stage = static_cast<uint32_t>(Gfx11ResetStage::Done);
    o.status = Status::Ok;
    *out = o;
    return Status::Ok;
}

} // namespace ip
} // namespace phx
