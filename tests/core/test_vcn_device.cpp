// SPDX-License-Identifier: MIT
// test_vcn_device.cpp — the VCN state machine over a fake backend: gate, firmware latch, quotas, the power
// reference count, submit/wait, inflight, recovery, suspend/resume and idempotent cleanup.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "os_sim_harness.h"

#include "PhxVcnQueue.h"
#include "phx_mm.h"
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

// Every unified decode packet occupies 24 (VM-flush prefix) + 40 (one INDIRECT_BUFFER body, FENCE/TRAP/END and
// alignment padding) dwords, so a successful kick retires exactly 64 dwords of ring.
constexpr uint32_t kPacketDwords = 64;

struct FakeBackend final : public vcn::Backend {
    uint32_t ring[1024] = {};
    std::atomic<uint32_t> fence{0};
    uint64_t ringMc = 0x8000000000ull;
    uint64_t fenceVa = 0x900000ull;
    bool failUp = false, failDown = false, failKick = false, busyKick = false, failProgram = false;
    bool autoConsume = true;   // a successful kick retires its packet, so rptr catches up with wptr
    uint32_t rptr = 0;
    std::atomic<uint32_t> kicks{0};
    uint32_t powerUps = 0, powerDowns = 0, programs = 0;
    uint32_t diagCalls = 0, lastDiagSeq = 0;
    uint32_t lastVmid = 0;
    uint64_t lastPt = 0;
    uint64_t bootWptr = 0;   // VcnHw's post-boot ringtest leaves the engine at RPTR = WPTR = 64
    std::vector<std::pair<uint32_t, uint64_t>> progCalls;   // every programVmid, in order

    Status powerUp() override {
        powerUps++;
        if (failUp) return Status::Faulted;
        rptr = static_cast<uint32_t>(bootWptr);   // the Device restarts the ring where the boot ringtest ended
        return Status::Ok;
    }
    Status powerDown() override {
        powerDowns++;
        if (failDown) return Status::Faulted;
        rptr = 0;
        return Status::Ok;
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
        if (busyKick) return Status::Busy;
        kicks++;
        if (failKick) return Status::NotReady;
        if (autoConsume) rptr = (rptr + kPacketDwords) & 1023u;
        return Status::Ok;
    }
    Status ringRptr(uint32_t *out) override {
        *out = rptr;
        return Status::Ok;
    }
    Status programVmid(uint32_t vmid, uint64_t pageTableBase) override {
        programs++;
        lastVmid = vmid;
        lastPt = pageTableBase;
        progCalls.push_back({vmid, pageTableBase});
        return failProgram ? Status::Faulted : Status::Ok;
    }
    uint32_t fenceValue() override { return fence.load(std::memory_order_acquire); }
    uint64_t initialWptr() const override { return bootWptr; }
    // The Device must call this with the timed-out sequence BEFORE recover() destroys the evidence.
    void logTimeoutDiag(uint32_t seq) override {
        diagCalls++;
        lastDiagSeq = seq;
    }

    // ---- coherent all-MC arena --------------------------------------------------------------------------------
    bool arenaOn = false;                 // a backend that does not implement the mode leaves it false (Unsupported)
    bool arenaFail = false;
    uint64_t arenaMc = 0x8000000000ull;   // fbMcBase of the fake pool
    uint64_t arenaBytes = 0;
    uint32_t arenaIdSeq = 1;
    uint32_t arenaAllocs = 0, arenaFrees = 0, arenaCopies = 0;
    uint64_t coherentRoot = 0x300000ull;  // the fake kernel identity-table root (4 KiB aligned)
    std::vector<uint8_t> arena;

    uint64_t coherentPtRoot() const override { return arenaOn ? coherentRoot : 0; }

    Status arenaAlloc(uint64_t bytes, uint32_t *idOut, uint64_t *mcBaseOut, uint64_t *bytesOut) override {
        arenaAllocs++;
        if (!arenaOn) return Status::Unsupported;
        if (arenaFail) return Status::NoResources;
        arenaBytes = (bytes + 4095ull) & ~4095ull;
        arena.assign(static_cast<size_t>(arenaBytes), 0xCD);
        *idOut = arenaIdSeq++;
        *mcBaseOut = arenaMc;
        *bytesOut = arenaBytes;
        return Status::Ok;
    }
    Status arenaFree(uint32_t id) override { (void)id; arenaFrees++; return Status::Ok; }
    Status arenaCopy(uint32_t id, uint64_t off, void *buf, uint32_t bytes, bool toArena) override {
        (void)id;
        arenaCopies++;
        if (!arenaOn || off > arena.size() || bytes > arena.size() - off) return Status::BadArgument;
        if (toArena) std::memcpy(arena.data() + off, buf, bytes);
        else std::memcpy(buf, arena.data() + off, bytes);
        return Status::Ok;
    }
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
    CHECK_EQ(d.be.kicks.load(), 1u);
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
    const uint32_t kicksBefore = d.be.kicks.load();
    CHECK(d.dev.submit(1, mkSubmit(h), false, true, &so) == Status::BadArgument);
    CHECK_EQ(d.be.kicks.load(), kicksBefore);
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
    d.dev.setAutoRecover(1);   // this test covers the OPT-IN power-cycle recovery path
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
    CHECK_EQ(d.be.diagCalls, 1u);       // the timeout diagnosis ran once, before recovery
    CHECK_EQ(d.be.lastDiagSeq, 1u);
    CHECK_EQ(d.dev.lastStep(), 30u);   // wait timeout breadcrumb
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
    CHECK_EQ(d.be.diagCalls, 2u);
    CHECK_EQ(d.be.lastDiagSeq, wi.fence_seq);
    CHECK_EQ(d.dev.resets(), 2u);
}

