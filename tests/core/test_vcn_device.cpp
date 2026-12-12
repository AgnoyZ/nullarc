// SPDX-License-Identifier: MIT
// test_vcn_device.cpp — the VCN state machine over a fake backend: gate, firmware latch, quotas, the power
// reference count, submit/wait, inflight, recovery, suspend/resume and idempotent cleanup.
#include "os_sim_harness.h"

#include "vcn/vcn_device.h"

using namespace phx;

namespace {

struct Sim {
    phx_os_ctx *os = nullptr;
    Sim() {
        struct phx_os_pci_info info{};
        info.vendor = 0x1002;
        info.device = 0x1900;
        info.bar5_len = 1u << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1;
        cfg.log_to_stderr = 0;
        cfg.mmio_dwords = 4096;
        phx_os_sim_configure(os, &cfg);
    }
    ~Sim() { phx_os_ctx_destroy(os); }
};

struct FakeBackend final : public vcn::Backend {
    uint32_t ring[1024] = {};
    uint32_t fence = 0;
    uint64_t ringMc = 0x8000000000ull;
    uint64_t fenceVa = 0x900000ull;
    bool failUp = false, failDown = false, failKick = false;
    uint32_t powerUps = 0, powerDowns = 0, kicks = 0;

    Status powerUp() override {
        powerUps++;
        return failUp ? Status::Faulted : Status::Ok;
    }
    Status powerDown() override {
        powerDowns++;
        return failDown ? Status::Faulted : Status::Ok;
    }
    Status kernelRing(uint32_t **kva, uint32_t *dw, uint64_t *mc, uint64_t *va, uint32_t *fenceDw) override {
        *kva = ring;
        *dw = 1024;
        *mc = ringMc;
        *va = fenceVa;
        *fenceDw = 1024;
        return Status::Ok;
    }
    Status kick(uint64_t) override {
        kicks++;
        return failKick ? Status::NotReady : Status::Ok;
    }
    uint32_t fenceValue() override { return fence; }
};

phxn_vcn_ctx_in mkCtx(uint32_t flags = PHXN_VCN_F_GPUVM, uint32_t op = PHXN_VCN_OP_CREATE) {
    phxn_vcn_ctx_in in{};
    in.abi = PHXN_VCN_ABI;
    in.op = op;
    in.codec = 0x68766331u;
    in.coded_width = 1920;
    in.coded_height = 1080;
    in.bit_depth = 8;
    in.dpb_slots = 8;
    in.flags = flags;
    return in;
}

// A cheap context for the quota tests: the arena, not the geometry, is what the per-connection budget charges.
phxn_vcn_ctx_in mkSmall() {
    phxn_vcn_ctx_in in = mkCtx();
    in.coded_width = 320;
    in.coded_height = 240;
    in.dpb_slots = 1;
    return in;
}

vcn::CtxInfo mkInfo(uint32_t vmid = 8) {
    vcn::CtxInfo info{};
    info.vmid = vmid;
    info.pageTableBase = 0x100000ull + (uint64_t(vmid) << 12);
    info.pid = 4242;
    return info;
}

phxn_vcn_submit_in mkSubmit(uint32_t handle, uint32_t dwords = 16, uint64_t va = 0x20000, uint32_t to = 1000) {
    phxn_vcn_submit_in in{};
    in.handle = handle;
    in.ib_dwords = dwords;
    in.ib_va = va;
    in.timeout_ms = to;
    return in;
}

struct Dev {
    Sim sim;
    FakeBackend be;
    vcn::Device dev;
    uint32_t handle = 0;

    Dev() {
        CHECK(dev.init(sim.os, &be) == Status::Ok);
        dev.setGate(true);
        dev.noteFirmwareLoaded(0x81000000ull, 403600);
    }
    ~Dev() { dev.destroy(); }
};

} // namespace

