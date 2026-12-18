// SPDX-License-Identifier: MIT
// test_vcn_abi.cpp — the canonical VCN 4.0.2 ABI and the pure validation rules (no Device, no OS).
#include "os_sim_harness.h"

#include <stddef.h>

#include "PhxVcnABI.h"
#include "vcn/vcn_device.h"

using namespace phx;

static phxn_vcn_ctx_in ctxIn(uint32_t op) {
    phxn_vcn_ctx_in in{};
    in.abi = PHXN_VCN_ABI;
    in.op = op;
    in.codec = 0x68766331u;   // 'hvc1'
    in.coded_width = 1920;
    in.coded_height = 1080;
    in.bit_depth = 8;
    in.dpb_slots = 8;
    in.flags = PHXN_VCN_F_GPUVM;
    return in;
}

static void testWire() {
    CHECK_EQ(sizeof(phxn_vcn_ctx_in), 64u);
    CHECK_EQ(sizeof(phxn_vcn_ctx_out), 64u);
    CHECK_EQ(sizeof(phxn_vcn_submit_in), 32u);
    CHECK_EQ(sizeof(phxn_vcn_submit_out), 24u);
    CHECK_EQ(sizeof(phxn_vcn_wait_in), 16u);
    CHECK_EQ(sizeof(phxn_vcn_wait_out), 16u);
    CHECK_EQ(sizeof(phxn_vcn_stats_out), 48u);
    CHECK_EQ(sizeof(phxn_vcn_arena_io), 1056u);
    CHECK_EQ(sizeof(phxn_vcn_bulk_io), 40u);
    CHECK_EQ(sizeof(phxn_vcn_bo), 64u);
    CHECK_EQ(sizeof(phxn_vcn_bo_io), 56u);
    CHECK_EQ(offsetof(phxn_vcn_bo, size), 16u);
    CHECK_EQ(offsetof(phxn_vcn_bo, alignment), 24u);
    CHECK_EQ(offsetof(phxn_vcn_bo, va), 32u);
    CHECK_EQ(offsetof(phxn_vcn_bo, bo_handle), 40u);
    CHECK_EQ(offsetof(phxn_vcn_bo, status), 44u);
    CHECK_EQ(offsetof(phxn_vcn_bo, reserved), 48u);
    CHECK_EQ(offsetof(phxn_vcn_bo_io, bo_offset), 16u);
    CHECK_EQ(offsetof(phxn_vcn_bo_io, staging_offset), 24u);
    CHECK_EQ(offsetof(phxn_vcn_bo_io, bytes), 32u);
    CHECK_EQ(offsetof(phxn_vcn_bo_io, status), 36u);
    CHECK_EQ(offsetof(phxn_vcn_bo_io, copied), 40u);
    CHECK_EQ(offsetof(phxn_vcn_bo_io, reserved), 44u);
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_CTX), 120u);
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_CTX_RELEASE), 121u);
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_SUBMIT), 122u);
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_WAIT), 123u);
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_STATS), 124u);
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_STAGE_FW), 125u);
    CHECK_EQ(uint64_t(PHXN_HELLO_F_VCN), uint64_t(1) << 11);
    CHECK_EQ(uint64_t(PHXN_INFO_VCN), uint64_t(1) << 9);
    CHECK_EQ(uint64_t(PHXN_HELLO_F_VCN_GPUVMB), uint64_t(1) << 12);
    CHECK_EQ(uint64_t(PHXN_INFO_VCN_GPUVMB), uint64_t(1) << 10);
    CHECK_EQ(uint32_t(PHXN_VCN_ABI), 1u);
    CHECK_EQ(uint32_t(PHXN_VCN_OP_CREATE), 1u);
    CHECK_EQ(uint32_t(PHXN_VCN_OP_RELEASE), 2u);
    // Stage 1 dynamic VCN GPUVM BOs: selectors 130/131, flags, quotas and operations.
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_BO), 130u);
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_BO_IO), 131u);
    CHECK_EQ(uint32_t(PHXN_VCN_F_GPUVM_BO), 1u << 4);
    CHECK_EQ(uint32_t(PHXN_VCN_CTX_F_GPUVM_BO), 1u << 1);
    CHECK_EQ(uint32_t(PHXN_VCN_BO_OP_CREATE), 1u);
    CHECK_EQ(uint32_t(PHXN_VCN_BO_OP_FREE), 2u);
    CHECK_EQ(uint32_t(PHXN_VCN_BO_OP_QUERY), 3u);
    CHECK_EQ(uint32_t(PHXN_VCN_BO_F_EXEC), 1u << 0);
    CHECK_EQ(uint32_t(PHXN_VCN_BO_IO_BO_TO_STAGING), 1u);
    CHECK_EQ(uint32_t(PHXN_VCN_BO_IO_STAGING_TO_BO), 2u);
    CHECK_EQ(uint64_t(PHXN_VCN_MAX_BO_BYTES), 512ull << 20);
    CHECK_EQ(uint64_t(PHXN_VCN_BO_CTX_CAP), 1ull << 30);
    CHECK_EQ(uint64_t(PHXN_VCN_BO_CONN_CAP), 2ull << 30);
    CHECK_EQ(uint32_t(PHXN_VCN_BO_IO_MAX), 32u << 20);
    // Stage 6E coherent all-MC arena: added without moving a single existing field.
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_ARENA_IO), 126u);
    CHECK_EQ(uint64_t(PHXN_VCN_MAX_MC_ARENA), 128ull << 20);
    CHECK_EQ(uint32_t(PHXN_VCN_F_COHERENT_MC), 4u);
    CHECK_EQ(uint32_t(PHXN_VCN_CTX_F_MC_ARENA), 1u);
    // Stage 9A bulk transfer: a new selector and struct, with selector 126 untouched.
    CHECK_EQ(uint32_t(PHXN_SEL_VCN_BULK_IO), 127u);
    CHECK_EQ(uint32_t(PHXN_VCN_BULK_IO_MAX), 32u << 20);
    CHECK_EQ(uint32_t(PHXN_VCN_BULK_BO_TO_ARENA), 1u);
    CHECK_EQ(uint32_t(PHXN_VCN_BULK_ARENA_TO_BO), 2u);
    CHECK_EQ(offsetof(phxn_vcn_bulk_io, bytes), 12u);
    CHECK_EQ(offsetof(phxn_vcn_bulk_io, arena_offset), 16u);   // 8-byte aligned on the wire
    CHECK_EQ(offsetof(phxn_vcn_bulk_io, bo_offset), 24u);
    CHECK_EQ(offsetof(phxn_vcn_bulk_io, status), 32u);
    CHECK_EQ(offsetof(phxn_vcn_bulk_io, copied), 36u);
}