static void testKickFailureAndStickyFault() {
    Dev d;
    d.dev.setAutoRecover(1);   // this test covers the OPT-IN power-cycle recovery path
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h, &out) == Status::Ok);
    d.be.failKick = true;
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::NotReady);
    CHECK_EQ(d.dev.decodes(), 0ull);
    CHECK_EQ(d.dev.lastStep(), 31u);   // kick-failure breadcrumb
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

// Stage 10F: the DEFAULT recovery policy (debug.phx_vcn_auto_recover = 0). A timeout or a failed kick faults the
// context, records the step and still runs the diagnostic capture, but does NOT power-cycle the block: the old
// unconditional recover() re-booted DPG/SMU on every wedge, which is the 8D/9D dual-reset wake storm.
static void testNoAutoRecoverByDefault() {
    Dev d;
    CHECK(!d.dev.autoRecover());   // default 0
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h, &out) == Status::Ok);
    const uint32_t ups = d.be.powerUps;
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::Ok);
    phxn_vcn_wait_in wi{};
    wi.handle = h;
    wi.fence_seq = so.fence_seq;
    wi.timeout_ms = 1;
    phxn_vcn_wait_out wo{};
    CHECK(d.dev.wait(1, wi, true, &wo) == Status::Timeout);
    CHECK_EQ(wo.state, 2u);
    CHECK_EQ(d.be.diagCalls, 1u);             // the wedged-state capture still runs
    CHECK_EQ(d.be.lastDiagSeq, so.fence_seq);
    CHECK_EQ(d.dev.lastStep(), 30u);          // ... and the breadcrumb says where
    CHECK_EQ(d.dev.resets(), 0u);             // but nothing was power-cycled
    CHECK_EQ(d.be.powerDowns, 0u);
    CHECK_EQ(d.be.powerUps, ups);
    CHECK(!d.dev.faulted());                  // the device-level latch is untouched
    CHECK(d.dev.powered());
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::NotReady);   // the context is faulted

    // Same policy on the kick-failure path.
    uint32_t h2 = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h2, &out) == Status::Ok);
    d.be.failKick = true;
    CHECK(d.dev.submit(1, mkSubmit(h2), true, true, &so) == Status::NotReady);
    d.be.failKick = false;
    CHECK_EQ(d.be.diagCalls, 2u);
    CHECK_EQ(d.dev.lastStep(), 31u);
    CHECK_EQ(d.dev.resets(), 0u);
    CHECK_EQ(d.be.powerDowns, 0u);
    CHECK(!d.dev.autoRecover());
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

static void waitOk(vcn::Device &dev, uint32_t conn, uint32_t h, uint32_t seq, uint64_t *retired) {
    phxn_vcn_wait_in wi{};
    wi.handle = h;
    wi.fence_seq = seq;
    wi.timeout_ms = 10;
    phxn_vcn_wait_out wo{};
    CHECK(dev.wait(conn, wi, true, &wo) == Status::Ok);
    CHECK_EQ(wo.state, 0u);
    if (retired) *retired = wo.retired_seq;
}

