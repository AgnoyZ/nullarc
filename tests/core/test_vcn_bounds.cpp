// SPDX-License-Identifier: MIT
// test_vcn_bounds.cpp — adversarial address/length/theight boundaries: every refusal is decided before the ring,
// the counters or the power state move, and a valid neighbour of each refused value is still accepted.
#include "os_sim_harness.h"

#include "vcn/vcn_device.h"

using namespace phx;

// The shell's BoTable::ibMcAddress() result for a submission the tests expect to be admitted; the address-field
// boundary tests are about the VA contract, so this is just a 4-byte-aligned MC value.
static constexpr uint64_t kIbMc = 0x0000000080000000ull;

namespace {

struct Sim {
    phx_os_ctx *os = nullptr;
    Sim() {
        struct phx_os_pci_info info{};
        info.bar5_len = 1u << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1;
        cfg.mmio_dwords = 4096;
        phx_os_sim_configure(os, &cfg);
    }
    ~Sim() { phx_os_ctx_destroy(os); }
};

struct FakeBackend final : public vcn::Backend {
    uint32_t ring[1024] = {};
    uint32_t kicks = 0;
    uint32_t programs = 0;
    uint32_t rptr = 0;
    Status kernelRing(uint32_t **kva, uint32_t *dw, uint64_t *mc, uint64_t *va, uint32_t *fd) override {
        *kva = ring;
        *dw = 1024;
        *mc = 0x8000000000ull;
        *va = 0x900000ull;
        *fd = 1024;
        return Status::Ok;
    }
    Status kick(uint64_t) override { kicks++; return Status::Ok; }
    Status ringRptr(uint32_t *out) override { *out = rptr; return Status::Ok; }
    Status programVmid(uint32_t, uint64_t) override { programs++; return Status::Ok; }
    Status powerUp() override { return Status::Ok; }
    Status powerDown() override { rptr = 0; return Status::Ok; }
    uint32_t fenceValue() override { return 0; }
};

phxn_vcn_ctx_in smallCtx() {
    phxn_vcn_ctx_in in{};
    in.abi = PHXN_VCN_ABI;
    in.op = PHXN_VCN_OP_CREATE;
    in.codec = 0x68766331u;
    in.coded_width = 320;
    in.coded_height = 240;
    in.bit_depth = 8;
    in.dpb_slots = 2;
    in.flags = PHXN_VCN_F_GPUVM;
    return in;
}

phxn_vcn_submit_in submitAt(uint64_t va, uint32_t dwords = 16) {
    phxn_vcn_submit_in in{};
    in.handle = 1;
    in.ib_dwords = dwords;
    in.ib_va = va;
    in.timeout_ms = 100;
    return in;
}

} // namespace

static void testAddressBoundaries() {
    // Canonical low half.
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x0)) == Status::Ok);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x4)) == Status::Ok);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x00007FFFFFFFFFFCull)) == Status::Ok);
    // The first non-canonical low value and its neighbours.
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x0000800000000000ull)) == Status::BadArgument);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x0000800000000004ull)) == Status::BadArgument);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x0000FFFFFFFFFFFFull)) == Status::BadArgument);
    // Canonical high half, and the hole above it.
    CHECK(vcn::Device::validateSubmitIn(submitAt(0xFFFF800000000000ull)) == Status::Ok);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0xFFFFFFFFFFFFFFFCull)) == Status::BadArgument);   // canonical but overflows
    CHECK(vcn::Device::validateSubmitIn(submitAt(0xFFFFFFFFFFFFFFF8ull, 2)) == Status::BadArgument);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0xFFFFFFFFFFFFFFF0ull, 3)) == Status::Ok);   // 12 bytes below the top
    CHECK(vcn::Device::validateSubmitIn(submitAt(0xFFFFFFFFFFFFFFF0ull, 4)) == Status::BadArgument);   // 16 would cross
    CHECK(vcn::Device::validateSubmitIn(submitAt(0xFFFF7FFFFFFFFFFCull)) == Status::BadArgument);   // hole

    // Alignment: 1, 2 and 3 bytes of skew are all refused; 4-byte steps are fine.
    for (uint64_t skew = 1; skew < 4; skew++) {
        CHECK(vcn::Device::validateSubmitIn(submitAt(0x10000 + skew)) == Status::BadArgument);
        CHECK(vcn::Device::validateSubmitIn(submitAt(0xFFFF800000000000ull + skew)) == Status::BadArgument);
    }
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x10000 + 4)) == Status::Ok);

    // Length boundaries at both ends, with the largest legal near-top address.
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x10000, 0)) == Status::BadArgument);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x10000, 1)) == Status::Ok);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x10000, PHXN_VCN_MAX_IB_DW)) == Status::Ok);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x10000, PHXN_VCN_MAX_IB_DW + 1)) == Status::BadArgument);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x10000, 0xFFFFFFFFu)) == Status::BadArgument);
    // A 4-dword IB that starts in the canonical low half and ends past it is still a well-formed request; the EXEC
    // cover check is what bounds the buffer, not this length check (which only guards the 64-bit wrap).
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x00007FFFFFFFFFFCull, 1)) == Status::Ok);
    CHECK(vcn::Device::validateSubmitIn(submitAt(0x00007FFFFFFFFFFCull, 2)) == Status::Ok);

    // Timeout: 0 is not a legal submit timeout; 3000 is the ceiling; 3001 and UINT32_MAX are refused.
    phxn_vcn_submit_in in = submitAt(0x10000);
    in.timeout_ms = 0;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.timeout_ms = 1;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::Ok);
    in.timeout_ms = PHXN_VCN_MAX_WAIT_MS;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::Ok);
    in.timeout_ms = PHXN_VCN_MAX_WAIT_MS + 1;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
    in.timeout_ms = 0xFFFFFFFFu;
    CHECK(vcn::Device::validateSubmitIn(in) == Status::BadArgument);
}

