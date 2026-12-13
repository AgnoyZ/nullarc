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
                           uint64_t pageTableBase, uint64_t ibMcAddr, uint32_t ibDwords, uint64_t fenceGpuVa,
                           uint32_t fenceSeq, RingPlacement *out) {
    if (!ring || !out) return false;
    if (ringDwords < 256u || (ringDwords & (ringDwords - 1u)) != 0) return false;
    if (clientVmid < kClientVmidFirst || clientVmid > kClientVmidLast) return false;
    if (ibDwords == 0 || ibDwords > PHXN_VCN_MAX_IB_DW) return false;
    if ((ibMcAddr & (kIbAlignment - 1u)) != 0 || (fenceGpuVa & 3ull) != 0) return false;
    // 4 * ibDwords cannot overflow once ibDwords <= 256 Ki, but keep the contract explicit and FAIL CLOSED.
    if (static_cast<uint64_t>(ibDwords) > (UINT64_MAX - ibMcAddr) / 4u) return false;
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
                                            ibMcAddr, ibDwords, kIbAlignment, fenceGpuVa, fenceSeq, &bodyDw,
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

} // namespace vcn
} // namespace phx