// The sequence is device-wide, not per context: a second context created while the first is live continues the same
// counter, and its inflight accounting only counts its own submissions.
static void testMultiContextSequence() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t a = 0, b = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &a, &out) == Status::Ok);

    phxn_vcn_submit_out so{};
    for (uint32_t i = 1; i <= PHXN_VCN_MAX_INFLIGHT; i++) {
        CHECK(d.dev.submit(1, mkSubmit(a), true, true, &so) == Status::Ok);
        CHECK_EQ(so.fence_seq, i);
    }
    d.be.fence.store(PHXN_VCN_MAX_INFLIGHT);
    uint64_t retired = 0;
    waitOk(d.dev, 1, a, PHXN_VCN_MAX_INFLIGHT, &retired);
    CHECK_EQ(retired, uint64_t(PHXN_VCN_MAX_INFLIGHT));
    for (uint32_t seq = 9; seq <= 10; seq++) {
        CHECK(d.dev.submit(1, mkSubmit(a), true, true, &so) == Status::Ok);
        CHECK_EQ(so.fence_seq, seq);
        CHECK_EQ(so.retired_seq, uint64_t(PHXN_VCN_MAX_INFLIGHT));
    }

    // B is created while A is live and its first submission continues the device-wide count at 11.
    CHECK(d.dev.create(2, mkCtx(), mkInfo(9), false, false, &b, &out) == Status::Ok);
    CHECK(d.dev.submit(2, mkSubmit(b), true, true, &so) == Status::Ok);
    CHECK_EQ(so.fence_seq, 11u);
    CHECK_EQ(so.retired_seq, 0u);   // B has retired nothing: A's sequences are not B's

    phxn_vcn_stats_out st{};
    d.dev.stats(2, b, &st);
    CHECK_EQ(st.decodes, 1ull);
    CHECK_EQ(st.retired_seq, 0ull);

    // With the fence still at 10, B's one submission stays in flight and a zero-timeout poll reports exactly that.
    phxn_vcn_wait_in wi{};
    wi.handle = b;
    wi.fence_seq = 11;
    wi.timeout_ms = 0;
    phxn_vcn_wait_out wo{};
    CHECK(d.dev.wait(2, wi, true, &wo) == Status::Ok);
    CHECK_EQ(wo.state, 1u);
    CHECK_EQ(wo.retired_seq, 0ull);

    // B is one of eight in flight: seven more fit, the ninth is Busy (inflight is per context).
    for (uint32_t seq = 12; seq <= 18; seq++) {
        CHECK(d.dev.submit(2, mkSubmit(b), true, true, &so) == Status::Ok);
        CHECK_EQ(so.fence_seq, seq);
    }
    CHECK(d.dev.submit(2, mkSubmit(b), true, true, &so) == Status::Busy);
    CHECK_EQ(d.dev.errors(), 0ull);

    // Fence 11 retires B's first sequence, and only that one, with the exact value.
    d.be.fence.store(11);
    waitOk(d.dev, 2, b, 11, &retired);
    CHECK_EQ(retired, 11ull);

    // Fence 18 retires the rest of B; A's two outstanding sequences (9, 10) are unaffected.
    d.be.fence.store(18);
    waitOk(d.dev, 2, b, 18, &retired);
    CHECK_EQ(retired, 18ull);
    d.dev.stats(2, b, &st);
    CHECK_EQ(st.retired_seq, 18ull);
    CHECK_EQ(st.decodes, 8ull);

    waitOk(d.dev, 1, a, 10, &retired);
    CHECK_EQ(retired, 10ull);
    d.dev.stats(1, a, &st);
    CHECK_EQ(st.retired_seq, 10ull);
    CHECK_EQ(st.decodes, 10ull);

    // A cannot wait on a sequence issued to B.
    wi.handle = a;
    wi.fence_seq = 11;
    wi.timeout_ms = 0;
    CHECK(d.dev.wait(1, wi, true, &wo) == Status::BadArgument);
}

// A ring that is genuinely out of space is a retryable Busy: no packet bytes, no error, no fault, no recovery.
static void testRingFullBusy() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t a = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &a, &out) == Status::Ok);
    phxn_vcn_submit_out so{};
    d.be.autoConsume = false;   // the engine stops consuming: 12 packets fill the ring to wptr 768

    for (uint32_t seq = 1; seq <= 12; seq++) {
        CHECK(d.dev.submit(1, mkSubmit(a), true, true, &so) == Status::Ok);
        CHECK_EQ(so.fence_seq, seq);
        if (seq == 8) {
            d.be.fence.store(8);   // retire the first batch so the inflight cap is not what refuses
            uint64_t retired = 0;
            waitOk(d.dev, 1, a, 8, &retired);
            CHECK_EQ(retired, 8ull);
        }
    }

    const uint64_t errors = d.dev.errors();
    const uint32_t kicks = d.be.kicks.load();
    const uint32_t rptr = d.be.rptr;   // 0: the engine consumed nothing
    uint32_t ringCopy[1024];
    memcpy(ringCopy, d.be.ring, sizeof(ringCopy));
    d.be.fence.store(12);
    // Inflight is 4, so only the ring-space check can refuse: clean Busy, and the ring is not written at all.
    CHECK(d.dev.submit(1, mkSubmit(a), true, true, &so) == Status::Busy);
    CHECK_EQ(so.status, static_cast<uint32_t>(Status::Busy));
    CHECK(memcmp(d.be.ring, ringCopy, sizeof(ringCopy)) == 0);
    CHECK_EQ(d.be.kicks.load(), kicks);
    CHECK_EQ(d.be.rptr, rptr);
    CHECK_EQ(d.dev.errors(), errors);
    CHECK_EQ(d.dev.resets(), 0u);
    CHECK(!d.dev.faulted());
    phxn_vcn_stats_out st{};
    d.dev.stats(1, a, &st);
    CHECK_EQ(st.errors, 0ull);

    // The engine catches up, free space returns, and the same context continues at sequence 13.
    d.be.rptr = (d.be.rptr + 768u) & 1023u;
    d.be.autoConsume = true;
    CHECK(d.dev.submit(1, mkSubmit(a), true, true, &so) == Status::Ok);
    CHECK_EQ(so.fence_seq, 13u);
    CHECK_EQ(d.dev.errors(), errors);

    // A kick that loses the race with the consumer is equally non-fatal: no error, no recovery, no sequence burned.
    d.be.busyKick = true;
    const uint32_t resets = d.dev.resets();
    const uint32_t downs = d.be.powerDowns;
    CHECK(d.dev.submit(1, mkSubmit(a), true, true, &so) == Status::Busy);
    CHECK_EQ(d.dev.errors(), errors);
    CHECK_EQ(d.dev.resets(), resets);
    CHECK_EQ(d.be.powerDowns, downs);
    CHECK(!d.dev.faulted());
    d.be.busyKick = false;
    CHECK(d.dev.submit(1, mkSubmit(a), true, true, &so) == Status::Ok);
    CHECK_EQ(so.fence_seq, 14u);

    d.be.fence.store(14);
    uint64_t retired = 0;
    waitOk(d.dev, 1, a, 14, &retired);
    CHECK_EQ(retired, 14ull);
}