static void testNoMutationOnRefusal() {
    Sim sim;
    FakeBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x81000000ull, 403600);
    uint32_t h = 0;
    phxn_vcn_ctx_out co{};
    vcn::CtxInfo info{};
    info.vmid = 8;
    info.pageTableBase = 0x100000;
    CHECK(dev.create(1, smallCtx(), info, false, false, &h, &co) == Status::Ok);

    const uint64_t decodes = dev.decodes(), errors = dev.errors();
    const uint32_t kicks = be.kicks;
    uint32_t ringCopy[1024];
    memcpy(ringCopy, be.ring, sizeof(ringCopy));

    // A battery of refusals: each must leave the ring, the submission counter and the kick counter untouched.
    const uint64_t badVas[] = {
        0x0000800000000000ull, 0x0000FFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFCull, 0xFFFF7FFFFFFFFFFCull,
        0x10002, 0x10001, 0x10003,
    };
    phxn_vcn_submit_out so{};
    for (uint64_t va : badVas) {
        CHECK(dev.submit(1, submitAt(va), true, true, kIbMc, &so) == Status::BadArgument);
        CHECK_EQ(so.status, static_cast<uint32_t>(Status::BadArgument));
    }
    phxn_vcn_submit_in in = submitAt(0x10000);
    in.ib_dwords = 0;
    CHECK(dev.submit(1, in, true, true, kIbMc, &so) == Status::BadArgument);
    in = submitAt(0x10000);
    in.ib_dwords = PHXN_VCN_MAX_IB_DW + 1;
    CHECK(dev.submit(1, in, true, true, kIbMc, &so) == Status::BadArgument);
    in = submitAt(0x10000);
    in.timeout_ms = 0;
    CHECK(dev.submit(1, in, true, true, kIbMc, &so) == Status::BadArgument);
    in = submitAt(0x10000);
    in.flags = 1;
    CHECK(dev.submit(1, in, true, true, kIbMc, &so) == Status::BadArgument);
    in = submitAt(0x10000);
    in.reserved = 1;
    CHECK(dev.submit(1, in, true, true, kIbMc, &so) == Status::BadArgument);

    CHECK_EQ(be.kicks, kicks);
    CHECK_EQ(dev.decodes(), decodes);
    CHECK(memcmp(be.ring, ringCopy, sizeof(ringCopy)) == 0);
    // Exactly the 7 addresses and 5 shape refusals above moved the device error counter.
    CHECK_EQ(dev.errors(), errors + 12u);

    // A well-formed submit now succeeds and writes the ring: proof the refusals above wrote nothing.
    CHECK(dev.submit(1, submitAt(0x10000), true, true, kIbMc, &so) == Status::Ok);
    CHECK_EQ(be.kicks, kicks + 1);
    CHECK_EQ(dev.decodes(), decodes + 1);
    CHECK(memcmp(be.ring, ringCopy, sizeof(ringCopy)) != 0);
    dev.destroy();
}

