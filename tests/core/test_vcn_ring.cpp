// SPDX-License-Identifier: MIT
// test_vcn_ring.cpp — the MMHUB VM-flush prefix and the single-IB decode packet placement.
#include "os_sim_harness.h"

#include "PhxVcnABI.h"
#include "PhxVcnQueue.h"
#include "vcn/vcn_ring.h"

using namespace phx;
using namespace phx::vcn;

static constexpr uint32_t kPtBaseLo = 0x12345000u;
static constexpr uint32_t kPtBaseHi = 0x00000001u;
static constexpr uint64_t kPtBase = (uint64_t(kPtBaseHi) << 32) | kPtBaseLo;

static void testVmFlush() {
    // The verified Linux mmhub_3_0_1_offset.h offsets (BASE_IDX 1 -> segment 0x1A000) and the ENG0 (never ENG16)
    // invalidation engine. ENG16 is the display zero-copy engine and must not appear anywhere in the prefix.
    CHECK_EQ(kMmhubCtx0Cntl, 0x1A740u);
    CHECK_EQ(kMmhubPtBaseLo0, 0x1A7ABu);
    CHECK_EQ(kMmhubPtBaseHi0, 0x1A7ACu);
    CHECK_EQ(kMmhubPtStartLo0, 0x1A7CBu);
    CHECK_EQ(kMmhubPtEndLo0, 0x1A7EBu);
    CHECK_EQ(kMmhubInvEng0Sem, 0x1A751u);
    CHECK_EQ(kMmhubInvEng0Req, 0x1A763u);
    CHECK_EQ(kMmhubInvEng0Ack, 0x1A775u);
    CHECK(kMmhubInvEng0Sem != kMmhubInvEng16Sem);
    CHECK(kMmhubInvEng0Req != kMmhubInvEng16Req);
    CHECK(kMmhubInvEng0Ack != kMmhubInvEng16Ack);
    CHECK_EQ(kMaxSubmissionDwords, 161u);

    // Safe MMHUB baseline (117a83b): ENABLE_CONTEXT | PAGE_TABLE_DEPTH=3, no fault-interrupt retry/report bits.
    CHECK_EQ(kMmhubCtxCntlValue, 0x00000007u);

    // Linux mmhub_v3_0_1_gart_enable() registers, verified against mmhub_3_0_1_offset.h (segment 1 = 0x1A000).
    CHECK_EQ(kMmhubL2Cntl, 0x1A700u);
    CHECK_EQ(kMmhubL2Cntl2, 0x1A701u);
    CHECK_EQ(kMmhubFaultStatus, 0x1A70Cu);
    CHECK_EQ(kMmhubFaultAddrLo, 0x1A70Du);
    CHECK_EQ(kMmhubFaultAddrHi, 0x1A70Eu);
    CHECK_EQ(kMmhubIdentAperLowLo, 0x1A712u);
    CHECK_EQ(kMmhubIdentAperLowHi, 0x1A713u);
    CHECK_EQ(kMmhubIdentAperHighLo, 0x1A714u);
    CHECK_EQ(kMmhubIdentAperHighHi, 0x1A715u);
    CHECK_EQ(kMmhubIdentAperPhysLo, 0x1A716u);
    CHECK_EQ(kMmhubIdentAperPhysHi, 0x1A717u);
    CHECK_EQ(kMmhubInvEng0RangeLo, 0x1A787u);
    CHECK_EQ(kMmhubInvEng0RangeHi, 0x1A788u);
    CHECK_EQ(kMmhubAgpTop, 0x1A8EEu);
    CHECK_EQ(kMmhubAgpBot, 0x1A8EFu);
    CHECK_EQ(kMmhubAgpBase, 0x1A8F0u);
    CHECK_EQ(kMmhubSysAperLow, 0x1A8F1u);
    CHECK_EQ(kMmhubSysAperHigh, 0x1A8F2u);
    CHECK_EQ(kMmhubMxL1TlbCntl, 0x1A8F3u);
    // The global-init set must never overlap the display/GMC-owned 0x1A8DC..0x1A8E0 window or an ENG16 register.
    const uint32_t initRegs[] = {kMmhubL2Cntl, kMmhubL2Cntl2, kMmhubFaultStatus, kMmhubIdentAperLowLo,
                                 kMmhubInvEng0RangeLo, kMmhubAgpTop, kMmhubAgpBot, kMmhubAgpBase, kMmhubSysAperLow,
                                 kMmhubSysAperHigh, kMmhubMxL1TlbCntl};
    for (uint32_t reg : initRegs) {
        CHECK(!(reg >= 0x1A8DCu && reg <= 0x1A8E0u));
        CHECK(reg != kMmhubInvEng16Sem && reg != kMmhubInvEng16Req && reg != kMmhubInvEng16Ack);
    }

    uint32_t out[kVmFlushDwords];
    uint32_t n = 0;
    CHECK(encodeVmFlush(out, kVmFlushDwords, 9, kPtBase, &n));
    CHECK_EQ(n, kVmFlushDwords);
    // reg_wait(SEM, 1, 1)
    CHECK_EQ(out[0], phx_vcn::kUnifiedRegWait);
    CHECK_EQ(out[1], kMmhubInvEng0Sem << 2);
    CHECK_EQ(out[2], 1u);
    CHECK_EQ(out[3], 1u);
    // reg_write(PT_BASE_LO, lo | VALID | SYSTEM): index 0x1A7AB + 2*vmid
    CHECK_EQ(out[4], phx_vcn::kUnifiedRegWrite);
    CHECK_EQ(out[5], (kMmhubPtBaseLo0 + 18u) << 2);
    CHECK_EQ(out[6], kPtBaseLo | 3u);
    // reg_write(PT_BASE_HI, hi)
    CHECK_EQ(out[7], phx_vcn::kUnifiedRegWrite);
    CHECK_EQ(out[8], (kMmhubPtBaseHi0 + 18u) << 2);
    CHECK_EQ(out[9], kPtBaseHi);
    // reg_write_reg_wait(REQ=0x00F80000|(1<<vmid), ACK, mask 1<<vmid)
    CHECK_EQ(out[10], phx_vcn::kUnifiedRegWrite);
    CHECK_EQ(out[11], kMmhubInvEng0Req << 2);
    CHECK_EQ(out[12], kMmhubInvReqBase | (1u << 9));
    CHECK_EQ(out[13], phx_vcn::kUnifiedRegWait);
    CHECK_EQ(out[14], kMmhubInvEng0Ack << 2);
    CHECK_EQ(out[15], 1u << 9);
    CHECK_EQ(out[16], 1u << 9);
    // clear the semaphore, then wait for the low base (including VALID | SYSTEM) to read back
    CHECK_EQ(out[17], phx_vcn::kUnifiedRegWrite);
    CHECK_EQ(out[18], kMmhubInvEng0Sem << 2);
    CHECK_EQ(out[19], 0u);
    CHECK_EQ(out[23], kPtBaseLo | 3u);
    // No register index in the whole packet is an ENG16 one.
    const uint32_t regs[] = {out[1] >> 2, out[5] >> 2, out[8] >> 2, out[11] >> 2, out[14] >> 2, out[18] >> 2};
    for (uint32_t reg : regs)
        CHECK(reg != kMmhubInvEng16Sem && reg != kMmhubInvEng16Req && reg != kMmhubInvEng16Ack);

    // Refusals: vmid 0/7/16, misaligned page table, capacity too small.
    uint32_t dw = 0;
    CHECK(!encodeVmFlush(out, kVmFlushDwords, 0, kPtBase, &dw));
    CHECK(!encodeVmFlush(out, kVmFlushDwords, 7, kPtBase, &dw));
    CHECK(!encodeVmFlush(out, kVmFlushDwords, 16, kPtBase, &dw));
    CHECK(!encodeVmFlush(out, kVmFlushDwords, 8, kPtBase + 0x800, &dw));
    CHECK(!encodeVmFlush(out, kVmFlushDwords - 1, 8, kPtBase, &dw));
    CHECK(!encodeVmFlush(nullptr, kVmFlushDwords, 8, kPtBase, &dw));
}