// Two contexts submitting from two threads: every sequence handed out is unique and the device-wide count is dense,
// while each context retires exactly its own newest sequence.
static void testConcurrentContexts() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t a = 0, b = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &a, &out) == Status::Ok);
    CHECK(d.dev.create(2, mkCtx(), mkInfo(9), false, false, &b, &out) == Status::Ok);

    constexpr uint32_t kPerThread = 64;
    std::atomic<uint32_t> accepted{0};
    std::atomic<uint32_t> failures{0};
    std::vector<uint32_t> seqA, seqB;

    auto worker = [&](uint32_t conn, uint32_t h, std::vector<uint32_t> *sink) {
        uint32_t last = 0;
        for (uint32_t i = 0; i < kPerThread; i++) {
            phxn_vcn_submit_out so{};
            Status s = d.dev.submit(conn, mkSubmit(h), true, true, &so);
            while (s == Status::Busy) {
                if (last) {
                    phxn_vcn_wait_in wi{};
                    wi.handle = h;
                    wi.fence_seq = last;
                    wi.timeout_ms = 1000;
                    phxn_vcn_wait_out wo{};
                    if (d.dev.wait(conn, wi, true, &wo) != Status::Ok) break;
                }
                s = d.dev.submit(conn, mkSubmit(h), true, true, &so);
            }
            if (s != Status::Ok) {
                failures.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            last = so.fence_seq;
            sink->push_back(last);
            accepted.fetch_add(1, std::memory_order_release);
        }
    };

    std::thread ta([&] { worker(1, a, &seqA); });
    std::thread tb([&] { worker(2, b, &seqB); });
    // The engine retires everything it is kicked, so the fence is always the newest device-wide sequence.
    while (accepted.load(std::memory_order_acquire) < 2 * kPerThread) {
        d.be.fence.store(d.be.kicks.load());
        std::this_thread::yield();
    }
    ta.join();
    tb.join();
    d.be.fence.store(d.be.kicks.load());

    CHECK_EQ(failures.load(), 0u);
    const uint32_t newestA = *std::max_element(seqA.begin(), seqA.end());
    const uint32_t newestB = *std::max_element(seqB.begin(), seqB.end());
    seqA.insert(seqA.end(), seqB.begin(), seqB.end());
    std::sort(seqA.begin(), seqA.end());
    CHECK_EQ(seqA.size(), size_t(2 * kPerThread));
    for (uint32_t i = 0; i < seqA.size(); i++) CHECK_EQ(seqA[i], i + 1u);

    phxn_vcn_stats_out st{};
    d.dev.stats(1, a, &st);
    CHECK_EQ(st.retired_seq, uint64_t(newestA));
    d.dev.stats(2, b, &st);
    CHECK_EQ(st.retired_seq, uint64_t(newestB));
    CHECK_EQ(d.dev.resets(), 0u);
    CHECK_EQ(d.dev.errors(), 0ull);
}

// A VCN-only client has no GCVM VmidLender identity (sp->hw == 0), so the shell passes vmid 0 and the Device
// must assign a dedicated MMHUB VMID 8..15 itself and program it before the first submission.
static void testDeviceAssignedVmid() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    vcn::CtxInfo info{};
    info.vmid = 0;                    // "let the Device choose" — the VCN-only-client path
    info.pageTableBase = 0x100000ull;
    info.pid = 4242;
    CHECK(d.dev.create(1, mkCtx(), info, false, false, &h, &out) == Status::Ok);
    CHECK_EQ(out.vmid, 8u);           // device slot 0 -> MMHUB VMID 8
    CHECK_EQ(d.be.programs, 1u);      // programmed at create, without any sp->hw to copy
    CHECK_EQ(d.be.lastVmid, 8u);
    CHECK_EQ(d.be.lastPt, 0x100000ull);

    // The first submit finds the cached base current: no redundant out-of-band program.
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::Ok);
    CHECK_EQ(d.be.programs, 1u);
}

// Two contexts whose device slots map to the same MMHUB VMID (slot & 7) have different page tables. Every create
// and submit that switches the VMID must reprogram programMmhubVmid with the calling context's own base.
static void testSharedMmhubVmidReprograms() {
    Dev d;
    phxn_vcn_ctx_out out{};
    uint32_t hs[9] = {};
    for (uint32_t i = 0; i < 8; i++) {
        vcn::CtxInfo info{};
        info.vmid = 0;
        info.pageTableBase = 0x100000ull + (uint64_t(i) << 20);   // distinct 4 KiB-aligned roots
        info.pid = 4242;
        CHECK(d.dev.create(1, mkSmall(), info, false, false, &hs[i], &out) == Status::Ok);
        CHECK_EQ(out.vmid, 8u + i);   // slots 0..7 -> VMIDs 8..15
    }
    // The ninth live context lands on device slot 8 -> MMHUB VMID 8, sharing with hs[0] (slot 0).
    vcn::CtxInfo shared{};
    shared.vmid = 0;
    shared.pageTableBase = 0x200000ull;
    shared.pid = 4242;
    CHECK(d.dev.create(2, mkSmall(), shared, false, false, &hs[8], &out) == Status::Ok);
    CHECK_EQ(out.vmid, 8u);

    d.be.progCalls.clear();
    phxn_vcn_submit_out so{};
    // hs[0]'s base was displaced by the shared create's program; submitting it restores its own base.
    CHECK(d.dev.submit(1, mkSubmit(hs[0]), true, true, &so) == Status::Ok);
    CHECK_EQ(d.be.progCalls.size(), 1u);
    CHECK_EQ(d.be.progCalls[0].first, 8u);
    CHECK_EQ(d.be.progCalls[0].second, 0x100000ull);

    // The shared context flips VMID 8 back to its base on its own submission.
    CHECK(d.dev.submit(2, mkSubmit(hs[8]), true, true, &so) == Status::Ok);
    CHECK_EQ(d.be.progCalls.size(), 2u);
    CHECK_EQ(d.be.progCalls[1].first, 8u);
    CHECK_EQ(d.be.progCalls[1].second, 0x200000ull);

    // Repeating a submit for the same context is free: the cached base already matches.
    CHECK(d.dev.submit(2, mkSubmit(hs[8]), true, true, &so) == Status::Ok);
    CHECK_EQ(d.be.progCalls.size(), 2u);
}

