// SPDX-License-Identifier: MIT
// test_gfx11_reset.cpp — Item 265: the GFX11 (Phoenix GC 11.0.1) hardware recovery sequence behind the scheduler's
// stage-3 soft reset, driven over a recording BootIo fake. No GPU, no IOKit, no MMIO: the fake owns the BAR0
// VRAM image, the MMIO registers and the MES scheduler ring model.
//
// Pinned behaviour:
//   1. buildMesResetLegacyFrame lays out MESAPI__RESET exactly as tools/phxctl/mes_v11_api_def.h defines it
//      (offsetof static_asserts against the real header: header/type/opcode/dwsize, flags, doorbell_offset,
//      queue_type, lp pipe/queue/vmid, mqd/wptr 64-bit fields, api_status at dw24);
//   2. MES success path: one RESET frame per legacy queue (compute first, then gfx) at the MES scheduler ring's
//      current wptr, each followed by a QUERY_STATUS frame; the QUERY fence and the API status complete them ->
//      Ok, mesResetOk=1, no GRBM reset, the GCVM fault status was cleared (W1C), all 8 VMIDs TLB-flushed, the gfx
//      clear-state preamble written verbatim and wptrAfter = 960; the scheduler plan keeps that prefix;
//   3. MES timeout/refusal -> GRBM fallback: RLC safe mode enter (0xA980 = 0x3), GRBM_SOFT_RESET = 0x3 (CP|GFX),
//      0, poll to self-clear, exit (0x1); grbmResetUsed=1;
//   4. GRBM reset bit never clears -> Timeout (fail closed), safe mode still exited;
//   5. RLC safe mode never acks -> Timeout and GRBM_SOFT_RESET is NOT written;
//   6. TLB invalidation ack timeout -> Timeout (fail closed), preamble NOT written;
//   7. bad geometry (mcBase != 0x8000000000) -> BadArgument with zero hardware writes;
//   8. gfx11Ops().soft_reset routes through the sequence (and keeps the live killWaves counter semantics).
#include <stdint.h>
#include <stddef.h>
#include <cstdio>
#include <map>
#include <vector>
#include "sched_fixture.h"
#include "ip/csb_gfx11.h"
extern "C" {
#include "../../tools/phxctl/mes_v11_api_def.h"
}

using namespace phx;
using namespace phx::test;

// ---- the frame layout IS the in-tree Linux header's --------------------------------------------------------------
static_assert(MES_SCH_API_RESET == 8, "MES_SCH_API_RESET");
static_assert(API_FRAME_SIZE_IN_DWORDS == 64, "64-dword MES API frame");
static_assert(MES_API_TYPE_SCHEDULER == 1, "MES_API_TYPE_SCHEDULER");
static_assert(MES_QUEUE_TYPE_GFX == 0 && MES_QUEUE_TYPE_COMPUTE == 1, "MES_QUEUE_TYPE_*");
static_assert(sizeof(union MESAPI__RESET) == 256, "MESAPI__RESET is a 64-dword frame");
static_assert(offsetof(union MESAPI__RESET, doorbell_offset) == ip::kResetMesDwDoorbell * 4, "doorbell_offset");
static_assert(offsetof(union MESAPI__RESET, queue_type) == ip::kResetMesDwQueueType * 4, "queue_type");
static_assert(offsetof(union MESAPI__RESET, pipe_id_lp) == ip::kResetMesDwPipeIdLp * 4, "pipe_id_lp");
static_assert(offsetof(union MESAPI__RESET, queue_id_lp) == ip::kResetMesDwQueueIdLp * 4, "queue_id_lp");
static_assert(offsetof(union MESAPI__RESET, vmid_id_lp) == ip::kResetMesDwVmidIdLp * 4, "vmid_id_lp");
static_assert(offsetof(union MESAPI__RESET, mqd_mc_addr_lp) == ip::kResetMesDwMqdLp * 4, "mqd_mc_addr_lp");
static_assert(offsetof(union MESAPI__RESET, doorbell_offset_lp) == ip::kResetMesDwDoorbellLp * 4, "doorbell_offset_lp");
static_assert(offsetof(union MESAPI__RESET, wptr_addr_lp) == ip::kResetMesDwWptrLp * 4, "wptr_addr_lp");
static_assert(offsetof(union MESAPI__RESET, api_status) == ip::kResetMesDwApiStatus * 4, "api_status at dw24");

