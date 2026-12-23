// SPDX-License-Identifier: MIT
// ip/gfx11_reset.h — the GFX11 (GC 11.0.1 / Phoenix 780M) hardware recovery sequence behind the scheduler's
// stage-3 soft reset (Item 265).
//
// The live driver's "soft reset" used to be an RLC-safe-mode SQ_CMD wave kill and nothing more: a wedge in the
// CP/MEC ring fetcher, a latched GPUVM protection fault or a stale TLB survived it forever (2026-12-23 report:
// debug.phx_hang_kills 0 -> 4 with no recovery). This module adds the GPU-path reset, built from sequences already
// proven in this tree and from Linux amdgpu GFX11 (gfx_v11_0.c / mes_v11_0.c / gfxhub_v3_0):
//
//   1. capture and clear the latched GCVM L2 protection-fault state (status is write-one-to-clear; address kept
//      for telemetry). Register indexes: tools/phxctl/mesboot.c reads SEG0(0x15c8) status, SEG0(0x15c9/0x15ca)
//      address lo/hi;
//   2. flush the GCVM TLB (invalidation engine 17, ack polled) for every hardware VMID 8..15: vm::tlbFlush is the
//      live kext's vmFlushTlb sequence verbatim;
//   3. reset the two legacy kernel queues through the MES scheduler ring: MES_SCH_API_RESET (opcode 8) frame as
//      defined by tools/phxctl/mes_v11_api_def.h union MESAPI__RESET, with reset_queue_only and reset_legacy_gfx
//      and the SAME mqd / wptr-shadow / doorbell geometry MES ADD_QUEUE programmed in mes11_bootstrap.cpp (the
//      queue mode PhxBringup actually runs on Phoenix: legacy gfx + compute KQ mapped with map_legacy_kq). The
//      frame is appended at the MES scheduler ring's current wptr (read from its VRAM shadow), followed by a
//      QUERY_STATUS frame, and answered within a bounded 50 ms fence poll;
//   4. ONLY when the MES reset was unavailable or refused: GRBM soft reset of CP + GFX (GRBM_SOFT_RESET =
//      SEG0(0x0D60) = 0x1FC0, bits SOFT_RESET_CP = bit0, SOFT_RESET_GFX = bit1; Linux amdgpu gfx_v11_0_soft_reset
//      and gfx_v11_0 / gc_11_0_0_sh_mask.h GRBM_SOFT_RESET__SOFT_RESET_CP/GFX), inside RLC safe mode (the verified
//      0xA980 handshake gfxKillWaves uses). CPF/CSF/SRLC/RLC reset bits are deliberately NOT set: resetting those
//      internal engines without reloading the MES/RLC firmware (mes11_bootstrap) would orphan the scheduler
//      queues. The reset bits are polled until self-cleared; a stuck bit fails closed (Timeout);
//   5. re-emit the RLC clear-state preamble (csb_gfx11.h kBootCsbGfx11, the exact table ADD_QUEUE(gfx) used at
//      boot) at the head of the gfx ring, as Linux gfx_v11_0_cp_gfx_start does whenever the legacy ring
//      (re)starts. The outcome tells the scheduler to keep that prefix and continue at wptr = kBootCsbDwords.
//
// This module never claims success on its own: the scheduler's liveness probe (a NOP + fence RELEASE_MEM retired
// by the restarted CP) is what turns a reset into a verified recovery, and a failed probe latches deviceLost.
#pragma once
#include "../os_iface.h"
#include "../phx_err.h"
#include "mes11_bootstrap.h"