// The DPG boot ringtest consumes 64 dwords, so the engine's RPTR and WPTR are both 64 when the block comes up. The
// Device must start the client ring there — writing packet 0 at dword 0 would overwrite the consumed boot frame and
// desynchronise every later RPTR check. Asserted after ensurePowered() AND after recover() re-boots the block.
static void testInitialWptrFromBootRingtest() {
    Dev d;
    d.dev.setAutoRecover(1);   // the kick-failure section exercises the opt-in recovery re-boot
    d.be.bootWptr = 64;   // VcnHw::powerUp()'s 64-dword VCN_ENC_CMD_END ringtest
    CHECK_EQ(d.be.initialWptr(), 64ull);
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, mkSmall(), mkInfo(8), false, false, &h, &out) == Status::Ok);
    CHECK_EQ(d.be.powerUps, 1u);
    CHECK_EQ(d.be.rptr, 64u);
    for (uint32_t i = 0; i < 64u; i++) CHECK_EQ(d.be.ring[i], 0u);

    // The first client packet lands at dword 64, never at 0.
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::Ok);
    CHECK_EQ(d.be.kicks.load(), 1u);
    for (uint32_t i = 0; i < 64u; i++) CHECK_EQ(d.be.ring[i], 0u);
    CHECK(d.be.ring[64] != 0u);
    CHECK_EQ(d.be.rptr, 128u);   // one 64-dword packet consumed from 64

    // A kick failure runs exactly one bounded recovery: the block is re-booted and the next packet must again start
    // at the backend's initialWptr() (64), not at whatever position the failed packet had reached.
    d.be.failKick = true;
    CHECK(d.dev.submit(1, mkSubmit(h), true, true, &so) == Status::NotReady);
    CHECK_EQ(d.be.powerDowns, 1u);
    CHECK_EQ(d.be.powerUps, 2u);
    CHECK_EQ(d.be.rptr, 64u);
    d.be.failKick = false;
    memset(d.be.ring, 0, sizeof(d.be.ring));

    CHECK(d.dev.release(1, h) == Status::Ok);
    uint32_t h2 = 0;
    CHECK(d.dev.create(1, mkSmall(), mkInfo(8), false, false, &h2, &out) == Status::Ok);
    CHECK(d.dev.submit(1, mkSubmit(h2), true, true, &so) == Status::Ok);
    for (uint32_t i = 0; i < 64u; i++) CHECK_EQ(d.be.ring[i], 0u);
    CHECK(d.be.ring[64] != 0u);
}

// The unified INDIRECT_BUFFER carries the IB's MC/physical address, never the client GPU VA: the shell resolves
// the VA before submit(), and the Device writes the resolved address verbatim while the packet's vmid stays the
// job's data translation.
static void testIndirectBufferCarriesClientVa() {
    Dev d;
    phxn_vcn_ctx_out co{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, mkCtx(), mkInfo(8), false, false, &h, &co) == Status::Ok);

    // Default GPUVM mode: the INDIRECT_BUFFER operand is the client VA, under the context's vmid, after the
    // VM-flush prefix -- the non-resetting Stage 5M control shape (the Stage 6E revert of 363d9d5).
    const uint64_t ibVa = 0x1000000000ull;
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h, 8, ibVa), true, true, &so) == Status::Ok);
    const uint32_t at = vcn::kVmFlushDwords;
    CHECK_EQ(d.be.ring[at + 0], phx_vcn::kUnifiedIndirectBuffer);
    CHECK_EQ(d.be.ring[at + 1], 8u);                                  // vmid
    CHECK_EQ(d.be.ring[at + 2], static_cast<uint32_t>(ibVa));
    CHECK_EQ(d.be.ring[at + 3], static_cast<uint32_t>(ibVa >> 32));
    CHECK_EQ(d.be.ring[at + 4], 8u);

    // `covered == false` (an unmapped VA) is refused before a packet is staged.
    const uint32_t kicks = d.be.kicks.load();
    uint32_t ringCopy[1024];
    memcpy(ringCopy, d.be.ring, sizeof(ringCopy));
    CHECK(d.dev.submit(1, mkSubmit(h, 8, 0x30000000ull), false, true, &so) == Status::BadArgument);
    CHECK_EQ(d.be.kicks.load(), kicks);
    CHECK(memcmp(d.be.ring, ringCopy, sizeof(ringCopy)) == 0);
}

