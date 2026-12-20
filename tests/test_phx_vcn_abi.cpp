//
//  test_phx_vcn_abi.cpp — conformance tests for the additive VCN 4.0.2 decode ABI.
//
//  Pins the exact wire layout shared by PhxBringup and userspace: struct sizes, field offsets,
//  reserved-zero contracts, selector numbers, capability bits, and coexistence with ABI 1.12.
//  Pure compile-time data; touches no device.
//
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "phxbringup/PhxNativeABI.h"

namespace {

template <typename T>
constexpr uint32_t u32(const T &v) {
    return static_cast<uint32_t>(v);
}

void testSelectorNumbers() {
    // Additive block starts after the highest existing selector and never overlaps it.
    assert(PHXN_SEL_VCN_CTX == 120u);
    assert(PHXN_SEL_VCN_CTX_RELEASE == 121u);
    assert(PHXN_SEL_VCN_SUBMIT == 122u);
    assert(PHXN_SEL_VCN_WAIT == 123u);
    assert(PHXN_SEL_VCN_STATS == 124u);
    assert(PHXN_SEL_VCN_STAGE_FW == 125u);
    assert(PHXN_SEL_VCN_ARENA_IO == 126u);
    assert(PHXN_SEL_VCN_BULK_IO == 127u);
    assert(PHXN_SEL_VCN_BO == 130u);
    assert(PHXN_SEL_VCN_BO_IO == 131u);
    // Existing 1.12 selectors are untouched.
    assert(PHXN_SEL_HELLO == 0u && PHXN_SEL_QUERYINFO == 1u && PHXN_SEL_BOCREATE == 3u);
    assert(PHXN_SEL_BOFREE == 4u && PHXN_SEL_GEMVA == 5u && PHXN_SEL_TOPOLOGY == 30u);
    assert(PHXN_SEL_DBG_SMU == 100u && PHXN_SEL_DBG_DOORBELL == 110u);
    // Every new selector is distinct and above the existing ones.
    const uint32_t vcn[] = {PHXN_SEL_VCN_CTX, PHXN_SEL_VCN_CTX_RELEASE, PHXN_SEL_VCN_SUBMIT,
                            PHXN_SEL_VCN_WAIT, PHXN_SEL_VCN_STATS, PHXN_SEL_VCN_STAGE_FW,
                            PHXN_SEL_VCN_ARENA_IO, PHXN_SEL_VCN_BULK_IO, PHXN_SEL_VCN_BO,
                            PHXN_SEL_VCN_BO_IO};
    for (size_t i = 0; i < sizeof(vcn) / sizeof(vcn[0]); i++) {
        assert(vcn[i] > PHXN_SEL_TOPOLOGY);
        for (size_t j = i + 1; j < sizeof(vcn) / sizeof(vcn[0]); j++)
            assert(vcn[i] != vcn[j]);
    }
}

void testCapabilityBitsDoNotCollide() {
    // HELLO uses 1<<8 for the ABI minor; VCN asks with 1<<11.
    assert((PHXN_HELLO_F_VCN & PHXN_HELLO_F_MINOR) == 0u);
    assert(PHXN_HELLO_F_VCN == 0x00000800u);
    assert(PHXN_HELLO_F_MINOR == 0x00000100u);
    // INFO flags defined by 1.12 occupy bits 0..2; VCN uses bit 9.
    assert((PHXN_INFO_VCN & (PHXN_INFO_HUNG | PHXN_INFO_S1B_POSITIVE | PHXN_INFO_NATIVE_BOOT)) == 0u);
    assert(PHXN_INFO_VCN == 0x00000200u);
    // Stage 1 dynamic VCN GPUVM capability bits are additive and distinct.
    assert(PHXN_HELLO_F_VCN_GPUVMB == (1u << 12));
    assert(PHXN_INFO_VCN_GPUVMB == (1u << 10));
    assert((PHXN_HELLO_F_VCN_GPUVMB & (PHXN_HELLO_F_MINOR | PHXN_HELLO_F_VCN)) == 0u);
    assert((PHXN_INFO_VCN_GPUVMB & PHXN_INFO_VCN) == 0u);
    // VCN ABI version lives in phxn_info.reserved[3].
    assert(PHXN_VCN_ABI == 1u);
    assert(offsetof(struct phxn_info, reserved) == 160u);
    assert(offsetof(struct phxn_info, reserved) + 3u * sizeof(uint32_t) == 172u);
    // The 1.12 struct size is unchanged by the additive header.
    assert(sizeof(struct phxn_info) == 192u);
    // VCN-TAKEOVER-06: additive pool-bytes exposure reuses reserved[0..1] with an explicit
    // layout/version word so old kexts (zeroed reserved) and old userland stay compatible.
    assert(PHXN_VCN_POOLS_ABI == 1u);
    assert(offsetof(struct phxn_info, reserved) + 0u * sizeof(uint32_t) == 160u);  // coherent pool
    assert(offsetof(struct phxn_info, reserved) + 1u * sizeof(uint32_t) == 164u);  // pools ABI word
    assert(offsetof(struct phxn_vcn_stats_out, reserved) == 40u);                  // GPUVM pool
    assert(sizeof(struct phxn_vcn_stats_out) == 48u);
    (void)sizeof(struct phxn_info);   // reserved[1] holds the pools layout version, reserved[3] the VCN ABI
}

void testSizesAndOffsets() {
    assert(sizeof(struct phxn_vcn_ctx_in) == 64u);
    assert(sizeof(struct phxn_vcn_ctx_out) == 64u);
    assert(sizeof(struct phxn_vcn_submit_in) == 32u);
    assert(sizeof(struct phxn_vcn_submit_out) == 24u);
    assert(sizeof(struct phxn_vcn_wait_in) == 16u);
    assert(sizeof(struct phxn_vcn_wait_out) == 16u);
    assert(sizeof(struct phxn_vcn_stats_out) == 48u);
    assert(sizeof(struct phxn_vcn_stage_fw_in) == 40u);
    assert(sizeof(struct phxn_vcn_stage_fw_out) == 24u);
    assert(sizeof(struct phxn_vcn_arena_io) == 1056u);
    assert(offsetof(struct phxn_vcn_arena_io, handle) == 0u);
    assert(offsetof(struct phxn_vcn_arena_io, direction) == 4u);
    assert(offsetof(struct phxn_vcn_arena_io, offset) == 8u);
    assert(offsetof(struct phxn_vcn_arena_io, bytes) == 12u);
    assert(offsetof(struct phxn_vcn_arena_io, reserved) == 16u);
    assert(offsetof(struct phxn_vcn_arena_io, data) == 32u);
    assert(PHXN_VCN_ARENA_IO_MAX == 1024u);

    // Selector 127: 40 B in and out, the shape NMXAccel's 'N48N' proxy forwards unchanged.
    assert(sizeof(struct phxn_vcn_bulk_io) == 40u);
    assert(offsetof(struct phxn_vcn_bulk_io, handle) == 0u);
    assert(offsetof(struct phxn_vcn_bulk_io, op) == 4u);
    assert(offsetof(struct phxn_vcn_bulk_io, bo_handle) == 8u);
    assert(offsetof(struct phxn_vcn_bulk_io, bytes) == 12u);
    assert(offsetof(struct phxn_vcn_bulk_io, arena_offset) == 16u);
    assert(offsetof(struct phxn_vcn_bulk_io, bo_offset) == 24u);
    assert(offsetof(struct phxn_vcn_bulk_io, status) == 32u);
    assert(offsetof(struct phxn_vcn_bulk_io, copied) == 36u);

    // Selectors 130/131: dynamic VCN GPUVM BO structs.
    assert(sizeof(struct phxn_vcn_bo) == 64u);
    assert(offsetof(struct phxn_vcn_bo, abi) == 0u);
    assert(offsetof(struct phxn_vcn_bo, handle) == 4u);
    assert(offsetof(struct phxn_vcn_bo, op) == 8u);
    assert(offsetof(struct phxn_vcn_bo, flags) == 12u);
    assert(offsetof(struct phxn_vcn_bo, size) == 16u);
    assert(offsetof(struct phxn_vcn_bo, alignment) == 24u);
    assert(offsetof(struct phxn_vcn_bo, va) == 32u);
    assert(offsetof(struct phxn_vcn_bo, bo_handle) == 40u);
    assert(offsetof(struct phxn_vcn_bo, status) == 44u);
    assert(offsetof(struct phxn_vcn_bo, reserved) == 48u);
    assert(sizeof(struct phxn_vcn_bo_io) == 56u);
    assert(offsetof(struct phxn_vcn_bo_io, handle) == 0u);
    assert(offsetof(struct phxn_vcn_bo_io, op) == 4u);
    assert(offsetof(struct phxn_vcn_bo_io, bo_handle) == 8u);
    assert(offsetof(struct phxn_vcn_bo_io, staging_handle) == 12u);
    assert(offsetof(struct phxn_vcn_bo_io, bo_offset) == 16u);
    assert(offsetof(struct phxn_vcn_bo_io, staging_offset) == 24u);
    assert(offsetof(struct phxn_vcn_bo_io, bytes) == 32u);
    assert(offsetof(struct phxn_vcn_bo_io, status) == 36u);
    assert(offsetof(struct phxn_vcn_bo_io, copied) == 40u);
    assert(offsetof(struct phxn_vcn_bo_io, reserved) == 44u);

    // ctx_in: every field is naturally aligned and reserved[] closes the struct.
    assert(offsetof(struct phxn_vcn_ctx_in, abi) == 0u);
    assert(offsetof(struct phxn_vcn_ctx_in, op) == 4u);
    assert(offsetof(struct phxn_vcn_ctx_in, handle) == 8u);
    assert(offsetof(struct phxn_vcn_ctx_in, codec) == 12u);
    assert(offsetof(struct phxn_vcn_ctx_in, coded_width) == 16u);
    assert(offsetof(struct phxn_vcn_ctx_in, coded_height) == 20u);
    assert(offsetof(struct phxn_vcn_ctx_in, bit_depth) == 24u);
    assert(offsetof(struct phxn_vcn_ctx_in, dpb_slots) == 28u);
    assert(offsetof(struct phxn_vcn_ctx_in, ring_dwords) == 32u);
    assert(offsetof(struct phxn_vcn_ctx_in, flags) == 36u);
    assert(offsetof(struct phxn_vcn_ctx_in, reserved) == 40u);
    assert(offsetof(struct phxn_vcn_ctx_in, reserved) + sizeof(uint32_t) * 6u == 64u);

    // ctx_out: the unprivileged fields the client may read.
    assert(offsetof(struct phxn_vcn_ctx_out, handle) == 0u);
    assert(offsetof(struct phxn_vcn_ctx_out, vmid) == 4u);
    assert(offsetof(struct phxn_vcn_ctx_out, ring_dwords) == 8u);
    assert(offsetof(struct phxn_vcn_ctx_out, wb_dwords) == 12u);
    assert(offsetof(struct phxn_vcn_ctx_out, ring_va) == 16u);
    assert(offsetof(struct phxn_vcn_ctx_out, wb_va) == 24u);
    assert(offsetof(struct phxn_vcn_ctx_out, arena_bytes) == 32u);
    assert(offsetof(struct phxn_vcn_ctx_out, arena_va) == 40u);
    assert(offsetof(struct phxn_vcn_ctx_out, doorbell_offset) == 48u);
    assert(offsetof(struct phxn_vcn_ctx_out, power_state) == 52u);
    assert(offsetof(struct phxn_vcn_ctx_out, status) == 56u);
    assert(offsetof(struct phxn_vcn_ctx_out, reserved) == 60u);

    assert(offsetof(struct phxn_vcn_submit_in, handle) == 0u);
    assert(offsetof(struct phxn_vcn_submit_in, ib_dwords) == 4u);
    assert(offsetof(struct phxn_vcn_submit_in, timeout_ms) == 8u);
    assert(offsetof(struct phxn_vcn_submit_in, flags) == 12u);
    assert(offsetof(struct phxn_vcn_submit_in, ib_va) == 16u);
    assert(offsetof(struct phxn_vcn_submit_in, reserved) == 24u);

    assert(offsetof(struct phxn_vcn_submit_out, fence_seq) == 0u);
    assert(offsetof(struct phxn_vcn_submit_out, status) == 4u);
    assert(offsetof(struct phxn_vcn_submit_out, retired_seq) == 8u);
    assert(offsetof(struct phxn_vcn_submit_out, reserved) == 16u);

    assert(offsetof(struct phxn_vcn_wait_in, handle) == 0u);
    assert(offsetof(struct phxn_vcn_wait_in, timeout_ms) == 4u);
    assert(offsetof(struct phxn_vcn_wait_in, fence_seq) == 8u);

    assert(offsetof(struct phxn_vcn_stats_out, decodes) == 0u);
    assert(offsetof(struct phxn_vcn_stats_out, errors) == 8u);
    assert(offsetof(struct phxn_vcn_stats_out, power_state) == 16u);
    assert(offsetof(struct phxn_vcn_stats_out, ctx_active) == 20u);
    assert(offsetof(struct phxn_vcn_stats_out, power_ref) == 24u);
    assert(offsetof(struct phxn_vcn_stats_out, resets) == 28u);
    assert(offsetof(struct phxn_vcn_stats_out, retired_seq) == 32u);
    assert(offsetof(struct phxn_vcn_stats_out, reserved) == 40u);
}

void testValueContracts() {
    assert(PHXN_VCN_OP_CREATE == 1u && PHXN_VCN_OP_RELEASE == 2u);
    assert(PHXN_VCN_F_GPUVM == 1u && PHXN_VCN_F_MC == 2u && PHXN_VCN_F_COHERENT_MC == 4u);
    assert(PHXN_VCN_F_GPUVM_BO == 16u && PHXN_VCN_CTX_F_GPUVM_BO == 2u);
    assert(PHXN_VCN_CTX_F_MC_ARENA == 1u);
    assert((PHXN_VCN_F_COHERENT_MC & (PHXN_VCN_F_GPUVM | PHXN_VCN_F_MC)) == 0u);
    assert((PHXN_VCN_F_GPUVM_BO & (PHXN_VCN_F_GPUVM | PHXN_VCN_F_MC | PHXN_VCN_F_COHERENT_MC)) == 0u);
    assert(PHXN_VCN_BO_OP_CREATE == 1u && PHXN_VCN_BO_OP_FREE == 2u && PHXN_VCN_BO_OP_QUERY == 3u);
    assert(PHXN_VCN_BO_F_EXEC == 1u && PHXN_VCN_BO_F_READ == 2u && PHXN_VCN_BO_F_WRITE == 4u &&
           PHXN_VCN_BO_F_NO_HIGH_UMA == 8u);
    assert(PHXN_VCN_BO_IO_BO_TO_STAGING == 1u && PHXN_VCN_BO_IO_STAGING_TO_BO == 2u);
    assert(PHXN_VCN_MAX_BO_BYTES == 512ull * 1024ull * 1024ull);
    assert(PHXN_VCN_BO_CTX_CAP == 1024ull * 1024ull * 1024ull);
    assert(PHXN_VCN_BO_CONN_CAP == 2ull * 1024ull * 1024ull * 1024ull);
    assert(PHXN_VCN_BO_IO_MAX == 32ull * 1024ull * 1024ull);
    assert(PHXN_VCN_CODEC_AVC1 == 0x61766331u);
    assert(PHXN_VCN_CODEC_HVC1 == 0x68766331u);
    assert(PHXN_VCN_CODEC_VP9 == 0x76703039u);
    assert(PHXN_VCN_CODEC_AV1 == 0x61763031u);
    assert(PHXN_VCN_WAIT_RETIRED == 0u && PHXN_VCN_WAIT_PENDING == 1u &&
           PHXN_VCN_WAIT_FAULTED == 2u);
    assert(PHXN_VCN_MAX_WAIT_MS == 3000u);
    assert(PHXN_VCN_MAX_IB_DW == 256u * 1024u);
    assert(PHXN_VCN_MIN_RING_DW == 256u && PHXN_VCN_MAX_RING_DW == 4096u);
    assert(PHXN_VCN_MAX_CTX == 8u && PHXN_VCN_MAX_TOTAL_CTX == 64u && PHXN_VCN_MAX_DPB == 32u &&
           PHXN_VCN_MAX_INFLIGHT == 8u);
    assert(PHXN_VCN_MAX_ARENA == 512ull * 1024ull * 1024ull);
    assert(PHXN_VCN_MAX_MC_ARENA == 128ull * 1024ull * 1024ull);
    assert(PHXN_VCN_MAX_DIM == 8192u);
    assert(PHXN_VCN_BULK_IO_MAX == 32u * 1024u * 1024u);
    assert(PHXN_VCN_BULK_BO_TO_ARENA == 1u && PHXN_VCN_BULK_ARENA_TO_BO == 2u);
    // One bulk call can never exceed the largest coherent arena.
    assert(PHXN_VCN_BULK_IO_MAX < PHXN_VCN_MAX_MC_ARENA);
}

void testReservedZeroContract() {
    // A well-formed CREATE request zeroes every reserved byte. This mirrors the kernel's rule: a
    // non-zero reserved word is rejected before any state changes.
    struct phxn_vcn_ctx_in in {};
    in.abi = PHXN_VCN_ABI;
    in.op = PHXN_VCN_OP_CREATE;
    in.codec = PHXN_VCN_CODEC_HVC1;
    in.coded_width = 1920;
    in.coded_height = 1080;
    in.bit_depth = 8;
    in.dpb_slots = 16;
    in.flags = PHXN_VCN_F_GPUVM;
    for (uint32_t i = 0; i < 6; i++)
        assert(in.reserved[i] == 0u);

    struct phxn_vcn_ctx_out out {};
    assert(out.ring_va == 0u && out.wb_va == 0u && out.doorbell_offset == 0u);

    // The submit struct's reserved word and flag word are zero for every legal request.
    struct phxn_vcn_submit_in submit {};
    submit.ib_va = 0x100000000ull;
    submit.ib_dwords = 8;
    submit.timeout_ms = 3000;
    assert(submit.flags == 0u);
    assert(submit.reserved == 0u);
    assert(u32(submit.handle) == 0u);
}

} // namespace

int main() {
    testSelectorNumbers();
    testCapabilityBitsDoNotCollide();
    testSizesAndOffsets();
    testValueContracts();
    testReservedZeroContract();
    printf("test_phx_vcn_abi: all checks passed\n");
    return 0;
}