struct FakeBootIo final : ip::BootIo {
    std::map<uint64_t, uint32_t> vram;                  // sparse BAR0 VRAM image (byte offset -> dword)
    std::vector<std::pair<uint32_t, uint32_t>> writes;  // every MMIO write, in order
    std::map<uint32_t, uint32_t> regs;                  // MMIO register state
    std::vector<std::pair<uint64_t, uint64_t>> bells;   // doorbell (byteOff, value)
    uint32_t delayCalls = 0, sleepCalls = 0, sleepUsTotal = 0;
    bool mesRespond = true;       // the fake MES consumes the RESET/QUERY frames
    bool rlcStuck = false;        // RLC_SAFE_MODE never acks
    bool grbmStuck = false;       // GRBM_SOFT_RESET bits never self-clear
    uint32_t grbmPending = 0;
    uint64_t mcBase = 0x8000000000ull;
    // model of the MES scheduler ring: at the doorbell, the last two 64-dword frames are the RESET and the QUERY.
    void consumeMes(uint32_t ringDw) {
        const uint64_t wb = ip::kBootSchWbOff;
        const uint64_t ring = ip::kBootSchRingOff;
        const uint64_t wptr = (uint64_t)vram[wb + 16] | ((uint64_t)vram[wb + 20] << 32);
        if (wptr < 128) return;
        uint32_t f1[64], f2[64];
        const uint32_t at1 = (uint32_t)((wptr - 128) & (ringDw - 1));
        const uint32_t at2 = (uint32_t)((wptr - 64) & (ringDw - 1));
        for (uint32_t i = 0; i < 64; i++) {
            f1[i] = vram.count(ring + ((at1 + i) & (ringDw - 1)) * 4) ? vram[ring + ((at1 + i) & (ringDw - 1)) * 4] : 0;
            f2[i] = vram.count(ring + ((at2 + i) & (ringDw - 1)) * 4) ? vram[ring + ((at2 + i) & (ringDw - 1)) * 4] : 0;
        }
        resetFrames.push_back(std::vector<uint32_t>(f1, f1 + 64));
        queryFrames.push_back(std::vector<uint32_t>(f2, f2 + 64));
        // MES stores the api_status fence_value at fence_addr and then the QUERY's fence value.
        const uint64_t stAddr = ((uint64_t)f1[25] << 32) | f1[24];
        if (stAddr >= mcBase) vram[stAddr - mcBase] = f1[26];
        const uint64_t fenceAddr = ((uint64_t)f2[3] << 32) | f2[2];
        if (fenceAddr >= mcBase) vram[fenceAddr - mcBase] = f2[4];
    }
    std::vector<std::vector<uint32_t>> resetFrames, queryFrames;
    uint32_t rd(uint32_t reg) override {
        if (reg == ip::kResetRegRlcSafeMode) return rlcStuck ? 1u : 0u;
        if (reg == ip::kResetRegGrbmSoftReset) return grbmPending;
        auto it = regs.find(reg);
        return it == regs.end() ? 0u : it->second;
    }
    void wr(uint32_t reg, uint32_t value) override {
        writes.push_back({reg, value});
        if (reg == ip::kResetRegGrbmSoftReset) {
            if (value == 0u || grbmStuck) grbmPending = grbmStuck ? (kGrbmBits) : 0u;
            else grbmPending = value;
        } else if (reg != ip::kResetRegRlcSafeMode) {
            regs[reg] = value;
        }
    }
    static constexpr uint32_t kGrbmBits = ip::kGrbmSoftResetCp | ip::kGrbmSoftResetGfx;
    void vramWr(uint64_t off, uint32_t v) override { vram[off] = v; }
    uint32_t vramRd(uint64_t off) override { auto it = vram.find(off); return it == vram.end() ? 0u : it->second; }
    void doorbell(uint64_t byteOff, uint64_t value) override {
        bells.push_back({byteOff, value});
        if (byteOff == (uint64_t)ip::kBootDbSched * 4ull && mesRespond) consumeMes(ip::kResetMesDwords);
    }
    void delayUs(uint32_t us) override { delayCalls++; sleepUsTotal += us; }
    void sleepUs(uint32_t us) override { sleepCalls++; sleepUsTotal += us; }
};

static bool hasWrite(const FakeBootIo &io, uint32_t reg, uint32_t val, size_t *atOut = nullptr) {
    for (size_t i = 0; i < io.writes.size(); i++)
        if (io.writes[i].first == reg && io.writes[i].second == val) {
            if (atOut) *atOut = i;
            return true;
        }
    return false;
}
static bool hasAnyWrite(const FakeBootIo &io, uint32_t reg) {
    for (const auto &w : io.writes) if (w.first == reg) return true;
    return false;
}

