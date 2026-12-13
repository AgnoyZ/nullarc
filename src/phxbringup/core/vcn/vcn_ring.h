// SPDX-License-Identifier: MIT
// vcn_ring.h — the VCN 4.0.2 unified-ring packet the KERNEL emits for one client decode.
//
// The client supplies only an RDECODE command buffer (an IB) mapped in its own GPUVM Space. The kernel wraps it
// in ring packets: an MMHUB VM-flush prefix that points the client's hardware VMID at that Space's page-table base
// and invalidates it, then INDIRECT_BUFFER(vmid, ib_va, ib_dwords), then FENCE to the kernel-private fence page,
// TRAP, END and 64-dword alignment padding. The client never writes a ring opcode, a REG_WRITE or a register.
//
// There are two placement shapes, matching the two context modes:
//   * placeDecodeSubmission() (default GPUVM mode): the VM-flush prefix + INDIRECT_BUFFER(vmid 8..15, client VA).
//     The IB address is the client's GPU VA, translated by the MMHUB context the prefix programs.
//   * placeDecodeSubmissionMc() (coherent all-MC mode, PHXN_VCN_F_COHERENT_MC): INDIRECT_BUFFER(vmid 8..15, MC
//     address) with NO prefix. Stage 8B (Option A) runs the arena under a programmed client VMID whose kernel-owned
//     page table maps each MC VA to its real frame-buffer PA, so the VCPU still fetches the IB at its MC address but
//     through a context the driver has really programmed -- the one configuration the v2 shell ever retired (vmid 8).
//     The MMHUB context is stable for the device's life and submit() re-programs it whenever the cached base differs,
//     so the per-packet prefix the GPUVM path emits is not needed. Data pointers stay MC addresses (walked through
//     the same table).
//
// This file is pure data + arithmetic (no OS, no IOKit, no STL): the encoders it composes live in
// src/phxbringup/PhxVcnQueue.h and are the same ones the hardware-proven userspace path uses.
//
// The register indices are the MMHUB 3.0.1 dword offsets, verified against Linux
// drivers/gpu/drm/amd/include/asic_reg/mmhub/mmhub_3_0_1_offset.h (all BASE_IDX 1; segment 1 = 0x1A000):
//   MMVM_CONTEXT0_CNTL                            = 0x0740 (+vmid)
//   MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32/HI32  = 0x07AB/0x07AC (+2*vmid)
//   MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32/HI32 = 0x07CB/0x07CC (+2*vmid)
//   MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32/HI32   = 0x07EB/0x07EC (+2*vmid)
//   MMVM_INVALIDATE_ENG0_SEM/REQ/ACK              = 0x0751/0x0763/0x0775
// The earlier draft used 0x0700 + 2*vmid for the base and 0x0761/0x0773/0x0785 for the invalidation. Both were
// wrong: 0x0700 is not the base register, and 0x0761/0x0773/0x0785 are MMHUB **ENG16**, which the display
// zero-copy path (src/phxaccel/accel/phx_dcn_zerocopy.h) uses on every frame flip. VCN uses ENG0 and never touches
// ENG16. The page-table base is written VALID | SYSTEM (| 3) because rootPhys is host system RAM, exactly as
// core/vm/tlb.cpp's GCVM vmidProgram() writes it; raw 4 KiB-aligned rootPhys would mark the directory invalid.
//   request value = 0x00F80000 | (1 << vmid)  (Linux mmhub_v3_0_1_get_invalidate_req)
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace phx {
namespace vcn {

static constexpr uint32_t kMmhubSeg1             = 0x1A000u;
static constexpr uint32_t kMmhubCtx0Cntl         = kMmhubSeg1 + 0x0740u;
static constexpr uint32_t kMmhubPtBaseLo0        = kMmhubSeg1 + 0x07ABu;
static constexpr uint32_t kMmhubPtBaseHi0        = kMmhubSeg1 + 0x07ACu;
static constexpr uint32_t kMmhubPtStartLo0       = kMmhubSeg1 + 0x07CBu;
static constexpr uint32_t kMmhubPtStartHi0       = kMmhubSeg1 + 0x07CCu;
static constexpr uint32_t kMmhubPtEndLo0         = kMmhubSeg1 + 0x07EBu;
static constexpr uint32_t kMmhubPtEndHi0         = kMmhubSeg1 + 0x07ECu;
static constexpr uint32_t kMmhubInvEng0Sem       = kMmhubSeg1 + 0x0751u;
static constexpr uint32_t kMmhubInvEng0Req       = kMmhubSeg1 + 0x0763u;
static constexpr uint32_t kMmhubInvEng0Ack       = kMmhubSeg1 + 0x0775u;
// ENG16 for reference only: the display zero-copy owner. VCN must never write these.
static constexpr uint32_t kMmhubInvEng16Sem      = kMmhubSeg1 + 0x0761u;
static constexpr uint32_t kMmhubInvEng16Req      = kMmhubSeg1 + 0x0773u;
static constexpr uint32_t kMmhubInvEng16Ack      = kMmhubSeg1 + 0x0785u;
static constexpr uint32_t kMmhubInvReqBase       = 0x00F80000u;
// CNTL: ENABLE_CONTEXT (bit 0), PAGE_TABLE_DEPTH = 3 (the core's four-level walk), 4 KiB blocks (field 0),
// no retry of permission/invalid faults. Start 0 / end 0xFFFFFFFF:0xF is the full 48-bit page range (max_pfn-1),
// the same values core/vm/tlb.cpp programs for a client VMID.
static constexpr uint32_t kMmhubCtxCntlValue     = 0x00000007u;
// ---- Linux mmhub_v3_0_1_gart_enable() registers (all segment 1 = 0x1A000; offsets from mmhub_3_0_1_offset.h) ----
// Offsets verified in Stage 4F and kept as reference/test constants. Stage 5F proved that WRITING these MMHUB-global
// apertures/L2/TLB registers on this platform hard-resets the machine during VCN power-up, so the kernel no longer
// programs them: only the per-VMID context registers above are written. They must NEVER be confused with
// MMVM_CONTEXT0_*, MMVM_CONTEXT1..4_*, MMVM_INVALIDATE_ENG16_*, MMMC_VM_FB_LOCATION_*, MMMC_VM_FB_OFFSET or
// 0x1A8DC..0x1A8E0 (the display/GMC-owned registers).
static constexpr uint32_t kMmhubL2Cntl           = kMmhubSeg1 + 0x0700u;   // 0x00080E01
static constexpr uint32_t kMmhubL2Cntl2          = kMmhubSeg1 + 0x0701u;   // 0x00000003
static constexpr uint32_t kMmhubFaultStatus      = kMmhubSeg1 + 0x070Cu;
static constexpr uint32_t kMmhubFaultAddrLo      = kMmhubSeg1 + 0x070Du;
static constexpr uint32_t kMmhubFaultAddrHi      = kMmhubSeg1 + 0x070Eu;
static constexpr uint32_t kMmhubIdentAperLowLo   = kMmhubSeg1 + 0x0712u;   // 0xFFFFFFFF
static constexpr uint32_t kMmhubIdentAperLowHi   = kMmhubSeg1 + 0x0713u;   // 0x0000000F
static constexpr uint32_t kMmhubIdentAperHighLo  = kMmhubSeg1 + 0x0714u;   // 0
static constexpr uint32_t kMmhubIdentAperHighHi  = kMmhubSeg1 + 0x0715u;   // 0
static constexpr uint32_t kMmhubIdentAperPhysLo  = kMmhubSeg1 + 0x0716u;   // 0
static constexpr uint32_t kMmhubIdentAperPhysHi  = kMmhubSeg1 + 0x0717u;   // 0
static constexpr uint32_t kMmhubInvEng0RangeLo   = kMmhubSeg1 + 0x0787u;   // 0xFFFFFFFF
static constexpr uint32_t kMmhubInvEng0RangeHi   = kMmhubSeg1 + 0x0788u;   // 0x0000001F
static constexpr uint32_t kMmhubAgpTop           = kMmhubSeg1 + 0x08EEu;   // 0
static constexpr uint32_t kMmhubAgpBot           = kMmhubSeg1 + 0x08EFu;   // 0x00FFFFFF
static constexpr uint32_t kMmhubAgpBase          = kMmhubSeg1 + 0x08F0u;   // 0
static constexpr uint32_t kMmhubSysAperLow       = kMmhubSeg1 + 0x08F1u;   // fbMcBase >> 18
static constexpr uint32_t kMmhubSysAperHigh      = kMmhubSeg1 + 0x08F2u;   // (fbMcBase + fbSize - 1) >> 18
static constexpr uint32_t kMmhubMxL1TlbCntl      = kMmhubSeg1 + 0x08F3u;   // 0x00001859
static constexpr uint32_t kMmhubCtxEndLoValue    = 0xFFFFFFFFu;
static constexpr uint32_t kMmhubCtxEndHiValue    = 0x0000000Fu;
static constexpr uint32_t kVmFlushDwords         = 24u;
static constexpr uint32_t kClientVmidFirst       = 8u;    // the eight GPUVM VMIDs lent to client contexts
static constexpr uint32_t kClientVmidLast        = 15u;
static constexpr uint32_t kIbAlignment           = 4u;    // the IB VA contract (4-byte aligned)
// One worst-case packet from any start position: the 24-dword prefix + the 74-dword single-IB body + up to 63
// dwords of alignment padding. Used by the Device's pre-write ring-space check so a full ring is a clean Busy.
static constexpr uint32_t kMaxSubmissionDwords   = kVmFlushDwords + 74u + 63u;
// Coherent-MC packets have no prefix and no VM flush: the 11-dword INDIRECT_BUFFER/FENCE/TRAP/END body plus up to
// 63 dwords of 64-dword alignment padding (the same body the proven userspace vmid-0 path places).
static constexpr uint32_t kMaxSubmissionDwordsMc = 74u;

struct RingPlacement {
    uint32_t vmFlushDwords = 0;
    uint32_t bodyDwords    = 0;
    uint64_t nextWptrDw    = 0;
};

// Builds the 24-dword MMHUB VM-flush prefix for `clientVmid` at `pageTableBase`. Ok / BadArgument.
bool encodeVmFlush(uint32_t *out, uint32_t cap, uint32_t clientVmid, uint64_t pageTableBase, uint32_t *dwordsOut);

// Places one decode submission into `ring` (a ringDwords power-of-two dword buffer) at monotonic dword position
// `wptrDw`: the VM-flush prefix, then the client's IB (a GPU VA), FENCE, TRAP, END and alignment padding. Writes
// wrap around the ring. Ok / BadArgument; on failure NOTHING was written.
bool placeDecodeSubmission(uint32_t *ring, uint32_t ringDwords, uint64_t wptrDw, uint32_t clientVmid,
                           uint64_t pageTableBase, uint64_t ibGpuVa, uint32_t ibDwords, uint64_t fenceGpuVa,
                           uint32_t fenceSeq, RingPlacement *out);

// Places one coherent all-MC decode submission at `wptrDw`: INDIRECT_BUFFER(clientVmid 8..15, MC address), FENCE to
// the kernel fence page, TRAP, END and alignment padding -- NO VM-flush prefix (`out->vmFlushDwords` is 0). `rptrDw`
// is the engine's current read pointer, used for the one-packet capacity check. `ibMcAddr` is `fbMcBase + offset`
// inside the context's arena, an MC VA the coherent table maps to its frame-buffer PA. `clientVmid` must be the
// programmed MMHUB VMID 8..15 that points at that table; vmid 0 has no context on the v2 shell and is
// refused. Ok / BadArgument; on failure NOTHING was written.
bool placeDecodeSubmissionMc(uint32_t *ring, uint32_t ringDwords, uint64_t wptrDw, uint64_t rptrDw,
                             uint32_t clientVmid, uint64_t ibMcAddr, uint32_t ibDwords, uint64_t fenceMcAddr,
                             uint32_t fenceSeq, RingPlacement *out);

// The smallest ring that holds one worst-case submission (prefix + one-IB body), for the backend's allocation.
uint32_t minimumRingDwords();

} // namespace vcn
} // namespace phx