static void testCtxValidation() {
    const bool root = true, user = false;
    CHECK(vcn::Device::validateCtxIn(ctxIn(PHXN_VCN_OP_CREATE), user, false) == Status::Ok);
    CHECK(vcn::Device::validateCtxIn(ctxIn(PHXN_VCN_OP_CREATE), root, false) == Status::Ok);

    // ABI / op / reserved
    phxn_vcn_ctx_in in = ctxIn(PHXN_VCN_OP_CREATE);
    in.abi = 2;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::Unsupported);
    in = ctxIn(3);
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.reserved[5] = 1;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);

    // RELEASE: only a live handle range is well formed; no codec/dimension requirement.
    phxn_vcn_ctx_in rel = ctxIn(PHXN_VCN_OP_RELEASE);
    rel.handle = 0;
    CHECK(vcn::Device::validateCtxIn(rel, user, false) == Status::BadArgument);
    rel.handle = PHXN_VCN_MAX_TOTAL_CTX + 1;
    CHECK(vcn::Device::validateCtxIn(rel, user, false) == Status::BadArgument);
    rel.handle = 7;
    CHECK(vcn::Device::validateCtxIn(rel, user, false) == Status::Ok);

    // CREATE must not carry a handle, and the codec/geometry/depth/dpb/ring rules are exact.
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.handle = 1;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.codec = 0x61766331u;   // 'avc1' with 10-bit is refused
    in.bit_depth = 10;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.coded_width = 15;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in.coded_width = PHXN_VCN_MAX_DIM + 2;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.coded_height = 1081;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.dpb_slots = 0;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in.dpb_slots = PHXN_VCN_MAX_DPB + 1;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.ring_dwords = 1000;   // not a power of two
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in.ring_dwords = PHXN_VCN_DEFAULT_RING_DW;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::Ok);

    // flags: GPUVM is mandatory unprivileged; MC is unprivileged-refused and root+debug only.
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.flags = 0;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.flags = PHXN_VCN_F_GPUVM | PHXN_VCN_F_MC;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::Unsupported);
    CHECK(vcn::Device::validateCtxIn(in, root, false) == Status::Unsupported);   // root but not phxdebug
    CHECK(vcn::Device::validateCtxIn(in, root, true) == Status::Ok);
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.flags = 8;   // no such mode bit
    CHECK(vcn::Device::validateCtxIn(in, root, true) == Status::BadArgument);

    // Coherent all-MC arena (Stage 6E): client-visible, so unprivileged is fine; it is a distinct linear mode and
    // therefore exclusive with the debug-only F_MC. The flag alone (no GPUVM bit) is a complete request.
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.flags = PHXN_VCN_F_COHERENT_MC;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::Ok);
    CHECK(vcn::Device::validateCtxIn(in, root, false) == Status::Ok);
    in.flags = PHXN_VCN_F_MC | PHXN_VCN_F_COHERENT_MC;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    CHECK(vcn::Device::validateCtxIn(in, root, true) == Status::BadArgument);
    in.flags = 0;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    CHECK(vcn::Device::validateCtxIn(in, root, true) == Status::BadArgument);

    // Stage 1 dynamic VCN GPUVM: unprivileged, its own exclusive mode, combinable with F_ENCODE only.
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.flags = PHXN_VCN_F_GPUVM_BO;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::Ok);
    CHECK(vcn::Device::validateCtxIn(in, root, false) == Status::Ok);
    in.flags = PHXN_VCN_F_GPUVM_BO | PHXN_VCN_F_ENCODE;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::Ok);
    in.flags = PHXN_VCN_F_GPUVM_BO | PHXN_VCN_F_COHERENT_MC;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in.flags = PHXN_VCN_F_GPUVM_BO | PHXN_VCN_F_GPUVM;
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);
    in.flags = PHXN_VCN_F_GPUVM_BO | PHXN_VCN_F_MC;
    CHECK(vcn::Device::validateCtxIn(in, root, true) == Status::BadArgument);
    in.flags = PHXN_VCN_F_GPUVM_BO | (1u << 20);
    CHECK(vcn::Device::validateCtxIn(in, user, false) == Status::BadArgument);

    // Selector 130 wire validation: op/ABI/reserved/size/alignment/handle rules.
    phxn_vcn_bo b{};
    b.abi = PHXN_VCN_ABI;
    b.op = PHXN_VCN_BO_OP_CREATE;
    b.handle = 1;
    b.size = 4096;
    CHECK(vcn::Device::validateBoIn(b) == Status::Ok);
    b.abi = 2;
    CHECK(vcn::Device::validateBoIn(b) == Status::Unsupported);
    b.abi = PHXN_VCN_ABI;
    b.op = 9;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
    b.op = PHXN_VCN_BO_OP_CREATE;
    b.reserved[0] = 1;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
    b.reserved[0] = 0;
    b.size = 0;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
    b.size = PHXN_VCN_MAX_BO_BYTES + 4096;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
    b.size = 4096;
    b.alignment = 1000;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
    b.alignment = 8192;
    CHECK(vcn::Device::validateBoIn(b) == Status::Ok);
    b.alignment = 0;
    b.flags = 1u << 30;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
    b.flags = PHXN_VCN_BO_F_EXEC;
    CHECK(vcn::Device::validateBoIn(b) == Status::Ok);
    b.op = PHXN_VCN_BO_OP_FREE;
    b.flags = 0;
    b.bo_handle = 0;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
    b.bo_handle = 1;
    CHECK(vcn::Device::validateBoIn(b) == Status::Ok);
    b.handle = 0;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
    b.handle = PHXN_VCN_MAX_TOTAL_CTX + 1;
    CHECK(vcn::Device::validateBoIn(b) == Status::BadArgument);
}