static void testPlacement() {
    CHECK(minimumRingDwords() >= 256u);
    CHECK(minimumRingDwords() == (minimumRingDwords() & ~(minimumRingDwords() - 1u)));
    CHECK(minimumRingDwords() <= PHXN_VCN_MAX_RING_DW);

    uint32_t ring[1024];
    for (uint32_t i = 0; i < 1024; i++) ring[i] = 0xDEADBEEFu;
    RingPlacement p{};
    CHECK(placeDecodeSubmission(ring, 1024, 0, 8, kPtBase, 0x20000, 4, 0x900000, 1, &p));
    CHECK_EQ(p.vmFlushDwords, kVmFlushDwords);
    // One INDIRECT_BUFFER command (5) + FENCE/TRAP/END (6) = 11 dwords starting at 24, padded to the 64-dword
    // boundary: (24 + 11) % 64 = 35, so 29 NOOPs and a 40-dword body ending at 64.
    CHECK_EQ(p.bodyDwords, 40u);
    CHECK_EQ(p.nextWptrDw, 64u);
    // Prefix is intact, then INDIRECT_BUFFER(vmid 8, MC address, dwords).
    CHECK_EQ(ring[0], phx_vcn::kUnifiedRegWait);
    CHECK_EQ(ring[kVmFlushDwords + 0], phx_vcn::kUnifiedIndirectBuffer);
    CHECK_EQ(ring[kVmFlushDwords + 1], 8u);
    CHECK_EQ(ring[kVmFlushDwords + 2], 0x20000u);
    CHECK_EQ(ring[kVmFlushDwords + 3], 0u);
    CHECK_EQ(ring[kVmFlushDwords + 4], 4u);
    // FENCE, TRAP, END follow; the rest of the packet is NOOP padding.
    CHECK_EQ(ring[kVmFlushDwords + 5], phx_vcn::kUnifiedFence);
    CHECK_EQ(ring[kVmFlushDwords + 6], 0x900000u);
    CHECK_EQ(ring[kVmFlushDwords + 7], 0u);
    CHECK_EQ(ring[kVmFlushDwords + 8], 1u);
    CHECK_EQ(ring[kVmFlushDwords + 9], phx_vcn::kUnifiedTrap);
    CHECK_EQ(ring[kVmFlushDwords + 10], phx_vcn::kUnifiedEnd);
    for (uint32_t i = kVmFlushDwords + 11; i < p.nextWptrDw; i++) CHECK_EQ(ring[i], phx_vcn::kUnifiedNoop);

    // The INDIRECT_BUFFER operand is the IB GPU VA, written verbatim (both halves) and translated by the vmid the
    // prefix programmed. The coherent-MC placement below is the only shape that carries an MC address.
    for (uint32_t i = 0; i < 1024; i++) ring[i] = 0;
    const uint64_t ibVa = 0x0000000123456000ull;
    CHECK(placeDecodeSubmission(ring, 1024, 0, 8, kPtBase, ibVa, 4, 0x900000, 1, &p));
    CHECK_EQ(ring[kVmFlushDwords + 2], 0x23456000u);
    CHECK_EQ(ring[kVmFlushDwords + 3], 0x00000001u);
    CHECK_EQ(ring[kVmFlushDwords + 4], 4u);

    // Wrap: place at a position whose 74-dword body crosses the end of the ring.
    for (uint32_t i = 0; i < 1024; i++) ring[i] = 0xDEADBEEFu;
    RingPlacement w{};
    CHECK(placeDecodeSubmission(ring, 1024, 1000, 15, kPtBase, 0x30000, 8, 0x900000, 7, &w));
    CHECK_EQ(ring[1000], phx_vcn::kUnifiedRegWait);          // prefix wraps at the end
    CHECK(w.nextWptrDw > 1000u);
    // Every dword of [1000, 1024) and [0, next-1024) was overwritten by the packet (no sentinel left in range).
    for (uint32_t i = 1000; i < 1024; i++) CHECK(ring[i] != 0xDEADBEEFu);

    // Refusals leave the ring untouched.
    uint32_t before[1024];
    for (uint32_t i = 0; i < 1024; i++) before[i] = ring[i];
    CHECK(!placeDecodeSubmission(ring, 1024, 0, 7, kPtBase, 0x20000, 4, 0x900000, 1, &p));
    CHECK(!placeDecodeSubmission(ring, 1024, 0, 8, kPtBase, 0x20002, 4, 0x900000, 1, &p));
    CHECK(!placeDecodeSubmission(ring, 1024, 0, 8, kPtBase, 0x20000, 0, 0x900000, 1, &p));
    CHECK(!placeDecodeSubmission(ring, 1000, 0, 8, kPtBase, 0x20000, 4, 0x900000, 1, &p));   // not pow2
    CHECK(!placeDecodeSubmission(nullptr, 1024, 0, 8, kPtBase, 0x20000, 4, 0x900000, 1, &p));
    for (uint32_t i = 0; i < 1024; i++) CHECK_EQ(ring[i], before[i]);
}