static void testFrameMatchesHeader() {
    uint32_t pkt[ip::kMesApiFrameDwords];
    ip::buildMesResetLegacyFrame(pkt, ip::kMesQueueTypeGfx, ip::kBootDbGfx, 0x8000000002575000ull,
                                 0x8000000002574010ull, 0x8000000002511040ull);
    CHECK_EQ(pkt[0], ip::kMesApiTypeScheduler | (ip::kMesApiResetOpcode << 4) | (ip::kMesApiFrameDwords << 12));
    // flags: reset_queue_only (bit0) | reset_legacy_gfx (bit3) -- checked against the header's own bitfields
    CHECK_EQ(pkt[1], ip::kMesResetFlagQueueOnly | ip::kMesResetFlagLegacyGfx);
    {
        union MESAPI__RESET u;
        memset(&u, 0, sizeof u);
        u.reset_queue_only = 1;
        CHECK_EQ(u.max_dwords_in_api[1] & 1u, ip::kMesResetFlagQueueOnly);
        u.max_dwords_in_api[1] = 0;
        u.reset_legacy_gfx = 1;
        CHECK_EQ(u.max_dwords_in_api[1] & (1u << 3), ip::kMesResetFlagLegacyGfx);
    }
    CHECK_EQ(pkt[ip::kResetMesDwDoorbell], ip::kBootDbGfx);
    CHECK_EQ(pkt[ip::kResetMesDwQueueType], ip::kMesQueueTypeGfx);
    CHECK_EQ(pkt[ip::kResetMesDwPipeIdLp], 0u);
    CHECK_EQ(pkt[ip::kResetMesDwQueueIdLp], 0u);
    CHECK_EQ(pkt[ip::kResetMesDwVmidIdLp], 0u);
    CHECK_EQ(pkt[ip::kResetMesDwMqdLp], 0x02575000u);
    CHECK_EQ(pkt[ip::kResetMesDwMqdLp + 1u], 0x80000000u);
    CHECK_EQ(pkt[ip::kResetMesDwDoorbellLp], ip::kBootDbGfx);
    CHECK_EQ(pkt[ip::kResetMesDwWptrLp], 0x02574010u);
    CHECK_EQ(pkt[ip::kResetMesDwWptrLp + 1u], 0x80000000u);
    CHECK_EQ(pkt[ip::kResetMesDwApiStatus], 0x02511040u);
    CHECK_EQ(pkt[ip::kResetMesDwApiStatus + 1u], 0x80000000u);
    CHECK_EQ(pkt[ip::kResetMesDwApiStatus + 2u], 1u);
    CHECK_EQ(pkt[ip::kResetMesDwApiStatus + 3u], 0u);
    for (uint32_t i = 0; i < 64; i++)
        if (i != 0 && i != 1 && i != 4 && i != 7 && i != 8 && i != 9 && i != 10 && i != 11 && i != 12 && i != 13 &&
            i != 14 && i != 15 && i != 24 && i != 25 && i != 26 && i != 27)
            CHECK_EQ(pkt[i], 0u);
}

static phx_os_ctx *makeOs(bool tlbAck) {
    struct phx_os_pci_info info{};
    info.bar5_len = 256ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 16;
    phx_os_sim_configure(os, &cfg);
    if (tlbAck)
        phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    return os;
}

static void seedMesRing(FakeBootIo &io) {
    // what the bring-up left behind: 3 API frames (SET_HW_RSRC, ADD_QUEUE x2) = wptr 384, QUERY fence 3.
    io.vram[ip::kBootSchWbOff + 16] = 384u;
    io.vram[ip::kBootSchWbOff + 20] = 0u;
    io.vram[ip::kBootSchWbOff + 32] = 3u;
    io.vram[ip::kBootSchWbOff + 36] = 0u;
    io.vram[ip::kBootSchWbOff + 64] = 1u;   // the last ADD_QUEUE's status
}