static void testSubmitValidation() {
    phxn_vcn_submit_in in{};
    in.handle = 1;
    in.ib_dwords = 16;
    in.timeout_ms = 1000;
    in.ib_va = 0x10000;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::Ok);

    in.handle = 0;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.handle = PHXN_VCN_MAX_TOTAL_CTX + 1;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.handle = 1;
    in.ib_dwords = 0;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.ib_dwords = PHXN_VCN_MAX_IB_DW + 1;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.ib_dwords = 16;
    in.timeout_ms = 0;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.timeout_ms = PHXN_VCN_MAX_WAIT_MS + 1;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.timeout_ms = 1000;
    in.flags = 1;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.flags = 0;
    in.reserved = 1;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.reserved = 0;
    in.ib_va = 0x10002;   // 2-byte aligned
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.ib_va = 0x0000800000000000ull;   // non-canonical
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.ib_va = 0xFFFF800000000000ull;   // canonical high half
    CHECK(vcn::Device::validateSubmitIn(in) == Status::Ok);
    // Overflow-safe even at the top of the address space.
    in.ib_va = 0xFFFFFFFFFFFFFFFCull;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
}

static void testWaitValidation() {
    phxn_vcn_wait_in in{};
    in.handle = 1;
    in.fence_seq = 1;
    CHECK(vcn::Device::validateWaitIn(in) == Status::Ok);
    in.handle = 0;
    CHECK(vcn::Device::validateWaitIn(in) == Status::BadArgument);
    in.handle = 1;
    in.timeout_ms = PHXN_VCN_MAX_WAIT_MS + 1;
    CHECK(vcn::Device::validateWaitIn(in) == Status::BadArgument);
    in.timeout_ms = 0;
    CHECK(vcn::Device::validateWaitIn(in) == Status::Ok);   // 0 is a non-blocking poll
    in.fence_seq = 0;
    CHECK(vcn::Device::validateWaitIn(in) == Status::BadArgument);
}