static void testGateAndFirmware() {
    Sim sim;
    FakeBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    phxn_vcn_ctx_out out{};
    // Gate off: Unsupported, nothing powered, nothing allocated.
    CHECK(dev.create(1, mkCtx(), mkInfo(), false, false, nullptr, &out) == Status::Unsupported);
    CHECK_EQ(out.status, static_cast<uint32_t>(Status::Unsupported));
    CHECK_EQ(be.powerUps, 0u);
    CHECK_EQ(dev.ctxActive(), 0u);

    // Gate on but no firmware: fail closed before the backend is touched.
    dev.setGate(true);
    CHECK(dev.create(1, mkCtx(), mkInfo(), false, false, nullptr, &out) == Status::NotReady);
    CHECK_EQ(be.powerUps, 0u);
    CHECK(!dev.firmwareLoaded());
    dev.noteFirmwareLoaded(0x81000000ull, 403600);
    CHECK(dev.firmwareLoaded());
    CHECK_EQ(dev.firmwareMc(), 0x81000000ull);
    CHECK_EQ(dev.firmwareBytes(), 403600u);
    dev.destroy();
    CHECK_EQ(be.powerDowns, 0u);   // never powered, so destroy does not touch the hardware
}

static void testCreateAndQuotas() {
    Dev d;
    phxn_vcn_ctx_out out{};
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &d.handle, &out) == Status::Ok);
    CHECK_EQ(d.handle, 1u);
    CHECK_EQ(out.handle, 1u);
    CHECK_EQ(out.vmid, 8u);
    CHECK_EQ(out.ring_dwords, 1024u);
    CHECK_EQ(out.wb_dwords, 1024u);
    CHECK_EQ(out.ring_va, 0ull);          // unprivileged: the kernel ring is never exposed
    CHECK_EQ(out.wb_va, 0ull);
    CHECK_EQ(out.doorbell_offset, 0u);
    CHECK_EQ(out.power_state, 1u);
    CHECK_EQ(d.be.powerUps, 1u);
    CHECK_EQ(d.dev.powerRef(), 1u);

    phxn_vcn_ctx_out out2{};
    uint32_t h2 = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(9), false, false, &h2, &out2) == Status::Ok);
    CHECK(h2 != d.handle);
    CHECK_EQ(d.dev.powerRef(), 2u);
    CHECK_EQ(d.be.powerUps, 1u);   // the block is already up: no second DPG boot

    CHECK(d.dev.release(1, d.handle) == Status::Ok);
    CHECK_EQ(d.dev.powerRef(), 1u);
    CHECK_EQ(d.be.powerDowns, 0u);
    CHECK(d.dev.release(1, h2) == Status::Ok);
    CHECK_EQ(d.dev.powerRef(), 0u);
    CHECK_EQ(d.be.powerDowns, 1u);
    CHECK_EQ(d.dev.powered(), false);

    // Unknown / double release.
    CHECK(d.dev.release(1, d.handle) == Status::NotFound);
    CHECK(d.dev.release(99, d.handle) == Status::NotFound);

    // Per-connection cap: 8 live contexts, the 9th is refused before any power change.
    uint32_t hs[PHXN_VCN_MAX_CTX + 1] = {};
    for (uint32_t i = 0; i < PHXN_VCN_MAX_CTX; i++) {
        phxn_vcn_ctx_out o{};
        CHECK(d.dev.create(7, mkSmall(), mkInfo(8 + (i & 7)), false, false, &hs[i], &o) == Status::Ok);
    }
    phxn_vcn_ctx_out o{};
    CHECK(d.dev.create(7, mkSmall(), mkInfo(8), false, false, nullptr, &o) == Status::NoResources);
    // A different connection can still create, up to the device-wide table.
    uint32_t other = 0;
    CHECK(d.dev.create(8, mkSmall(), mkInfo(15), false, false, &other, &o) == Status::Ok);

    // Status shape / vmid / page-table validation.
    CHECK(d.dev.create(9, mkCtx(), mkInfo(7), false, false, nullptr, &o) == Status::BadArgument);
    vcn::CtxInfo bad = mkInfo(8);
    bad.pageTableBase += 0x800;
    CHECK(d.dev.create(9, mkCtx(), bad, false, false, nullptr, &o) == Status::BadArgument);

    // Unprivileged MC is refused; root without phxdebug too.
    CHECK(d.dev.create(9, mkCtx(PHXN_VCN_F_MC), mkInfo(8), true, false, nullptr, &o) == Status::Unsupported);
    CHECK(d.dev.create(9, mkCtx(PHXN_VCN_F_MC), mkInfo(8), false, false, nullptr, &o) == Status::Unsupported);
    // Root + phxdebug: the MC diagnostic addresses are answered, and the kernel ring is still the kernel's.
    uint32_t mcHandle = 0;
    phxn_vcn_ctx_out mc{};
    CHECK(d.dev.create(9, mkCtx(PHXN_VCN_F_MC), mkInfo(8), true, true, &mcHandle, &mc) == Status::Ok);
    CHECK_EQ(mc.ring_va, d.be.ringMc);
    CHECK_EQ(mc.wb_va, d.be.fenceVa);
    // A privileged caller that asks for GPUVM (not MC) still gets the zeroed diagnostics.
    uint32_t pv = 0;
    phxn_vcn_ctx_out pvo{};
    CHECK(d.dev.create(9, mkCtx(PHXN_VCN_F_GPUVM), mkInfo(8), true, true, &pv, &pvo) == Status::Ok);
    CHECK_EQ(pvo.ring_va, 0ull);
    CHECK_EQ(pvo.wb_va, 0ull);
    CHECK(d.dev.release(9, mcHandle) == Status::Ok);
    CHECK(d.dev.release(9, pv) == Status::Ok);

    // Oversized arena is refused before a power-up.
    phxn_vcn_ctx_in big = mkCtx();
    big.coded_width = 8192;
    big.coded_height = 8192;
    big.bit_depth = 10;
    big.dpb_slots = PHXN_VCN_MAX_DPB;
    const uint32_t ups = d.be.powerUps;
    CHECK(d.dev.create(9, big, mkInfo(8), false, false, nullptr, &o) == Status::NoResources);
    CHECK_EQ(d.be.powerUps, ups);

    d.dev.clientClose(7);
    d.dev.clientClose(8);
    CHECK_EQ(d.dev.ctxActive(), 0u);
    CHECK_EQ(d.dev.powerRef(), 0u);
}