static void testMesSuccess() {
    phx_os_ctx *os = makeOs(true);
    phx_os_mutex *rlc = phx_os_mutex_alloc(os, "rlc", PHX_OS_RANK_RLC);
    FakeBootIo io;
    seedMesRing(io);
    io.regs[ip::kResetRegVmFaultStatus] = 0x00000001u;   // a latched protection fault to clear
    io.regs[ip::kResetRegVmFaultAddrLo] = 0x12345000u;
    io.regs[ip::kResetRegVmFaultAddrHi] = 0x00000002u;
    io.regs[ip::kResetRegGrbmStatus] = 0xA800302Cu;
    ip::Gfx11ResetOutcome out{};
    const ip::Gfx11ResetInputs in = ip::gfx11DefaultResetInputs(0x8000000000ull);
    CHECK_EQ(ip::gfx11HardwareReset(os, rlc, &io, in, &out), Status::Ok);
    CHECK_EQ(out.status, Status::Ok);
    CHECK_EQ(out.stage, static_cast<uint32_t>(ip::Gfx11ResetStage::Done));
    CHECK_EQ(out.mesResetOk, 1u);
    CHECK_EQ(out.grbmResetUsed, 0u);                        // MES reset succeeded: GRBM was not touched
    CHECK(!hasAnyWrite(io, ip::kResetRegGrbmSoftReset));
    CHECK(!hasAnyWrite(io, ip::kResetRegRlcSafeMode));
    CHECK_EQ(out.faultStatus, 0x00000001u);
    CHECK_EQ(out.faultAddr, 0x0000000212345000ull);
    CHECK(hasWrite(io, ip::kResetRegVmFaultStatus, 0x00000001u));   // W1C: the read value is written back
    CHECK_EQ(out.tlbFlushed, 8u);
    CHECK_EQ(out.tlbFailures, 0u);
    CHECK_EQ(out.gfxPreambleDwords, static_cast<uint32_t>(ip::kBootCsbDwords));
    CHECK_EQ(out.gfxWptrAfter, static_cast<uint64_t>(ip::kBootCsbDwords));
    CHECK_EQ(io.resetFrames.size(), 2u);
    CHECK_EQ(io.queryFrames.size(), 2u);
    // the compute queue first (doorbell 6), then the gfx queue (doorbell 0x116)
    CHECK_EQ(io.resetFrames[0][ip::kResetMesDwQueueType], ip::kMesQueueTypeCompute);
    CHECK_EQ(io.resetFrames[0][ip::kResetMesDwDoorbellLp], ip::kBootDbCompute);
    CHECK_EQ(io.resetFrames[1][ip::kResetMesDwQueueType], ip::kMesQueueTypeGfx);
    CHECK_EQ(io.resetFrames[1][ip::kResetMesDwDoorbellLp], ip::kBootDbGfx);
    for (const auto &f : io.resetFrames) {
        CHECK_EQ(f[0], ip::kMesApiTypeScheduler | (ip::kMesApiResetOpcode << 4) | (ip::kMesApiFrameDwords << 12));
        CHECK_EQ(f[1], ip::kMesResetFlagQueueOnly | ip::kMesResetFlagLegacyGfx);
        const bool isGfx = f[ip::kResetMesDwQueueType] == ip::kMesQueueTypeGfx;
        const uint64_t mqdMc = 0x8000000000ull + (isGfx ? ip::kBootGfxMqdOff : ip::kBootCmpMqdOff);
        const uint64_t wptrMc = 0x8000000000ull + (isGfx ? ip::kBootGfxWbOff : ip::kBootCmpWbOff) + 16ull;
        CHECK_EQ(f[ip::kResetMesDwMqdLp], static_cast<uint32_t>(mqdMc));
        CHECK_EQ(f[ip::kResetMesDwMqdLp + 1u], static_cast<uint32_t>(mqdMc >> 32));
        CHECK_EQ(f[ip::kResetMesDwWptrLp], static_cast<uint32_t>(wptrMc));
        CHECK_EQ(f[ip::kResetMesDwWptrLp + 1u], static_cast<uint32_t>(wptrMc >> 32));
    }
    // the QUERY frames carry the next fence value (4, 5) at SCH_WB+32 and write it there
    CHECK_EQ(io.queryFrames[0][4], 4u);
    CHECK_EQ(io.queryFrames[1][4], 5u);
    CHECK_EQ(io.bells.size(), 2u);
    CHECK_EQ(io.bells[0].first, (uint64_t)ip::kBootDbSched * 4ull);
    CHECK_EQ(io.bells[0].second, 384u + 128u);
    CHECK_EQ(io.bells[1].second, 512u + 128u);
    CHECK_EQ((uint64_t)io.vram[ip::kBootSchWbOff + 16] | ((uint64_t)io.vram[ip::kBootSchWbOff + 20] << 32), 640ull);
    CHECK_EQ(io.vram[ip::kBootSchWbOff + 32], 5u);          // the MES ring advanced: the next reset continues at 640
    // the clear-state preamble went to the head of the gfx ring, verbatim
    for (uint32_t i = 0; i < ip::kBootCsbDwords; i++)
        CHECK_EQ(io.vramRd(ip::kBootGfxRingOff + (uint64_t)i * 4ull), kBootCsbGfx11[i]);
    CHECK_EQ(out.grbmStatusPost, 0xA800302Cu);
    phx_os_mutex_free(rlc);
    phx_os_ctx_destroy(os);
    printf("  gfx11 reset: MES legacy-queue reset path OK\n");
}