static void testArena() {
    CHECK_EQ(uint64_t(PHXN_VCN_MAX_ARENA), uint64_t(512) << 20);
    phxn_vcn_ctx_in in = ctxIn(PHXN_VCN_OP_CREATE);
    const uint64_t small = vcn::Device::ctxArenaBytes(in, PHXN_VCN_DEFAULT_RING_DW);
    CHECK(small > (128u << 10) + (512u << 10));
    CHECK(small < PHXN_VCN_MAX_ARENA);

    // 1080p HEVC Main10 with a full DPB must fit (about 106 MiB with NV12-sized P010 frames).
    in = ctxIn(PHXN_VCN_OP_CREATE);
    in.codec = 0x68766331u;
    in.bit_depth = 10;
    in.coded_width = 1920;
    in.coded_height = 1080;
    in.dpb_slots = 16;
    const uint64_t hd10 = vcn::Device::ctxArenaBytes(in, PHXN_VCN_DEFAULT_RING_DW);
    CHECK(hd10 > (100ull << 20));
    CHECK(hd10 < PHXN_VCN_MAX_ARENA);

    // 4K HEVC Main10 with a 16-frame DPB must fit too (about 423 MiB), which 64 MiB never did.
    in.coded_width = 3840;
    in.coded_height = 2160;
    const uint64_t uhd10 = vcn::Device::ctxArenaBytes(in, PHXN_VCN_DEFAULT_RING_DW);
    CHECK(uhd10 > (400ull << 20));
    CHECK(uhd10 < PHXN_VCN_MAX_ARENA);

    // Abuse still fails: a 32-frame 4K Main10 DPB, and the maximum geometry at 10 bits with 32 slots.
    in.dpb_slots = PHXN_VCN_MAX_DPB;
    CHECK(vcn::Device::ctxArenaBytes(in, PHXN_VCN_DEFAULT_RING_DW) > PHXN_VCN_MAX_ARENA);
    in.coded_width = 8192;
    in.coded_height = 8192;
    const uint64_t huge = vcn::Device::ctxArenaBytes(in, PHXN_VCN_MAX_RING_DW);
    CHECK(huge > PHXN_VCN_MAX_ARENA);   // refused by create() before any allocation or power-up
}

int main() {
    testWire();
    testCtxValidation();
    testSubmitValidation();
    testWaitValidation();
    testArena();
    printf("test_vcn_abi: OK\n");
    return 0;
}