static void testPlacementMc() {
    // Coherent all-MC: INDIRECT_BUFFER(vmid 8..15, MC address) + FENCE + TRAP + END, NO VM-flush prefix. The IB
    // address is the arena's MC address, fetched through the kernel identity page table the programmed VMID names.
    // The packet must contain no MMHUB register write or invalidation at all.
    CHECK_EQ(kMaxSubmissionDwordsMc, 74u);
    uint32_t ring[1024];
    for (uint32_t i = 0; i < 1024; i++) ring[i] = 0xDEADBEEFu;
    const uint64_t ibMc = 0x8000000000ull + 0x00100000ull;   // fbMcBase + 1 MiB
    RingPlacement p{};
    CHECK(placeDecodeSubmissionMc(ring, 1024, 0, 0, 8, ibMc, 4, 0x8000090000ull, 1, &p));
    CHECK_EQ(p.vmFlushDwords, 0u);                 // no prefix
    CHECK_EQ(p.bodyDwords, 64u);                   // 11 + 53 NOOPs to the 64-dword boundary
    CHECK_EQ(p.nextWptrDw, 64u);
    CHECK_EQ(ring[0], phx_vcn::kUnifiedIndirectBuffer);
    CHECK_EQ(ring[1], 8u);                          // the programmed VMID, never 0
    CHECK_EQ(ring[2], static_cast<uint32_t>(ibMc));
    CHECK_EQ(ring[3], static_cast<uint32_t>(ibMc >> 32));
    CHECK_EQ(ring[4], 4u);
    CHECK_EQ(ring[5], phx_vcn::kUnifiedFence);
    CHECK_EQ(ring[6], 0x00090000u);
    CHECK_EQ(ring[7], 0x00000080u);
    CHECK_EQ(ring[8], 1u);
    CHECK_EQ(ring[9], phx_vcn::kUnifiedTrap);
    CHECK_EQ(ring[10], phx_vcn::kUnifiedEnd);
    for (uint32_t i = 11; i < p.nextWptrDw; i++) CHECK_EQ(ring[i], phx_vcn::kUnifiedNoop);
    // No dword in the packet is a REG_WRITE/REG_WAIT (0xb/0xc): nothing programs an MMHUB context.
    for (uint32_t i = 0; i < p.nextWptrDw; i++)
        CHECK(ring[i] != phx_vcn::kUnifiedRegWrite && ring[i] != phx_vcn::kUnifiedRegWait);

    // Wrap across the end of the ring: wptr 900 + 60 dwords lands at 960, still inside the usable space.
    for (uint32_t i = 0; i < 1024; i++) ring[i] = 0xDEADBEEFu;
    RingPlacement w{};
    CHECK(placeDecodeSubmissionMc(ring, 1024, 900, 0, 15, ibMc, 8, 0x8000090000ull, 7, &w));
    CHECK_EQ(ring[900], phx_vcn::kUnifiedIndirectBuffer);
    CHECK_EQ(ring[901], 15u);
    CHECK_EQ(w.nextWptrDw, 960u);
    for (uint32_t i = 900; i < w.nextWptrDw; i++) CHECK(ring[i] != 0xDEADBEEFu);

    // Stage 9A: the free-space check is in RING SLOTS, not absolute dwords. Once the engine has consumed a whole
    // ring its RPTR is back at 0 while the Device's monotonic cursor is at 1024; an absolute comparison would see
    // 1024+64 > 1023 and refuse every later placement forever (the 16th.. submission of a 16-frame run). Both
    // shapes of the same state -- a wrapped register RPTR of 0, and a non-wrapping one of 1024 -- must place.
    for (uint32_t i = 0; i < 1024; i++) ring[i] = 0xDEADBEEFu;
    RingPlacement rw{};
    CHECK(placeDecodeSubmissionMc(ring, 1024, 1024, 0, 8, ibMc, 4, 0x8000090000ull, 21, &rw));
    CHECK_EQ(rw.nextWptrDw, 1088u);
    CHECK_EQ(ring[0], phx_vcn::kUnifiedIndirectBuffer);          // the packet wrapped to the ring start
    CHECK_EQ(ring[10], phx_vcn::kUnifiedEnd);
    CHECK(placeDecodeSubmissionMc(ring, 1024, 1024, 1024, 8, ibMc, 4, 0x8000090000ull, 21, &rw));
    CHECK_EQ(rw.nextWptrDw, 1088u);
    // Mid-ring after a wrap: wptr 1088 (slot 64), rptr 64 -> empty, and 1088 with rptr 0 -> 64 slots in use.
    CHECK(placeDecodeSubmissionMc(ring, 1024, 1088, 64, 8, ibMc, 4, 0x8000090000ull, 22, &rw));
    CHECK_EQ(rw.nextWptrDw, 1152u);
    CHECK(placeDecodeSubmissionMc(ring, 1024, 1088, 0, 8, ibMc, 4, 0x8000090000ull, 22, &rw));
    // ... but a genuinely full ring is still refused (1000 slots used + 64 > 1023).
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 1088, 88, 8, ibMc, 4, 0x8000090000ull, 23, &rw));

    // Refusals leave the ring untouched and fail closed. vmid 0 (no MMHUB context) and 7/16 are refused.
    uint32_t before[1024];
    for (uint32_t i = 0; i < 1024; i++) before[i] = ring[i];
    RingPlacement r{};
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 0, 0, 0, ibMc, 4, 0x8000090000ull, 1, &r));       // vmid 0 has no context
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 0, 0, 7, ibMc, 4, 0x8000090000ull, 1, &r));       // reserved
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 0, 0, 16, ibMc, 4, 0x8000090000ull, 1, &r));      // out of range
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 0, 0, 8, ibMc | 2u, 4, 0x8000090000ull, 1, &r));  // misaligned IB
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 0, 0, 8, ibMc, 0, 0x8000090000ull, 1, &r));       // zero dwords
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 0, 0, 8, ibMc, PHXN_VCN_MAX_IB_DW + 1, 0x8000090000ull, 1, &r));
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 0, 0, 8, ibMc, 4, 0x8000090002ull, 1, &r));       // misaligned fence
    CHECK(!placeDecodeSubmissionMc(ring, 1000, 0, 0, 8, ibMc, 4, 0x8000090000ull, 1, &r));       // ring not pow2
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 8, 100, 8, ibMc, 4, 0x8000090000ull, 1, &r));     // wptr < rptr
    CHECK(!placeDecodeSubmissionMc(ring, 1024, 1000, 0, 8, ibMc, 4, 0x8000090000ull, 1, &r));    // would lap
    CHECK(!placeDecodeSubmissionMc(nullptr, 1024, 0, 0, 8, ibMc, 4, 0x8000090000ull, 1, &r));
    for (uint32_t i = 0; i < 1024; i++) CHECK_EQ(ring[i], before[i]);

    // The MMHUB END_ADDR every coherent submission runs under is the full 48-bit page range and therefore covers
    // the arena's top page (0x8010000000 >> 12 = 0x8010000). 0x8010000000 is 512 GiB + 256 MiB, bit 39 set.
    const uint64_t endPages = (uint64_t(kMmhubCtxEndHiValue) << 32) | uint64_t(kMmhubCtxEndLoValue);
    CHECK(endPages >= (0x8010000000ull >> 12));
    CHECK_EQ(kMmhubCtxCntlValue, 0x00000007u);   // ENABLE_CONTEXT | depth 3 (4-level walk), unchanged Stage 5K
}

int main() {
    testVmFlush();
    testPlacement();
    testPlacementMc();
    printf("test_vcn_ring: OK\n");
    return 0;
}