namespace phx {
namespace ip {

struct Gfx11ResetInputs {
    uint64_t mcBase = 0x8000000000ull;
    // The proven fixed layout (mes11_bootstrap.h kBoot*Off / kBootDb*), carried explicitly so a caller cannot
    // silently reset a ring the layout does not describe.
    uint64_t gfxRingOff = kBootGfxRingOff, gfxWbOff = kBootGfxWbOff, gfxMqdOff = kBootGfxMqdOff;
    uint32_t gfxDoorbell = kBootDbGfx, gfxRingDw = static_cast<uint32_t>(kBootGfxRingDw);
    uint64_t cmpRingOff = kBootCmpRingOff, cmpWbOff = kBootCmpWbOff, cmpMqdOff = kBootCmpMqdOff;
    uint32_t cmpDoorbell = kBootDbCompute, cmpRingDw = 1024u;
    uint32_t mesTimeoutMs = 50u;   // bounded MES API wait per queue
};
Gfx11ResetInputs gfx11DefaultResetInputs(uint64_t mcBase);

enum class Gfx11ResetStage : uint32_t {
    None = 0, Faults = 1, Mes = 2, Grbm = 3, Tlb = 4, Preamble = 5, Done = 6,
};

struct Gfx11ResetOutcome {
    Status   status = Status::Ok;
    uint32_t stage = 0;          // Gfx11ResetStage reached (last step started)
    uint32_t mesResetOk = 0;     // MES accepted both legacy queue RESET frames
    uint32_t grbmResetUsed = 0;  // GRBM_SOFT_RESET (CP|GFX) was issued and self-cleared
    uint32_t tlbFlushed = 0, tlbFailures = 0;
    uint32_t faultStatus = 0;    // pre-reset GCVM_L2_PROTECTION_FAULT_STATUS
    uint64_t faultAddr = 0;      // pre-reset GCVM_L2_PROTECTION_FAULT_ADDR (hi<<32 | lo)
    uint32_t grbmStatus = 0, grbmStatus2 = 0, cpStat = 0, rlcStat = 0;   // pre-reset snapshot
    uint32_t grbmStatusPost = 0, cpStatPost = 0;                          // post-reset snapshot
    uint64_t gfxWptrAfter = 0;       // where the scheduler continues the gfx ring (0 = empty)
    uint32_t gfxPreambleDwords = 0;  // leading gfx-ring dwords the reset wrote and the scheduler must keep
};

// Register dword indexes (BAR5), all verified in-tree:
//   GRBM_STATUS / GRBM_STATUS2 : tools/phxctl/phxctl.c gc_regs, ip/gfxoff.h (SEG0(0x0DA4) = 0x2004)
//   CP_STAT                    : tools/phxctl/phxctl.c gc_regs (SEG0(0x0F40) = 0x21A0)
//   RLC_STAT                   : tools/phxctl/phxctl.c gc_regs (SEG1(0x4C04) = 0xEC04)
//   VM fault status/addr       : tools/phxctl/mesboot.c (SEG0(0x15c8), SEG0(0x15c9), SEG0(0x15ca))
//   GRBM_SOFT_RESET            : Linux amdgpu gc_11_0_0_offset.h mmGRBM_SOFT_RESET = 0x0d60 (SEG0 -> 0x1FC0)
//   RLC safe mode              : ip/phx_ip.h kRegRlcSafeMode = 0xA980
static constexpr uint32_t kResetRegGrbmStatus    = 0x1260u + 0x0DA4u;
static constexpr uint32_t kResetRegGrbmStatus2   = 0x1260u + 0x0DA2u;
static constexpr uint32_t kResetRegCpStat        = 0x1260u + 0x0F40u;
static constexpr uint32_t kResetRegRlcStat       = 0xA000u + 0x4C04u;
static constexpr uint32_t kResetRegVmFaultStatus = 0x1260u + 0x15C8u;
static constexpr uint32_t kResetRegVmFaultAddrLo = 0x1260u + 0x15C9u;
static constexpr uint32_t kResetRegVmFaultAddrHi = 0x1260u + 0x15CAu;
static constexpr uint32_t kResetRegGrbmSoftReset = 0x1260u + 0x0D60u;
static constexpr uint32_t kResetRegRlcSafeMode   = 0xA000u + 0x0980u;
static constexpr uint32_t kGrbmSoftResetCp       = 1u << 0;
static constexpr uint32_t kGrbmSoftResetGfx      = 1u << 1;
// MES API framing (tools/phxctl/mes_v11_api_def.h: MES_API_TYPE_SCHEDULER, MES_SCH_API_RESET = 8, 64 dwords).
static constexpr uint32_t kMesApiTypeScheduler   = 1u;
static constexpr uint32_t kMesApiResetOpcode     = 8u;
static constexpr uint32_t kMesApiQueryOpcode     = 11u;
static constexpr uint32_t kMesApiFrameDwords     = 64u;
static constexpr uint32_t kMesQueueTypeGfx       = 0u;
static constexpr uint32_t kMesQueueTypeCompute   = 1u;
static constexpr uint32_t kMesResetFlagQueueOnly = 1u << 0;   // reset_queue_only
static constexpr uint32_t kMesResetFlagLegacyGfx = 1u << 3;   // reset_legacy_gfx
// The MES scheduler ring / writeback geometry (mes11_bootstrap.h) and its frame field indexes (MESAPI__RESET).
static constexpr uint64_t kResetRegSchWbOff      = kBootSchWbOff;      // +0 rptr, +16 wptr shadow, +32 QUERY fence, +64 API status
static constexpr uint32_t kResetMesDwords        = 1024u;              // 4 KiB scheduler ring
static constexpr uint32_t kResetMesDwApiStatus   = 24u;                // MESAPI__RESET.api_status.fence_addr lo
static constexpr uint32_t kResetMesDwDoorbell    = 4u;                 // doorbell_offset (valid with reset_queue_only)
static constexpr uint32_t kResetMesDwQueueType   = 7u;
static constexpr uint32_t kResetMesDwPipeIdLp    = 8u;
static constexpr uint32_t kResetMesDwQueueIdLp   = 9u;
static constexpr uint32_t kResetMesDwVmidIdLp    = 10u;
static constexpr uint32_t kResetMesDwMqdLp       = 11u;                // 64-bit
static constexpr uint32_t kResetMesDwDoorbellLp  = 13u;
static constexpr uint32_t kResetMesDwWptrLp      = 14u;                // 64-bit

// One 64-dword MESAPI__RESET frame (mes_v11_api_def.h union MESAPI__RESET, #pragma pack(4)):
//   dw[0] header (type 1 | opcode 8 << 4 | dwsize 64 << 12), dw[1] flags (reset_queue_only | reset_legacy_gfx),
//   dw[4] doorbell_offset, dw[7] queue_type, dw[8..10] pipe/queue/vmid_lp = 0 (the legacy KQ MES ADD_QUEUE mapped),
//   dw[11..12] mqd_mc_addr_lp, dw[13] doorbell_offset_lp, dw[14..15] wptr_addr_lp,
//   dw[24..27] api_status { fence_addr = statusMc, fence_value = 1 }.
void buildMesResetLegacyFrame(uint32_t pkt[kMesApiFrameDwords], uint32_t queueType, uint32_t doorbellIndex,
                              uint64_t mqdMc, uint64_t wptrMc, uint64_t statusMc);

// The hardware recovery. Called from gfx11::softReset (ip::Device::softReset) with NO lock held except that the
// GRBM section takes rlcLock (leaf) alone. BootIo is the shell's BAR0/BAR2/MMIO seam; offline tests pass a
// recording fake. Never returns Ok unless every executed step succeeded; on failure the outcome says where.
Status gfx11HardwareReset(phx_os_ctx *os, phx_os_mutex *rlcLock, BootIo *io, const Gfx11ResetInputs &in,
                          Gfx11ResetOutcome *out);

} // namespace ip
} // namespace phx