static void testGrbmFallback() {
    phx_os_ctx *os = makeOs(true);
    phx_os_mutex *rlc = phx_os_mutex_alloc(os, "rlc", PHX_OS_RANK_RLC);
    FakeBootIo io;
    seedMesRing(io);
    io.mesRespond = false;      // MES never answers the RESET frame
    ip::Gfx11ResetInputs in = ip::gfx11DefaultResetInputs(0x8000000000ull);
    in.mesTimeoutMs = 3u;       // bounded: 2 queues x 3 polls
    ip::Gfx11ResetOutcome out{};
    CHECK_EQ(ip::gfx11HardwareReset(os, rlc, &io, in, &out), Status::Ok);
    CHECK_EQ(out.mesResetOk, 0u);
    CHECK_EQ(out.grbmResetUsed, 1u);
    CHECK_EQ(out.gfxPreambleDwords, static_cast<uint32_t>(ip::kBootCsbDwords));
    // exact GRBM sequence: safe mode enter 0x3 -> GRBM_SOFT_RESET 0x3 -> 0 -> poll -> safe mode exit 0x1
    size_t smEnter = 0, grbmSet = 0, grbmClr = 0;
    CHECK(hasWrite(io, ip::kResetRegRlcSafeMode, 0x3u, &smEnter));
    CHECK(hasWrite(io, ip::kResetRegGrbmSoftReset, ip::kGrbmSoftResetCp | ip::kGrbmSoftResetGfx, &grbmSet));
    CHECK(hasWrite(io, ip::kResetRegGrbmSoftReset, 0u, &grbmClr));
    CHECK(smEnter < grbmSet && grbmSet < grbmClr);
    CHECK(hasWrite(io, ip::kResetRegRlcSafeMode, 0x1u));
    CHECK_EQ(out.tlbFlushed, 8u);
    CHECK_EQ(out.tlbFailures, 0u);
    for (uint32_t i = 0; i < ip::kBootCsbDwords; i++)
        CHECK_EQ(io.vramRd(ip::kBootGfxRingOff + (uint64_t)i * 4ull), kBootCsbGfx11[i]);
    phx_os_mutex_free(rlc);
    phx_os_ctx_destroy(os);
    printf("  gfx11 reset: GRBM soft-reset fallback OK\n");
}

static void testGrbmTimeoutAndRlcStuck() {
    phx_os_ctx *os = makeOs(true);
    phx_os_mutex *rlc = phx_os_mutex_alloc(os, "rlc", PHX_OS_RANK_RLC);
    {
        FakeBootIo io;
        seedMesRing(io);
        io.mesRespond = false;
        io.grbmStuck = true;    // the reset bits never self-clear
        ip::Gfx11ResetInputs in = ip::gfx11DefaultResetInputs(0x8000000000ull);
        in.mesTimeoutMs = 2u;
        ip::Gfx11ResetOutcome out{};
        CHECK_EQ(ip::gfx11HardwareReset(os, rlc, &io, in, &out), Status::Timeout);
        CHECK_EQ(out.status, Status::Timeout);
        CHECK_EQ(out.grbmResetUsed, 0u);
        CHECK_EQ(out.stage, static_cast<uint32_t>(ip::Gfx11ResetStage::Grbm));
        // safe mode was left even on the failure
        CHECK(hasWrite(io, ip::kResetRegRlcSafeMode, 0x1u));
        // no preamble when the reset failed closed
        CHECK_EQ(io.vramRd(ip::kBootGfxRingOff), 0u);
    }
    {
        FakeBootIo io;
        seedMesRing(io);
        io.mesRespond = false;
        io.rlcStuck = true;     // RLC never acknowledges safe mode
        ip::Gfx11ResetInputs in = ip::gfx11DefaultResetInputs(0x8000000000ull);
        in.mesTimeoutMs = 2u;
        ip::Gfx11ResetOutcome out{};
        CHECK_EQ(ip::gfx11HardwareReset(os, rlc, &io, in, &out), Status::Timeout);
        CHECK_EQ(out.grbmResetUsed, 0u);
        CHECK(!hasAnyWrite(io, ip::kResetRegGrbmSoftReset));   // writing it outside safe mode is not permitted
        CHECK(hasWrite(io, ip::kResetRegRlcSafeMode, 0x1u));
    }
    phx_os_mutex_free(rlc);
    phx_os_ctx_destroy(os);
    printf("  gfx11 reset: GRBM/RLC timeout fail-closed OK\n");
}