static void testSubmitWait() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h, &out) == Status::Ok);

    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h, 16, 0x20000, 1000), true, true, &so) == Status::Ok);
    CHECK_EQ(so.fence_seq, 1u);
    CHECK_EQ(d.be.kicks, 1u);
    CHECK_EQ(d.dev.decodes(), 1u);

    // Wait succeeds only once the engine's fence reaches the sequence.
    d.be.fence = 1;
    phxn_vcn_wait_in wi{};
    wi.handle = h;
    wi.fence_seq = so.fence_seq;
    wi.timeout_ms = 1;
    phxn_vcn_wait_out wo{};
    CHECK(d.dev.wait(1, wi, true, &wo) == Status::Ok);
    CHECK_EQ(wo.state, 0u);
    CHECK_EQ(wo.retired_seq, 1ull);

    // A foreign / fabricated sequence is refused.
    wi.fence_seq = 999;
    CHECK(d.dev.wait(1, wi, true, &wo) == Status::BadArgument);

    // Not covered by an EXEC map: BadArgument and the error counter moves, but nothing is staged or kicked.
    const uint32_t kicksBefore = d.be.kicks;
    CHECK(d.dev.submit(1, mkSubmit(h), false, true, &so) == Status::BadArgument);
    CHECK_EQ(d.be.kicks, kicksBefore);
    CHECK(d.dev.errors() >= 1u);

    // Wrong connection cannot name the handle.
    CHECK(d.dev.submit(2, mkSubmit(h), true, true, &so) == Status::NotFound);
    // Malformed shape is refused before the context is consulted.
    CHECK(d.dev.submit(1, mkSubmit(h, 0), true, true, &so) == Status::BadArgument);
    CHECK(d.dev.submit(1, mkSubmit(h, 16, 0x20002), true, true, &so) == Status::BadArgument);

    // Per-context stats carry the context's own counters; the refused submissions only moved the device-wide ones.
    phxn_vcn_stats_out st{};
    d.dev.stats(1, h, &st);
    CHECK_EQ(st.decodes, 1ull);
    CHECK_EQ(st.errors, 0ull);
    CHECK_EQ(st.ctx_active, 1u);
    CHECK_EQ(st.power_ref, 1u);
    d.dev.stats(1, 0, &st);
    CHECK_EQ(st.decodes, 1ull);
    CHECK_EQ(st.errors, 3ull);

    // Asleep / suspended admission.
    CHECK(d.dev.submit(1, mkSubmit(h), true, false, &so) == Status::NotReady);
    CHECK(d.dev.wait(1, wi, false, &wo) == Status::NotReady);
}

