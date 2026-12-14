// SPDX-License-Identifier: MIT
// vcn_ring.cpp — see vcn_ring.h. Pure arithmetic over the PhxVcnQueue encoders.
#include "vcn_ring.h"

#include "../../PhxVcnQueue.h"
#include "../../PhxVcnABI.h"

// The Device's pre-write space check budgets exactly the worst case placement() can consume.
static_assert(phx::vcn::kMaxSubmissionDwords ==
                  phx::vcn::kVmFlushDwords + 5u + phx_vcn::kUnifiedControlDwords +
                      phx_vcn::kUnifiedMaxSuffixDwords + phx_vcn::kUnifiedAlignDwords - 1u,
              "ring packet bound = prefix + max single-IB body + alignment skew");
static_assert(phx::vcn::kMaxSubmissionDwordsMc ==
                  5u + phx_vcn::kUnifiedControlDwords + phx_vcn::kUnifiedMaxSuffixDwords,
              "coherent-MC packet bound = max single-IB body (no prefix)");

namespace phx {
namespace vcn {

bool encodeVmFlush(uint32_t *out, uint32_t cap, uint32_t clientVmid, uint64_t pageTableBase, uint32_t *dwordsOut) {
    if (!out || !dwordsOut || cap < kVmFlushDwords) return false;
    if (clientVmid < kClientVmidFirst || clientVmid > kClientVmidLast) return false;
    if (pageTableBase & 4095ull) return false;
    const uint32_t sem = kMmhubInvEng0Sem;
    const uint32_t lo = kMmhubPtBaseLo0 + 2u * clientVmid;
    const uint32_t hi = kMmhubPtBaseHi0 + 2u * clientVmid;
    const uint32_t req = kMmhubInvReqBase | (1u << clientVmid);
    uint32_t n = 0;
    // The shared encoder validates a 4 KiB-aligned page-table base and writes it verbatim; the MMHUB register
    // itself also needs VALID | SYSTEM (rootPhys is a host-RAM page directory, and a context with both bits clear
    // is invalid — core/vm/tlb.cpp's GCVM vmidProgram() writes its base the same way). The alignment contract
    // above stays on the raw address, and the two dwords that carry the low base are patched after encoding.
    if (!phx_vcn::encode_mmhub_vm_flush_core_sequence(out, cap, clientVmid, pageTableBase, sem, lo, hi,
                                                     kMmhubInvEng0Req, kMmhubInvEng0Ack, req, &n))
        return false;
    if (n != kVmFlushDwords) return false;
    const uint32_t loReg = lo << 2;
    uint32_t patched = 0;
    for (uint32_t i = 1; i + 2 < n; i++) {
        if (out[i] != loReg) continue;
        // reg_write: (cmd, register, value); reg_wait: (cmd, register, mask, reference).
        if (out[i - 1] == phx_vcn::kUnifiedRegWrite) {
            out[i + 1] |= 3u;
            patched++;
        } else if (out[i - 1] == phx_vcn::kUnifiedRegWait) {
            out[i + 2] |= 3u;
            patched++;
        }
    }
    if (patched != 2) return false;   // the PT_BASE_LO write and the read-back compare must both carry VALID|SYSTEM
    *dwordsOut = n;
    return true;
}

uint32_t minimumRingDwords() {
    // prefix + one INDIRECT_BUFFER body + FENCE/TRAP/END + the alignment suffix, rounded to a power of two.
    const uint32_t body = 5u + phx_vcn::kUnifiedControlDwords + phx_vcn::kUnifiedMaxSuffixDwords;
    uint32_t total = kVmFlushDwords + body;
    uint32_t pow2 = 1;
    while (pow2 < total) pow2 <<= 1;
    return pow2 < 256u ? 256u : pow2;
}

bool placeDecodeSubmission(uint32_t *ring, uint32_t ringDwords, uint64_t wptrDw, uint32_t clientVmid,
                           uint64_t pageTableBase, uint64_t ibGpuVa, uint32_t ibDwords, uint64_t fenceGpuVa,
                           uint32_t fenceSeq, RingPlacement *out) {
    if (!ring || !out) return false;
    if (ringDwords < 256u || (ringDwords & (ringDwords - 1u)) != 0) return false;
    if (clientVmid < kClientVmidFirst || clientVmid > kClientVmidLast) return false;
    if (ibDwords == 0 || ibDwords > PHXN_VCN_MAX_IB_DW) return false;
    if ((ibGpuVa & (kIbAlignment - 1u)) != 0 || (fenceGpuVa & 3ull) != 0) return false;
    // 4 * ibDwords cannot overflow once ibDwords <= 256 Ki, but keep the contract explicit and FAIL CLOSED.
    if (static_cast<uint64_t>(ibDwords) > (UINT64_MAX - ibGpuVa) / 4u) return false;
    if (wptrDw > UINT64_MAX - kVmFlushDwords) return false;

    uint32_t flush[kVmFlushDwords];
    uint32_t flushDw = 0;
    if (!encodeVmFlush(flush, kVmFlushDwords, clientVmid, pageTableBase, &flushDw)) return false;

    // Exactly one INDIRECT_BUFFER: the body is bounded by 5 + control + alignment suffix (74 dwords), not by the
    // 64-IB encoder maximum. Keeping the buffer this small keeps the kernel stack frame under the 1 KiB gate.
    constexpr uint32_t kOneIbMaxDwords = 5u + phx_vcn::kUnifiedControlDwords + phx_vcn::kUnifiedMaxSuffixDwords;
    static_assert(kOneIbMaxDwords == 74u, "single-IB unified body must stay 74 dwords");
    uint32_t body[kOneIbMaxDwords];
    uint32_t bodyDw = 0;
    uint64_t nextWptr = 0;
    if (!phx_vcn::encode_unified_submission(body, kOneIbMaxDwords, wptrDw + kVmFlushDwords, ringDwords, clientVmid,
                                            ibGpuVa, ibDwords, kIbAlignment, fenceGpuVa, fenceSeq, &bodyDw,
                                            &nextWptr))
        return false;
    // One packet must never lap the ring: it has to fit in the usable space.
    if (nextWptr - wptrDw > static_cast<uint64_t>(ringDwords) - 1u) return false;

    const uint32_t mask = ringDwords - 1u;
    for (uint32_t i = 0; i < flushDw; i++) ring[(wptrDw + i) & mask] = flush[i];
    for (uint32_t i = 0; i < bodyDw; i++) ring[(wptrDw + kVmFlushDwords + i) & mask] = body[i];

    out->vmFlushDwords = flushDw;
    out->bodyDwords = bodyDw;
    out->nextWptrDw = nextWptr;
    return true;
}

bool placeDecodeSubmissionMc(uint32_t *ring, uint32_t ringDwords, uint64_t wptrDw, uint64_t rptrDw,
                             uint32_t clientVmid, uint64_t ibMcAddr, uint32_t ibDwords, uint64_t fenceMcAddr,
                             uint32_t fenceSeq, RingPlacement *out) {
    if (!ring || !out) return false;
    if (ringDwords < 256u || (ringDwords & (ringDwords - 1u)) != 0) return false;
    // A coherent submission runs under a programmed client VMID 8..15 whose coherent table maps the MC VA to the
    // frame-buffer PA.
    // vmid 0 has no MMHUB context on the v2 shell (Stage 8A), so it is refused rather than silently stalling.
    if (clientVmid < kClientVmidFirst || clientVmid > kClientVmidLast) return false;
    if (ibDwords == 0 || ibDwords > PHXN_VCN_MAX_IB_DW) return false;
    if ((ibMcAddr & (kIbAlignment - 1u)) != 0 || (fenceMcAddr & 3ull) != 0) return false;
    if (fenceMcAddr > UINT64_MAX - 3ull) return false;
    // 4 * ibDwords cannot overflow once ibDwords <= 256 Ki, but keep the contract explicit and FAIL CLOSED.
    if (static_cast<uint64_t>(ibDwords) > (UINT64_MAX - ibMcAddr) / 4u) return false;
    if (wptrDw < rptrDw) return false;

    // Body: INDIRECT_BUFFER(clientVmid, ibMcAddr) + FENCE(fenceMcAddr, seq) + TRAP + END, padded to the ring's
    // 64-dword alignment. No VM-flush prefix: the coherent page table is device-global and stable, and submit()
    // re-programs the VMID whenever its cached base differs, so this operand names a context the driver owns.
    constexpr uint32_t kMcBodyBase = 5u + phx_vcn::kUnifiedControlDwords;   // 11
    static_assert(kMcBodyBase == 11u, "coherent-MC body is one IB + fence/trap/end");
    const uint32_t commandDw = kMcBodyBase;
    if (wptrDw > UINT64_MAX - commandDw) return false;
    const uint32_t suffixDw = static_cast<uint32_t>(
        (phx_vcn::kUnifiedAlignDwords -
         ((wptrDw & (phx_vcn::kUnifiedAlignDwords - 1u)) + commandDw) % phx_vcn::kUnifiedAlignDwords) &
        (phx_vcn::kUnifiedAlignDwords - 1u));
    const uint32_t totalDw = commandDw + suffixDw;
    if (totalDw > kMaxSubmissionDwordsMc || wptrDw > UINT64_MAX - totalDw) return false;
    const uint64_t finalWptr = wptrDw + totalDw;
    // The free-space check compares RING SLOTS, not absolute dwords: wptrDw is the Device's monotonic cursor while
    // rptrDw is the engine's RPTR, a ring index in [0, ringDwords). Their absolute difference crosses the ring at the
    // first wrap (after the engine consumed a full ring: wptr 1024 with rptr 0 gives 1024+64 > 1023) and would refuse
    // every later submission forever. Masking both first is correct at every wrap, and matches the Device's own
    // occupancy arithmetic in submit().
    const uint32_t ringMask = ringDwords - 1u;
    const uint32_t wIdx = static_cast<uint32_t>(wptrDw) & ringMask;
    const uint32_t rIdx = static_cast<uint32_t>(rptrDw) & ringMask;
    const uint32_t usedBefore = wIdx >= rIdx ? wIdx - rIdx : wIdx + ringDwords - rIdx;
    if (static_cast<uint64_t>(usedBefore) + totalDw > static_cast<uint64_t>(ringDwords) - 1u) return false;

    uint32_t encoded[kMaxSubmissionDwordsMc];
    uint32_t cursor = 0;
    encoded[cursor++] = phx_vcn::kUnifiedIndirectBuffer;
    encoded[cursor++] = clientVmid;                           // the programmed identity-table VMID (8..15)
    encoded[cursor++] = static_cast<uint32_t>(ibMcAddr);
    encoded[cursor++] = static_cast<uint32_t>(ibMcAddr >> 32);
    encoded[cursor++] = ibDwords;
    encoded[cursor++] = phx_vcn::kUnifiedFence;
    encoded[cursor++] = static_cast<uint32_t>(fenceMcAddr);
    encoded[cursor++] = static_cast<uint32_t>(fenceMcAddr >> 32);
    encoded[cursor++] = fenceSeq;
    encoded[cursor++] = phx_vcn::kUnifiedTrap;
    encoded[cursor++] = phx_vcn::kUnifiedEnd;
    for (uint32_t i = 0; i < suffixDw; i++) encoded[cursor++] = phx_vcn::kUnifiedNoop;

    const uint32_t mask = ringDwords - 1u;
    for (uint32_t i = 0; i < cursor; i++) ring[(wptrDw + i) & mask] = encoded[i];

    out->vmFlushDwords = 0;
    out->bodyDwords = cursor;
    out->nextWptrDw = finalWptr;
    return true;
}

} // namespace vcn
} // namespace phx