static void testTlbTimeoutAndBadGeometry() {
    phx_os_ctx *os = makeOs(false);   // TLB invalidation never acks (no sim hook)
    phx_os_mutex *rlc = phx_os_mutex_alloc(os, "rlc", PHX_OS_RANK_RLC);
    {
        FakeBootIo io;
        seedMesRing(io);
        ip::Gfx11ResetInputs in = ip::gfx11DefaultResetInputs(0x8000000000ull);
        ip::Gfx11ResetOutcome out{};
        CHECK_EQ(ip::gfx11HardwareReset(os, rlc, &io, in, &out), Status::Timeout);
        CHECK_EQ(out.status, Status::Timeout);
        CHECK_EQ(out.tlbFlushed, 0u);
        CHECK_EQ(out.tlbFailures, 8u);
        CHECK_EQ(out.stage, static_cast<uint32_t>(ip::Gfx11ResetStage::Tlb));
        CHECK_EQ(io.vramRd(ip::kBootGfxRingOff), 0u);   // preamble not written on a failed reset
    }
    {
        FakeBootIo io;
        seedMesRing(io);
        ip::Gfx11ResetInputs in = ip::gfx11DefaultResetInputs(0x100000000ull);   // not the proven MC base
        ip::Gfx11ResetOutcome out{};
        CHECK_EQ(ip::gfx11HardwareReset(os, rlc, &io, in, &out), Status::BadArgument);
        CHECK(io.writes.empty());
        CHECK(io.bells.empty());
        CHECK_EQ(io.vramRd(ip::kBootSchWbOff + 16), 384u);   // the MES ring was not touched
    }
    CHECK_EQ(ip::gfx11HardwareReset(os, rlc, nullptr, ip::gfx11DefaultResetInputs(0x8000000000ull), nullptr),
             Status::BadArgument);
    phx_os_mutex_free(rlc);
    phx_os_ctx_destroy(os);
    printf("  gfx11 reset: TLB timeout + bad geometry fail-closed OK\n");
}

static void testGfx11OpRoutesThroughReset() {
    phx_os_ctx *os = makeOs(true);
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    phx_os_mutex *rlc = phx_os_mutex_alloc(os, "rlc", PHX_OS_RANK_RLC);
    void *ctx = nullptr;
    ip::gfx11Bind(os, rlc, &ctx);
    FakeBootIo io;
    seedMesRing(io);
    ip::gfx11BindReset(&io, ip::gfx11DefaultResetInputs(0x8000000000ull));
    const uint32_t k0 = ip::gfx11Kills();
    ip::Ops ops = ip::gfx11Ops();
    CHECK(ops.soft_reset != nullptr);
    CHECK_EQ(ops.soft_reset(ctx), Status::Ok);
    CHECK_EQ(ip::gfx11Kills(), k0 + 1u);              // the wave kill still counts once (debug.phx_hang_kills)
    ip::Gfx11ResetOutcome out{};
    CHECK(ip::gfx11LastReset(&out));
    CHECK_EQ(out.mesResetOk, 1u);
    CHECK_EQ(out.gfxPreambleDwords, static_cast<uint32_t>(ip::kBootCsbDwords));
    // a second consecutive reset continues from the MES ring's new wptr (640) instead of reusing 384
    CHECK_EQ(ops.soft_reset(ctx), Status::Ok);
    CHECK_EQ(io.resetFrames.size(), 4u);
    ip::gfx11BindReset(nullptr, ip::Gfx11ResetInputs{});   // leave the global unbound for any later test
    phx_os_mutex_free(rlc);
    phx_os_ctx_destroy(os);
    printf("  gfx11 reset: Ops::soft_reset routes through the sequence OK\n");
}

int main() {
    testFrameMatchesHeader();
    testMesSuccess();
    testGrbmFallback();
    testGrbmTimeoutAndRlcStuck();
    testTlbTimeoutAndBadGeometry();
    testGfx11OpRoutesThroughReset();
    printf("test_gfx11_reset: OK\n");
    return 0;
}