static void testInflightAndRecovery() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h, &out) == Status::Ok);
    phxn_vcn_submit_out so{};
    for (uint32_t i = 0; i < PHXN_VCN_MAX_INFLIGHT; i++)
        CHECK(d.dev.submit(1, mkSubmit(h, 16, 0x20000 + i * 0x1000), true, true, &so) == Status::Ok);
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::Busy);

    // A wait that never retires faults the context stickily and runs exactly one bounded recovery.
    phxn_vcn_wait_in wi{};
    wi.handle = h;
    wi.fence_seq = 1;
    wi.timeout_ms = 1;
    phxn_vcn_wait_out wo{};
    CHECK(d.dev.wait(1, wi, true, &wo) == Status::Timeout);
    CHECK_EQ(wo.state, 2u);
    CHECK_EQ(d.dev.resets(), 1u);
    CHECK_EQ(d.be.powerDowns, 1u);
    CHECK_EQ(d.be.powerUps, 2u);   // create + the one recovery
    CHECK(!d.dev.faulted());
    // The faulted context refuses further work until it is released and re-created.
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::NotReady);
    CHECK(d.dev.release(1, h) == Status::Ok);
    uint32_t h2 = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h2, &out) == Status::Ok);

    // A second timeout after the recovery is bounded the same way (no unbounded retry loop).
    wi.handle = h2;
    CHECK(d.dev.submit(1, mkSubmit(h2), true, true, &so) == Status::Ok);
    wi.fence_seq = so.fence_seq;
    CHECK(d.dev.wait(1, wi, true, &wo) == Status::Timeout);
    CHECK_EQ(d.dev.resets(), 2u);
}

static void testKickFailureAndStickyFault() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h, &out) == Status::Ok);
    d.be.failKick = true;
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::NotReady);
    CHECK_EQ(d.dev.decodes(), 0ull);
    CHECK_EQ(d.dev.resets(), 1u);
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::NotReady);

    // The recovery re-boots the block, so a fresh context still works.
    d.be.failKick = false;
    CHECK(d.dev.release(1, h) == Status::Ok);
    uint32_t h2 = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h2, &out) == Status::Ok);

    // Now the recovery itself fails (power-up refuses): the device latches Faulted for the rest of its life.
    d.be.failKick = true;
    d.be.failUp = true;
    CHECK(d.dev.submit(1, mkSubmit(h2), true, true, &so) == Status::NotReady);
    CHECK_EQ(d.dev.resets(), 2u);
    CHECK(d.dev.faulted());
    CHECK(d.dev.submit(1, mkSubmit(h2), true, true, &so) == Status::NotReady);
    uint32_t h3 = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h3, &out) == Status::NotReady);
    CHECK_EQ(out.status, static_cast<uint32_t>(Status::NotReady));
}

static void testSuspendResume() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h, &out) == Status::Ok);
    CHECK(d.dev.powered());
    d.dev.suspendAll();
    CHECK(!d.dev.powered());
    CHECK_EQ(d.be.powerDowns, 1u);
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::NotReady);
    // Resume does not silently trust the old context; a new create re-boots the block.
    d.dev.resumeAll();
    CHECK(!d.dev.powered());
    uint32_t h2 = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h2, &out) == Status::Ok);
    CHECK(d.dev.powered());
    CHECK_EQ(d.be.powerUps, 2u);
    d.dev.clientClose(1);
    CHECK_EQ(d.dev.ctxActive(), 0u);
    CHECK_EQ(d.be.powerDowns, 2u);
}

int main() {
    testGateAndFirmware();
    testCreateAndQuotas();
    testSubmitWait();
    testInflightAndRecovery();
    testKickFailureAndStickyFault();
    testSuspendResume();
    printf("test_vcn_device: OK\n");
    return 0;
}