static void testWaitPollBoundaries() {
    Sim sim;
    FakeBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x81000000ull, 403600);
    uint32_t h = 0;
    phxn_vcn_ctx_out co{};
    vcn::CtxInfo info{};
    info.vmid = 8;
    info.pageTableBase = 0x100000;
    CHECK(dev.create(1, smallCtx(), info, false, false, &h, &co) == Status::Ok);

    phxn_vcn_submit_out so{};
    CHECK(dev.submit(1, submitAt(0x10000), true, true, kIbMc, &so) == Status::Ok);

    // timeout 0 is a legal non-blocking poll: pending (state 1) while the fence is behind.
    phxn_vcn_wait_in wi{};
    wi.handle = h;
    wi.fence_seq = so.fence_seq;
    wi.timeout_ms = 0;
    phxn_vcn_wait_out wo{};
    CHECK(dev.wait(1, wi, true, &wo) == Status::Ok);
    CHECK_EQ(wo.state, 1u);
    CHECK_EQ(wo.retired_seq, 0ull);

    // Boundary fence sequences are validated without consulting the ring.
    wi.fence_seq = 0;
    CHECK(dev.wait(1, wi, true, &wo) == Status::BadArgument);
    wi.fence_seq = 0xFFFFFFFFFFFFFFFFull;
    CHECK(dev.wait(1, wi, true, &wo) == Status::BadArgument);   // never issued by this context
    wi.fence_seq = so.fence_seq;
    wi.timeout_ms = PHXN_VCN_MAX_WAIT_MS + 1;
    CHECK(dev.wait(1, wi, true, &wo) == Status::BadArgument);
    // handle bounds.
    wi.timeout_ms = 0;
    wi.handle = 0;
    CHECK(dev.wait(1, wi, true, &wo) == Status::BadArgument);
    wi.handle = PHXN_VCN_MAX_TOTAL_CTX + 1;
    CHECK(dev.wait(1, wi, true, &wo) == Status::BadArgument);
    CHECK_EQ(be.kicks, 1u);
    CHECK_EQ(dev.resets(), 0u);   // none of the refusals triggered a recovery
    dev.destroy();
}

static phxn_vcn_ctx_in arenaCtx(uint32_t w, uint32_t h, uint32_t depth, uint32_t dpb) {
    phxn_vcn_ctx_in in{};
    in.abi = PHXN_VCN_ABI;
    in.op = PHXN_VCN_OP_CREATE;
    in.codec = 0x68766331u;
    in.coded_width = w;
    in.coded_height = h;
    in.bit_depth = depth;
    in.dpb_slots = dpb;
    in.flags = PHXN_VCN_F_GPUVM;
    return in;
}

static void testArenaBoundaries() {
    // 1080p and 4K HEVC Main10 with a 16-frame DPB fit the raised 512 MiB arena; both were refused at 64 MiB.
    const uint32_t dims[2][2] = {{1920, 1080}, {3840, 2160}};
    for (const auto &d : dims) {
        const phxn_vcn_ctx_in in = arenaCtx(d[0], d[1], 10, 16);
        CHECK(vcn::Device::validateCtxIn(in, false, false) == Status::Ok);
        const uint64_t arena = vcn::Device::ctxArenaBytes(in, PHXN_VCN_DEFAULT_RING_DW);
        CHECK(arena > (64ull << 20));   // the old ceiling would have refused it
        CHECK(arena <= PHXN_VCN_MAX_ARENA);
    }

    // End to end through create(): the 4K Main10 context is admitted, while the largest legal geometry at 10 bits
    // with a 32-frame DPB is refused by the arena gate; a width past PHXN_VCN_MAX_DIM is refused by validation.
    Sim sim;
    FakeBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x81000000ull, 403600);
    uint32_t h = 0;
    phxn_vcn_ctx_out co{};
    vcn::CtxInfo info{};
    info.vmid = 8;
    info.pageTableBase = 0x100000;
    CHECK(dev.create(1, arenaCtx(3840, 2160, 10, 16), info, false, false, &h, &co) == Status::Ok);
    CHECK_EQ(co.arena_bytes, 0u);   // the client owns its buffers; no arena is charged to the kernel
    CHECK_EQ(be.programs, 1u);
    CHECK(dev.create(2, arenaCtx(8192, 8192, 10, PHXN_VCN_MAX_DPB), info, false, false, &h, &co) == Status::NoResources);
    CHECK_EQ(co.status, static_cast<uint32_t>(Status::NoResources));
    phxn_vcn_ctx_in over = arenaCtx(8194, 2160, 10, 16);
    CHECK(vcn::Device::validateCtxIn(over, false, false) == Status::BadArgument);
    dev.destroy();
}

int main() {
    testAddressBoundaries();
    testNoMutationOnRefusal();
    testWaitPollBoundaries();
    testArenaBoundaries();
    printf("test_vcn_bounds: OK\n");
    return 0;
}