static void testCoherentMcArena() {
    Dev d;
    d.be.arenaOn = true;
    d.be.bootWptr = 0;
    phxn_vcn_ctx_out co{};
    uint32_t h = 0;
    vcn::CtxInfo none{};   // coherent mode names no page table; the Device supplies the kernel identity one
    phxn_vcn_ctx_in in = mkCtx(PHXN_VCN_F_COHERENT_MC);
    in.coded_width = 1920; in.coded_height = 1080; in.dpb_slots = 16;
    CHECK(d.dev.create(1, in, none, false, false, &h, &co) == Status::Ok);
    CHECK_EQ(h, 1u);
    // The ABI keeps out.vmid == 0 for a coherent context (PHXN_VCN_CTX_F_MC_ARENA); the programmed MMHUB VMID
    // 8..15 is kernel-internal and libphxvcnvt AB9B7365 never reads the field.
    CHECK_EQ(co.vmid, 0u);
    CHECK(co.arena_va != 0);
    CHECK_EQ(co.arena_va, d.be.arenaMc);
    CHECK(co.arena_bytes != 0 && co.arena_bytes <= PHXN_VCN_MAX_MC_ARENA);
    CHECK_EQ(co.arena_bytes, d.be.arenaBytes);
    CHECK_EQ(co.reserved, uint32_t(PHXN_VCN_CTX_F_MC_ARENA));
    // Stage 8B: the coherent context runs under a programmed VMID 8..15 pointed at the kernel identity table
    // (slot 0 -> VMID 8), *not* at the never-programmed vmid 0.
    CHECK_EQ(d.be.programs, 1u);
    CHECK_EQ(d.be.lastVmid, 8u);
    CHECK_EQ(d.be.lastPt, d.be.coherentRoot);
    CHECK_EQ(d.be.arenaAllocs, 1u);
    CHECK_EQ(d.be.powerUps, 1u);

    // Submit inside the arena: INDIRECT_BUFFER(vmid 8, MC address), NO VM-flush prefix, no register traffic.
    const uint64_t ibMc = co.arena_va + 0x4000ull;
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h, 8, ibMc), false, true, &so) == Status::Ok);   // covered is ignored in MC mode
    CHECK_EQ(d.be.ring[0], phx_vcn::kUnifiedIndirectBuffer);
    CHECK_EQ(d.be.ring[1], 8u);                       // the programmed VMID, never vmid 0
    CHECK_EQ(d.be.ring[2], static_cast<uint32_t>(ibMc));
    CHECK_EQ(d.be.ring[3], static_cast<uint32_t>(ibMc >> 32));
    CHECK_EQ(d.be.ring[4], 8u);
    CHECK_EQ(d.be.ring[5], phx_vcn::kUnifiedFence);
    for (uint32_t i = 0; i < 11u; i++)   // one IB + fence/trap/end: no register traffic at all
        CHECK(d.be.ring[i] != phx_vcn::kUnifiedRegWrite && d.be.ring[i] != phx_vcn::kUnifiedRegWait);
    CHECK_EQ(d.be.kicks.load(), 1u);
    CHECK_EQ(so.fence_seq, 1u);
    // The VMID is already current, so the submit does not redundantly re-program it.
    CHECK_EQ(d.be.programs, 1u);

    // Out-of-arena IB: refused with no packet and no kick.
    const uint32_t kicks = d.be.kicks.load();
    uint32_t ringCopy[1024];
    memcpy(ringCopy, d.be.ring, sizeof(ringCopy));
    CHECK(d.dev.submit(1, mkSubmit(h, 8, co.arena_va - 4ull), false, true, &so) == Status::BadArgument);
    CHECK(d.dev.submit(1, mkSubmit(h, 8, co.arena_va + co.arena_bytes - 4ull), false, true, &so) ==
          Status::BadArgument);   // 8 dwords = 32 B, overruns the last 4 bytes
    CHECK_EQ(d.be.kicks.load(), kicks);
    CHECK(memcmp(d.be.ring, ringCopy, sizeof(ringCopy)) == 0);

    // Bounded arena I/O: write then read the same bytes; bad ranges and wrong contexts refuse.
    uint32_t word = 0x1234ABCDu, back = 0;
    CHECK(d.dev.arenaIo(1, h, 0x100, &word, sizeof(word), true, nullptr) == Status::Ok);
    CHECK(d.dev.arenaIo(1, h, 0x100, &back, sizeof(back), false, nullptr) == Status::Ok);
    CHECK_EQ(back, word);
    uint32_t done = 99;
    CHECK(d.dev.arenaIo(1, h, 0x100, &word, sizeof(word), true, &done) == Status::Ok);
    CHECK_EQ(done, uint32_t(sizeof(word)));
    CHECK(d.dev.arenaIo(1, h, co.arena_bytes - 2u, &word, sizeof(word), true, nullptr) == Status::BadArgument);
    CHECK(d.dev.arenaIo(1, h, 0x102, &word, sizeof(word), true, nullptr) == Status::BadArgument);   // unaligned
    CHECK(d.dev.arenaIo(2, h, 0, &word, sizeof(word), true, nullptr) == Status::Unsupported);       // wrong conn
    CHECK(d.dev.arenaIo(1, 0, 0, &word, sizeof(word), true, nullptr) == Status::Unsupported);       // no handle

    // Release returns the arena exactly once.
    CHECK(d.dev.release(1, h) == Status::Ok);
    CHECK_EQ(d.be.arenaFrees, 1u);
    CHECK_EQ(d.be.powerDowns, 1u);
}

