// SPDX-License-Identifier: MIT
// vcn_ring.h — the VCN 4.0.2 unified-ring packet the KERNEL emits for one client decode.
//
// The client supplies only an RDECODE command buffer (an IB) mapped in its own GPUVM Space. The kernel wraps it
// in ring packets: an MMHUB VM-flush prefix that points the client's hardware VMID at that Space's page-table base
// and invalidates it, then INDIRECT_BUFFER(vmid, ib_va, ib_dwords), then FENCE to the kernel-private fence page,
// TRAP, END and 64-dword alignment padding. The client never writes a ring opcode, a REG_WRITE or a register.
//
// This file is pure data + arithmetic (no OS, no IOKit, no STL): the encoders it composes live in
// src/phxbringup/PhxVcnQueue.h and are the same ones the hardware-proven userspace path uses. The register indices
// are the MMHUB 3.0.1 dword offsets (segment 1 = 0x1A000, as PhxNativeABI.h's FB-location comment records):
//   VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32 = 0x0700, each context +2  -> 0x1A700 + 2*vmid
//   VM_INVALIDATE_ENG0_SEM                = 0x0761                    -> 0x1A761
//   VM_INVALIDATE_ENG0_REQ                = 0x0773                    -> 0x1A773
//   VM_INVALIDATE_ENG0_ACK                = 0x0785                    -> 0x1A785
//   request value = 0x00F80000 | (1 << vmid)  (Linux mmhub_v3_0_1_get_invalidate_req)
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace phx {
namespace vcn {

static constexpr uint32_t kMmhubSeg1             = 0x1A000u;
static constexpr uint32_t kMmhubPtBaseLo0        = kMmhubSeg1 + 0x0700u;
static constexpr uint32_t kMmhubPtBaseHi0        = kMmhubSeg1 + 0x0701u;
static constexpr uint32_t kMmhubInvEng0Sem       = kMmhubSeg1 + 0x0761u;
static constexpr uint32_t kMmhubInvEng0Req       = kMmhubSeg1 + 0x0773u;
static constexpr uint32_t kMmhubInvEng0Ack       = kMmhubSeg1 + 0x0785u;
static constexpr uint32_t kMmhubInvReqBase       = 0x00F80000u;
static constexpr uint32_t kVmFlushDwords         = 24u;
static constexpr uint32_t kClientVmidFirst       = 8u;    // the eight GPUVM VMIDs lent to client contexts
static constexpr uint32_t kClientVmidLast        = 15u;
static constexpr uint32_t kIbAlignment           = 4u;    // the IB VA contract (4-byte aligned)

struct RingPlacement {
    uint32_t vmFlushDwords = 0;
    uint32_t bodyDwords    = 0;
    uint64_t nextWptrDw    = 0;
};

// Builds the 24-dword MMHUB VM-flush prefix for `clientVmid` at `pageTableBase`. Ok / BadArgument.
bool encodeVmFlush(uint32_t *out, uint32_t cap, uint32_t clientVmid, uint64_t pageTableBase, uint32_t *dwordsOut);

// Places one decode submission into `ring` (a ringDwords power-of-two dword buffer) at monotonic dword position
// `wptrDw`: the VM-flush prefix, then the client's IB, FENCE, TRAP, END and alignment padding. Writes wrap around
// the ring. Ok / BadArgument; on failure NOTHING was written.
bool placeDecodeSubmission(uint32_t *ring, uint32_t ringDwords, uint64_t wptrDw, uint32_t clientVmid,
                           uint64_t pageTableBase, uint64_t ibGpuVa, uint32_t ibDwords, uint64_t fenceGpuVa,
                           uint32_t fenceSeq, RingPlacement *out);

// The smallest ring that holds one worst-case submission (prefix + one-IB body), for the backend's allocation.
uint32_t minimumRingDwords();

} // namespace vcn
} // namespace phx