static void testCoherentMcBoundaries() {
    // A coherent create must name no page table, must fail closed when the backend has no arena, and the per-context
    // and per-connection caps must refuse before the backend is asked to allocate.
    Sim sim;
    FakeBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x81000000ull, 403600);
    phxn_vcn_ctx_out out{};
    vcn::CtxInfo info{};
    info.pageTableBase = 0x100000ull;   // coherent mode must not carry one
    phxn_vcn_ctx_in in = mkCtx(PHXN_VCN_F_COHERENT_MC);
    CHECK(dev.create(1, in, info, false, false, nullptr, &out) == Status::BadArgument);
    info.pageTableBase = 0;
    info.vmid = 8;
    CHECK(dev.create(1, in, info, false, false, nullptr, &out) == Status::BadArgument);
    info.vmid = 0;

    // No arena support in the backend: fail closed, nothing powered, no context active.
    CHECK(dev.create(1, in, info, false, false, nullptr, &out) == Status::NoResources);
    CHECK_EQ(be.arenaAllocs, 1u);
    CHECK_EQ(dev.ctxActive(), 0u);
    CHECK_EQ(be.powerUps, 0u);

    // Supported: per-context cap is 128 MiB. 4K NV12 with 16 DPBs (~202 MiB) is over it and refused before the
    // arena call; a 4K stream with 10 DPBs (~131 MiB) is also over it.
    be.arenaOn = true;
    phxn_vcn_ctx_in big = mkCtx(PHXN_VCN_F_COHERENT_MC);
    big.coded_width = 3840; big.coded_height = 2160; big.dpb_slots = 16;
    CHECK(dev.create(1, big, info, false, false, nullptr, &out) == Status::NoResources);
    CHECK_EQ(be.arenaAllocs, 1u);
    big.dpb_slots = 10;
    CHECK(dev.create(4, big, info, false, false, nullptr, &out) == Status::NoResources);
    CHECK_EQ(be.arenaAllocs, 1u);

    // Per-connection quota is one full arena (128 MiB): three 1080p 16-DPB contexts (~52 MiB each) exceed it, so
    // the third is refused before the backend is asked.
    phxn_vcn_ctx_in hd = mkCtx(PHXN_VCN_F_COHERENT_MC);
    hd.coded_width = 1920; hd.coded_height = 1080; hd.dpb_slots = 16;
    uint32_t a = 0, b = 0;
    CHECK(dev.create(1, hd, info, false, false, &a, &out) == Status::Ok);
    CHECK(dev.create(1, hd, info, false, false, &b, &out) == Status::Ok);
    CHECK(dev.create(1, hd, info, false, false, nullptr, &out) == Status::NoResources);
    CHECK_EQ(be.arenaAllocs, 3u);
    CHECK_EQ(dev.ctxActive(), 2u);
    CHECK(dev.release(1, a) == Status::Ok);
    CHECK(dev.release(1, b) == Status::Ok);
    CHECK_EQ(be.arenaFrees, 2u);

    // Stage 6F regression: a high-reference 1080p stream (32 DPBs, ~99 MiB of frames) used to exceed the old
    // 64 MiB cap. It now fits, and it fills the connection's 128 MiB quota so a second context is refused.
    phxn_vcn_ctx_in hd32 = hd;
    hd32.dpb_slots = 32;
    uint32_t c = 0;
    CHECK(dev.create(2, hd32, info, false, false, &c, &out) == Status::Ok);
    CHECK_EQ(be.arenaAllocs, 4u);
    CHECK(out.arena_bytes > (96ull << 20) && out.arena_bytes <= PHXN_VCN_MAX_MC_ARENA);
    CHECK(dev.create(2, hd, info, false, false, nullptr, &out) == Status::NoResources);
    CHECK_EQ(be.arenaAllocs, 4u);
    CHECK(dev.release(2, c) == Status::Ok);
    CHECK_EQ(be.arenaFrees, 3u);

    // A 4K NV12 stream with 9 DPBs (~119 MiB of frames) also fits 128 MiB (the old cap refused every 4K arena);
    // 10 DPBs (~131 MiB) is the first size over the bound.
    phxn_vcn_ctx_in uhd = mkCtx(PHXN_VCN_F_COHERENT_MC);
    uhd.coded_width = 3840; uhd.coded_height = 2160; uhd.dpb_slots = 9;
    uint32_t d = 0;
    CHECK(dev.create(3, uhd, info, false, false, &d, &out) == Status::Ok);
    CHECK_EQ(be.arenaAllocs, 5u);
    CHECK(out.arena_bytes > (118ull << 20) && out.arena_bytes <= PHXN_VCN_MAX_MC_ARENA);
    CHECK(dev.create(3, hd, info, false, false, nullptr, &out) == Status::NoResources);
    CHECK_EQ(be.arenaAllocs, 5u);
    CHECK(dev.release(3, d) == Status::Ok);
    CHECK_EQ(be.arenaFrees, 4u);
    CHECK_EQ(dev.ctxActive(), 0u);
    dev.destroy();
}

// Stage 8B: a coherent context runs under a programmed VMID 8..15 pointed at the kernel identity root, exactly like
// a GPUVM context points at its Space root. When a GPUVM context shares that VMID, the next coherent submit must
// re-program it back to the identity root; after a power cycle reprogramLive programs every live coherent VMID.
static void testCoherentVmidSharesAndReprograms() {
    Dev d;
    d.be.arenaOn = true;
    phxn_vcn_ctx_in ci = mkSmall();
    ci.flags = PHXN_VCN_F_COHERENT_MC;
    vcn::CtxInfo none{};   // coherent: no client page table
    phxn_vcn_ctx_out out{};
    uint32_t hs[8] = {};
    d.be.progCalls.clear();
    for (uint32_t i = 0; i < 8; i++)
        CHECK(d.dev.create(1, ci, none, false, false, &hs[i], &out) == Status::Ok);
    CHECK_EQ(d.be.programs, 8u);
    for (uint32_t i = 0; i < 8; i++) {
        CHECK_EQ(d.be.progCalls[i].first, 8u + i);            // slots 0..7 -> VMIDs 8..15
        CHECK_EQ(d.be.progCalls[i].second, d.be.coherentRoot);
    }

    // A GPUVM context on device slot 8 shares VMID 8 and re-programs it with its own Space root.
    d.be.progCalls.clear();
    vcn::CtxInfo gi{};
    gi.vmid = 0;
    gi.pageTableBase = 0x200000ull;
    uint32_t gh = 0;
    CHECK(d.dev.create(2, mkCtx(), gi, false, false, &gh, &out) == Status::Ok);
    CHECK_EQ(out.vmid, 8u);
    CHECK_EQ(d.be.progCalls.size(), 1u);
    CHECK_EQ(d.be.progCalls[0].first, 8u);
    CHECK_EQ(d.be.progCalls[0].second, 0x200000ull);

    // Submitting the coherent context restores VMID 8 to the identity root, and the IB names VMID 8.
    d.be.progCalls.clear();
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(hs[0], 8, d.be.arenaMc + 0x1000ull), false, true, &so) == Status::Ok);
    CHECK_EQ(d.be.progCalls.size(), 1u);
    CHECK_EQ(d.be.progCalls[0].first, 8u);
    CHECK_EQ(d.be.progCalls[0].second, d.be.coherentRoot);
    CHECK_EQ(d.be.ring[1], 8u);

    // A kick failure runs recover() -> powerUp() -> reprogramLive(), which now includes coherent contexts and points
    // every VMID at the identity root (slot 0 wins the shared VMID 8). Recovery is opt-in, so enable it here.
    d.be.progCalls.clear();
    d.dev.setAutoRecover(1);
    d.be.failKick = true;
    CHECK(d.dev.submit(2, mkSubmit(gh), true, true, &so) == Status::NotReady);
    d.be.failKick = false;
    // The GPUVM submit first re-programs VMID 8 to its own root (it was stale), then the failed kick runs recover()
    // -> powerUp() -> reprogramLive(), which points every live VMID at the identity root (slot 0 wins VMID 8).
    size_t start = 0;
    if (!d.be.progCalls.empty() && d.be.progCalls[0].second == 0x200000ull) start = 1;
    CHECK(d.be.progCalls.size() - start >= 8u);
    for (size_t i = start; i < d.be.progCalls.size(); i++) {
        CHECK(d.be.progCalls[i].first >= 8u && d.be.progCalls[i].first <= 15u);
        CHECK_EQ(d.be.progCalls[i].second, d.be.coherentRoot);
    }
    d.dev.destroy();
}

static void testEncodeFlagAndCounters() {
    Dev d;
    d.be.arenaOn = true;
    phxn_vcn_ctx_in in = mkSmall();
    in.flags = PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE;
    vcn::CtxInfo none{};
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    CHECK(d.dev.create(1, in, none, false, false, &h, &out) == Status::Ok);
    CHECK_EQ(out.reserved, uint32_t(PHXN_VCN_CTX_F_MC_ARENA));
    phxn_vcn_submit_out so{};
    CHECK(d.dev.submit(1, mkSubmit(h, 8, out.arena_va + 0x1000ull), false, true, &so) == Status::Ok);
    CHECK_EQ(d.dev.encodes(), 1ull);
    CHECK_EQ(d.dev.decodes(), 0ull);
    CHECK(d.dev.release(1, h) == Status::Ok);
    d.dev.destroy();
}

int main() {
    testIndirectBufferCarriesClientVa();
    testCoherentMcArena();
    testCoherentMcBoundaries();
    testCoherentVmidSharesAndReprograms();
    testEncodeFlagAndCounters();
    testGateAndFirmware();
    testCreateAndQuotas();
    testSubmitWait();
    testInflightAndRecovery();
    testKickFailureAndStickyFault();
    testNoAutoRecoverByDefault();
    testSuspendResume();
    testMultiContextSequence();
    testRingFullBusy();
    testDeviceAssignedVmid();
    testSharedMmhubVmidReprograms();
    testInitialWptrFromBootRingtest();
    testConcurrentContexts();
    printf("test_vcn_device: OK\n");
    return 0;
}
