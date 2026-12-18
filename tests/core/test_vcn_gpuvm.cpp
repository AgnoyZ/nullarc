// SPDX-License-Identifier: MIT
// test_vcn_gpuvm.cpp — Stage 1 dynamic VCN GPUVM BOs at the Device/Backend seam (host-only, ASan+UBSan).
//
// Covers: debug.phx_vcn_gpuvm fail-closed gate, dynamic context create (shared root, no arena), selector-130
// create/free/query + quotas (512 MiB/BO, 1 GiB/ctx, 2 GiB/conn), selector-131 copied bounds, BO-EXEC IB
// validation and the no-prefix unified packet, map/invalidate failure rollback, unmap -> invalidate -> free
// ordering, DMA-live quarantine on in-flight/faulted release and Device destroy, plus source contracts for the
// shell's ENG0-only invalidation sequence and selector wiring.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "os_sim_harness.h"

#include "PhxVcnQueue.h"
#include "vcn/vcn_device.h"
#include "vcn/vcn_vm.h"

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
    std::atomic<uint32_t> fence{0};
    uint32_t rptr = 0;
    uint32_t kicks = 0, powerUps = 0, powerDowns = 0, programs = 0;
    uint32_t lastVmid = 0;
    uint64_t lastPt = 0;
    bool failKick = false;
    bool failMap = false, failUnmapPt = false, failInvalidate = false, failFree = false, failCopy = false;
    uint64_t root = 0x400000ull;
    uint32_t arenaAllocs = 0;

    struct Bo {
        bool used = false;
        bool mapped = true;
        bool quarantined = false;
        uint32_t id = 0;
        uint64_t va = 0, bytes = 0;
        std::vector<uint8_t> data;   // populated only for BOs <= 4 MiB (copy tests)
    };
    Bo bos[PHXN_VCN_MAX_TOTAL_BO]{};
    // Stage 3C-2 Option 1: high-UMA dynamic BOs receive MC-identity VAs in the FB MC aperture
    // [fbMcBase + 256 MiB, fbMcBase + 4 GiB - 64 MiB) = [0x80_1000_0000, 0x80_FC00_0000).
    static constexpr uint64_t kFbMcBase = 0x8000000000ull;
    static constexpr uint64_t kFbSize = 4ull << 30;
    static constexpr uint64_t kHighUmaStart = kFbMcBase + (256ull << 20);
    static constexpr uint64_t kHighUmaEnd = kFbMcBase + kFbSize - (64ull << 20);
    uint64_t nextVa = kHighUmaStart;
    uint32_t mapCalls = 0, unmapPtCalls = 0, freeCalls = 0, freeQuarantineCalls = 0, invalidateCalls = 0;
    uint32_t copyCalls = 0;
    uint32_t diagCalls = 0;
    vcn::TimeoutDiagLatch timeoutDiag;
    std::vector<uint32_t> invalidateMasks;
    std::vector<std::string> order;   // ordered "map:<id>", "unmap:<id>", "inv:<mask>", "free:<id>", "quar:<id>"

    Status powerUp() override { powerUps++; return Status::Ok; }
    Status powerDown() override { powerDowns++; rptr = 0; return Status::Ok; }
    Status kernelRing(uint32_t **kva, uint32_t *dw, uint64_t *mc, uint64_t *va, uint32_t *fd) override {
        *kva = ring; *dw = 1024; *mc = 0x8000000000ull; *va = 0x900000ull; *fd = 1024;
        return Status::Ok;
    }
    Status kick(uint64_t) override {
        kicks++;
        if (failKick) return Status::NotReady;
        rptr = (rptr + 64u) & 1023u;
        return Status::Ok;
    }
    Status ringRptr(uint32_t *out) override { *out = rptr; return Status::Ok; }
    Status programVmid(uint32_t vmid, uint64_t pt) override {
        programs++; lastVmid = vmid; lastPt = pt;
        return Status::Ok;
    }
    uint32_t fenceValue() override { return fence.load(std::memory_order_acquire); }
    void logTimeoutDiag(uint32_t seq) override {
        diagCalls++;
        timeoutDiag.record(seq, rptr, rptr + 64u, 0x00000002u, 0x00000101u, 0x00000105u, 0x0u, 0x0ull);
    }

    // coherent arena minimal (for the backward-compatibility create check)
    bool arenaOn = true;
    uint64_t coherentRoot() const { return arenaOn ? root : 0; }
    uint64_t coherentPtRoot() const override { return coherentRoot(); }
    uint64_t vcnVmRoot() const override { return root; }
    Status arenaAlloc(uint64_t bytes, uint32_t *id, uint64_t *mc, uint64_t *b) override {
        arenaAllocs++;
        if (!arenaOn) return Status::Unsupported;
        *id = 1; *mc = 0x8000000000ull; *b = bytes; return Status::Ok;
    }
    Status arenaFree(uint32_t) override { return Status::Ok; }

    Bo *find(uint32_t id) {
        for (auto &b : bos) if (b.used && b.id == id) return &b;
        return nullptr;
    }
    Status gpuVmMap(uint32_t id, uint64_t bytes, uint64_t align, uint32_t flags, uint64_t *vaOut,
                    uint64_t *bytesOut) override {
        mapCalls++;
        order.push_back("map:" + std::to_string(id));
        if (failMap) return Status::NoMemory;
        // Stage 3C-2 Option 1: fail closed on PHXN_VCN_BO_F_NO_HIGH_UMA / SYS_PAGES fallback.
        if (flags & PHXN_VCN_BO_F_NO_HIGH_UMA) return Status::NoMemory;
        if (align == 0) align = 4096;
        for (auto &b : bos) {
            if (b.used) continue;
            const uint64_t va = (nextVa + align - 1) & ~(align - 1);
            if (va < kHighUmaStart || bytes > kHighUmaEnd - va) return Status::NoMemory;
            const uint64_t vramOffset = va - kFbMcBase;
            uint64_t resolvedVa = 0;
            const Status rv = vcn::resolveHighUmaMcIdentityVa(
                kFbMcBase, kFbSize, vramOffset, va, bytes, align, &resolvedVa);
            if (rv != Status::Ok) return rv;
            b = Bo{};
            b.used = true; b.id = id; b.va = resolvedVa; b.bytes = bytes; b.mapped = true;
            if (bytes <= (4ull << 20)) b.data.assign(static_cast<size_t>(bytes), 0);
            nextVa = resolvedVa + bytes;
            *vaOut = resolvedVa;
            *bytesOut = bytes;
            return Status::Ok;
        }
        return Status::NoResources;
    }
    Status gpuVmUnmapPt(uint32_t id) override {
        unmapPtCalls++;
        order.push_back("unmap:" + std::to_string(id));
        if (failUnmapPt) return Status::Faulted;
        Bo *b = find(id);
        if (!b) return Status::NotFound;
        if (b->quarantined) return Status::Ok;
        b->mapped = false;
        return Status::Ok;
    }
    Status gpuVmFreeBacking(uint32_t id, bool quarantine) override {
        if (quarantine) {
            freeQuarantineCalls++;
            order.push_back("quar:" + std::to_string(id));
            Bo *b = find(id);
            if (!b) return Status::NotFound;
            b->quarantined = true;
            return Status::Ok;
        }
        freeCalls++;
        order.push_back("free:" + std::to_string(id));
        if (failFree) return Status::Faulted;
        Bo *b = find(id);
        if (!b) return Status::NotFound;
        if (b->quarantined) return Status::Ok;   // never free a quarantined backing
        *b = Bo{};
        return Status::Ok;
    }
    Status gpuVmInvalidate(uint32_t mask) override {
        invalidateCalls++;
        order.push_back("inv:" + std::to_string(mask));
        invalidateMasks.push_back(mask);
        return failInvalidate ? Status::Timeout : Status::Ok;
    }
    Status gpuVmCopy(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toVm) override {
        copyCalls++;
        if (failCopy) return Status::Faulted;
        Bo *b = find(id);
        if (!b || !b->mapped) return Status::NotFound;
        if (offset > b->bytes || bytes > b->bytes - offset) return Status::BadArgument;
        if (b->data.size() != b->bytes) return Status::Unsupported;   // large metadata-only BO
        if (toVm) memcpy(b->data.data() + offset, buf, bytes);
        else memcpy(buf, b->data.data() + offset, bytes);
        return Status::Ok;
    }
};

phxn_vcn_ctx_in mkDynamic(uint32_t flags = PHXN_VCN_F_GPUVM_BO) {
    phxn_vcn_ctx_in in{};
    in.abi = PHXN_VCN_ABI;
    in.op = PHXN_VCN_OP_CREATE;
    in.codec = 0x68766331u;
    in.coded_width = 3840;
    in.coded_height = 2160;
    in.bit_depth = 10;
    in.dpb_slots = 8;
    in.flags = flags;
    return in;
}

phxn_vcn_ctx_in mkCoherent() {
    phxn_vcn_ctx_in in = mkDynamic(PHXN_VCN_F_COHERENT_MC);
    in.coded_width = 320;
    in.coded_height = 240;
    in.bit_depth = 8;
    in.dpb_slots = 1;
    return in;
}

phxn_vcn_bo mkBo(uint32_t handle, uint32_t op, uint64_t size = 4096, uint64_t align = 4096,
                 uint32_t flags = PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE) {
    phxn_vcn_bo b{};
    b.abi = PHXN_VCN_ABI;
    b.handle = handle;
    b.op = op;
    b.flags = flags;
    b.size = size;
    b.alignment = align;
    return b;
}

struct Dev {
    Sim sim;
    FakeBackend be;
    vcn::Device dev;
    Dev(bool gpuVmGate = true) {
        CHECK(dev.init(sim.os, &be) == Status::Ok);
        dev.setGate(true);
        dev.setGpuVmGate(gpuVmGate);
        dev.noteFirmwareLoaded(0x81000000ull, 403600);
    }
    ~Dev() { dev.destroy(); }
    uint32_t create(uint32_t conn = 1, const phxn_vcn_ctx_in &in = mkDynamic(), phxn_vcn_ctx_out *outRet = nullptr) {
        vcn::CtxInfo info{};
        phxn_vcn_ctx_out out{};
        uint32_t h = 0;
        const Status r = dev.create(conn, in, info, false, false, &h, &out);
        CHECK(r == Status::Ok);
        CHECK_EQ(out.reserved, uint32_t(PHXN_VCN_CTX_F_GPUVM_BO));
        CHECK_EQ(out.vmid, 0u);
        CHECK_EQ(out.arena_va, 0ull);
        CHECK_EQ(out.arena_bytes, 0ull);
        CHECK_EQ(be.arenaAllocs, 0u);
        if (outRet) *outRet = out;
        return h;
    }
};

static Status createBo(vcn::Device &dev, uint32_t conn, uint32_t ctx, uint64_t bytes, uint32_t flags,
                       phxn_vcn_bo *out, uint64_t align = 4096) {
    phxn_vcn_bo req = mkBo(ctx, PHXN_VCN_BO_OP_CREATE, bytes, align, flags);
    phxn_vcn_bo rep{};
    const Status s = dev.boControl(conn, req, &rep);
    if (out) *out = rep;
    return s;
}

static Status freeBo(vcn::Device &dev, uint32_t conn, uint32_t ctx, uint32_t handle) {
    phxn_vcn_bo req{};
    req.abi = PHXN_VCN_ABI;
    req.handle = ctx;
    req.op = PHXN_VCN_BO_OP_FREE;
    req.bo_handle = handle;
    phxn_vcn_bo rep{};
    return dev.boControl(conn, req, &rep);
}

static void testGateFailClosed() {
    Dev d(false);
    phxn_vcn_ctx_out out{};
    uint32_t h = 0;
    vcn::CtxInfo info{};
    CHECK(d.dev.create(1, mkDynamic(), info, false, false, &h, &out) == Status::Unsupported);
    CHECK_EQ(out.status, static_cast<uint32_t>(Status::Unsupported));
    CHECK_EQ(out.handle, 0u);
    CHECK_EQ(d.be.powerUps, 0u);
    CHECK_EQ(d.be.programs, 0u);

    phxn_vcn_bo breq = mkBo(1, PHXN_VCN_BO_OP_CREATE);
    phxn_vcn_bo bout{};
    CHECK(d.dev.boControl(1, breq, &bout) == Status::Unsupported);
    CHECK_EQ(bout.status, static_cast<uint32_t>(Status::Unsupported));
    CHECK_EQ(d.be.mapCalls, 0u);
    uint8_t data[4] = {};
    uint32_t copied = 0;
    CHECK(d.dev.boCopy(1, 1, 1, 0, data, sizeof(data), true, &copied) == Status::Unsupported);

    // The coherent-arena path stays available while debug.phx_vcn_gpuvm is 0 (backward compatibility).
    vcn::CtxInfo zero{};
    uint32_t ch = 0;
    phxn_vcn_ctx_out co{};
    CHECK(d.dev.create(1, mkCoherent(), zero, false, false, &ch, &co) == Status::Ok);
    CHECK_EQ(co.reserved, uint32_t(PHXN_VCN_CTX_F_MC_ARENA));
    CHECK_EQ(co.vmid, 0u);
    CHECK_EQ(d.be.arenaAllocs, 1u);
    CHECK(d.dev.release(1, ch) == Status::Ok);
}

static void testLifecycleCopySubmit() {
    Dev d(true);
    const uint32_t h = d.create(1);

    // CREATE data BO.
    phxn_vcn_bo rep{};
    CHECK(createBo(d.dev, 1, h, 8192, PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE, &rep) == Status::Ok);
    CHECK_EQ(rep.status, 0u);
    CHECK_EQ(rep.handle, h);   // out echoes the (device-mapped) context handle passed in
    CHECK(rep.bo_handle >= 1 && rep.bo_handle <= PHXN_VCN_MAX_BO_PER_CONN);
    CHECK(rep.va >= FakeBackend::kHighUmaStart && rep.va + rep.size <= FakeBackend::kHighUmaEnd);
    CHECK_EQ(rep.va & 4095ull, 0ull);
    CHECK_EQ(rep.size, 8192ull);
    const uint32_t dataBo = rep.bo_handle;
    const uint64_t dataVa = rep.va;
    CHECK_EQ(d.be.mapCalls, 1u);
    CHECK_EQ(d.be.invalidateMasks.size(), 1u);
    CHECK((d.be.invalidateMasks[0] & 1u) != 0u);   // slot 0 -> MMHUB VMID 8 -> bit 0
    CHECK(std::find(d.be.order.begin(), d.be.order.end(), "map:1") != d.be.order.end());
    CHECK(d.be.order.size() >= 2u && d.be.order[d.be.order.size() - 1].rfind("inv:", 0) == 0);
    CHECK_EQ(d.dev.boActive(), 1u);
    CHECK_EQ(d.dev.boBytes(), 8192ull);

    // QUERY returns the same lifetime fields; wrong flags/op/handles fail closed.
    phxn_vcn_bo q = mkBo(h, PHXN_VCN_BO_OP_QUERY);
    q.flags = 0; q.size = 0; q.alignment = 0; q.bo_handle = dataBo;
    phxn_vcn_bo qo{};
    CHECK(d.dev.boControl(1, q, &qo) == Status::Ok);
    CHECK_EQ(qo.va, dataVa);
    CHECK_EQ(qo.size, 8192ull);
    CHECK_EQ(qo.bo_handle, dataBo);
    q.bo_handle = 99;
    CHECK(d.dev.boControl(1, q, &qo) == Status::NotFound);
    CHECK(createBo(d.dev, 1, h, 0, 0, nullptr) == Status::BadArgument);
    CHECK(createBo(d.dev, 1, h, 8192, 0, nullptr, 1000) == Status::BadArgument);
    CHECK(createBo(d.dev, 1, h, 8192, 1u << 20, nullptr) == Status::BadArgument);
    CHECK(createBo(d.dev, 1, 2, 8192, 0, nullptr) == Status::NotFound);
    CHECK(createBo(d.dev, 2, h, 8192, 0, nullptr) == Status::NotFound);
    CHECK(createBo(d.dev, 1, h, PHXN_VCN_MAX_BO_BYTES + 4096, 0, nullptr) == Status::BadArgument);
    CHECK_EQ(d.dev.boActive(), 1u);

    // Selector 131 copy path via Device::boCopy (upload then readback), plus bounds/alignment refusals.
    uint8_t payload[8192];
    for (uint32_t i = 0; i < sizeof(payload); i++) payload[i] = static_cast<uint8_t>(i * 37u + 11u);
    uint32_t copied = 0;
    CHECK(d.dev.boCopy(1, h, dataBo, 0, payload, 8192, true, &copied) == Status::Ok);
    CHECK_EQ(copied, 8192u);
    uint8_t back[8192];
    memset(back, 0, sizeof(back));
    CHECK(d.dev.boCopy(1, h, dataBo, 0, back, 8192, false, &copied) == Status::Ok);
    CHECK(memcmp(payload, back, sizeof(payload)) == 0);
    CHECK_EQ(d.dev.boCopyOps(), 2ull);
    CHECK_EQ(d.be.copyCalls, 2u);

    uint8_t tmp[64] = {};
    CHECK(d.dev.boCopy(1, h, dataBo, 0, tmp, 0, true, &copied) == Status::BadArgument);
    CHECK(d.dev.boCopy(1, h, dataBo, 2, tmp, 64, true, &copied) == Status::BadArgument);
    CHECK(d.dev.boCopy(1, h, dataBo, 8192, tmp, 1, true, &copied) == Status::BadArgument);
    CHECK(d.dev.boCopy(1, h, dataBo, 4096, tmp, 4097, true, &copied) == Status::BadArgument);
    CHECK(d.dev.boCopy(1, h, dataBo, 0, tmp, PHXN_VCN_BO_IO_MAX + 1, true, &copied) == Status::BadArgument);
    CHECK(d.dev.boCopy(1, h, 99, 0, tmp, 16, true, &copied) == Status::NotFound);
    CHECK(d.dev.boCopy(2, h, dataBo, 0, tmp, 16, true, &copied) == Status::NotFound);
    CHECK(d.dev.boCopy(1, 2, dataBo, 0, tmp, 16, true, &copied) == Status::NotFound);

    // EXEC IB BO: needs the explicit EXEC flag; submit validates ownership/range, emits the no-prefix packet.
    phxn_vcn_bo execRep{};
    CHECK(createBo(d.dev, 1, h, 4096, PHXN_VCN_BO_F_EXEC | PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE,
                   &execRep) == Status::Ok);
    const uint32_t execBo = execRep.bo_handle;
    const uint64_t execVa = execRep.va;
    CHECK_EQ(d.dev.boActive(), 2u);
    CHECK_EQ(d.dev.boBytes(), 12288ull);

    phxn_vcn_submit_in sin{};
    sin.handle = h;
    sin.ib_dwords = 16;
    sin.timeout_ms = 1000;
    sin.ib_va = execVa;
    phxn_vcn_submit_out sout{};
    CHECK(d.dev.submit(1, sin, false, true, &sout) == Status::Ok);   // covered is ignored in dynamic mode
    CHECK_EQ(d.be.ring[0], phx_vcn::kUnifiedIndirectBuffer);
    CHECK_EQ(d.be.ring[1], 8u);                                      // slot 0 -> MMHUB VMID 8
    CHECK_EQ(d.be.ring[2], static_cast<uint32_t>(execVa));
    CHECK_EQ(d.be.ring[3], static_cast<uint32_t>(execVa >> 32));
    CHECK_EQ(d.be.ring[4], 16u);
    CHECK_EQ(d.be.ring[5], phx_vcn::kUnifiedFence);
    for (uint32_t i = 0; i < 11u; i++)
        CHECK(d.be.ring[i] != phx_vcn::kUnifiedRegWrite && d.be.ring[i] != phx_vcn::kUnifiedRegWait);
    CHECK_EQ(d.be.kicks, 1u);
    CHECK_EQ(d.dev.decodes(), 1u);
    const uint32_t submittedSeq = sout.fence_seq;

    // A non-EXEC BO, an out-of-range IB and a wrong connection/context are refused before any ring write.
    const uint32_t kicksBefore = d.be.kicks;
    uint32_t ringCopy[16];
    memcpy(ringCopy, d.be.ring, sizeof(ringCopy));
    phxn_vcn_submit_in bad = sin;
    bad.ib_va = dataVa;
    CHECK(d.dev.submit(1, bad, false, true, &sout) == Status::BadArgument);
    bad.ib_va = execVa + 4096ull - 4ull;   // 64-byte IB crosses the BO end
    CHECK(d.dev.submit(1, bad, false, true, &sout) == Status::BadArgument);
    bad.ib_va = execVa + 4096ull;
    CHECK(d.dev.submit(1, bad, false, true, &sout) == Status::BadArgument);
    CHECK(d.dev.submit(2, sin, false, true, &sout) == Status::NotFound);
    CHECK_EQ(d.be.kicks, kicksBefore);
    CHECK(memcmp(ringCopy, d.be.ring, sizeof(ringCopy)) == 0);

    // Retire the submitted sequence, then free the data BO: unmap -> invalidate -> free order, no quarantine.
    d.be.fence.store(submittedSeq);
    d.be.order.clear();
    const uint32_t invBefore = d.be.invalidateCalls;
    const uint32_t unmapBefore = d.be.unmapPtCalls;
    const uint32_t freeBefore = d.be.freeCalls;
    CHECK(freeBo(d.dev, 1, h, dataBo) == Status::Ok);
    CHECK_EQ(d.be.unmapPtCalls, unmapBefore + 1u);
    CHECK_EQ(d.be.invalidateCalls, invBefore + 1u);
    CHECK_EQ(d.be.freeCalls, freeBefore + 1u);
    CHECK_EQ(d.be.freeQuarantineCalls, 0u);
    // The exact order is unmap:<id>, inv:<mask>, free:<id>.
    int seen = 0;
    for (const std::string &e : d.be.order) {
        if (e.rfind("unmap:", 0) == 0) { CHECK_EQ(seen, 0); seen = 1; }
        else if (e.rfind("inv:", 0) == 0) { CHECK_EQ(seen, 1); seen = 2; }
        else if (e.rfind("free:", 0) == 0) { CHECK_EQ(seen, 2); seen = 3; }
    }
    CHECK_EQ(seen, 3);
    CHECK_EQ(d.dev.boActive(), 1u);
    CHECK_EQ(d.dev.boBytes(), 4096ull);
    phxn_vcn_bo check = mkBo(h, PHXN_VCN_BO_OP_QUERY);
    check.flags = 0; check.bo_handle = dataBo;
    CHECK(d.dev.boControl(1, check, &qo) == Status::NotFound);
    bad = sin;
    bad.ib_va = dataVa;
    CHECK(d.dev.submit(1, bad, false, true, &sout) == Status::BadArgument);

    // Free the EXEC BO (no in-flight reference left), then submit to it must fail closed.
    CHECK(freeBo(d.dev, 1, h, execBo) == Status::Ok);
    CHECK_EQ(d.dev.boActive(), 0u);
    CHECK_EQ(d.dev.boBytes(), 0ull);
    CHECK(d.dev.submit(1, sin, false, true, &sout) == Status::BadArgument);
    CHECK(d.dev.release(1, h) == Status::Ok);
    CHECK_EQ(d.dev.boQuarantined(), 0u);
}

static void testQuotas() {
    Dev d(true);
    const uint32_t h1 = d.create(1);
    phxn_vcn_bo r1{}, r2{}, r3{};
    const uint32_t RW = PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE;

    // 512 MiB per-BO cap.
    CHECK(createBo(d.dev, 1, h1, 512ull << 20, RW, &r1) == Status::Ok);
    CHECK_EQ(r1.size, 512ull << 20);
    CHECK(createBo(d.dev, 1, h1, (512ull << 20) + 4096, RW, &r2) == Status::BadArgument);
    // 1 GiB per-context cap: second 512 MiB reaches exactly 1 GiB, any further page is refused.
    CHECK(createBo(d.dev, 1, h1, 512ull << 20, RW, &r2) == Status::Ok);
    CHECK(createBo(d.dev, 1, h1, 4096, RW, &r3) == Status::NoResources);
    CHECK_EQ(r3.status, static_cast<uint32_t>(Status::NoResources));
    CHECK_EQ(d.dev.boActive(), 2u);
    CHECK_EQ(d.dev.boBytes(), 1ull << 30);

    // 2 GiB per-connection cap across contexts: h2 adds 1 GiB, then refuses; a new h3 adds nothing.
    const uint32_t h2 = d.create(1);
    CHECK(createBo(d.dev, 1, h2, 512ull << 20, RW, &r1) == Status::Ok);
    CHECK(createBo(d.dev, 1, h2, 512ull << 20, RW, &r2) == Status::Ok);
    CHECK(createBo(d.dev, 1, h2, 4096, RW, &r3) == Status::NoResources);
    const uint32_t h3 = d.create(1);
    CHECK(createBo(d.dev, 1, h3, 4096, RW, &r3) == Status::NoResources);
    CHECK_EQ(d.dev.boActive(), 4u);
    CHECK_EQ(d.dev.boBytes(), 2ull << 30);

    // Freeing one BO returns its quota: a 512 MiB BO on h3 now fits, and the next 4 KiB is refused again.
    // Connection-local handles are lowest-free per connection: h1 owns handles 1 and 2.
    phxn_vcn_bo q{};
    CHECK(freeBo(d.dev, 1, h1, 1u) == Status::Ok);
    CHECK(createBo(d.dev, 1, h3, 512ull << 20, RW, &r3) == Status::Ok);
    CHECK(createBo(d.dev, 1, h3, 4096, RW, &q) == Status::NoResources);
    CHECK_EQ(d.dev.boBytes(), 2ull << 30);
    CHECK(d.dev.release(1, h1) == Status::Ok);
    CHECK(d.dev.release(1, h2) == Status::Ok);
    CHECK(d.dev.release(1, h3) == Status::Ok);
    CHECK_EQ(d.dev.boActive(), 0u);
    CHECK_EQ(d.dev.boBytes(), 0ull);
}

static void testFailureRollback() {
    Dev d(true);
    const uint32_t h = d.create(1);
    phxn_vcn_bo rep{};

    // Backend map failure: no slot/quota/invalidate leak.
    d.be.failMap = true;
    CHECK(createBo(d.dev, 1, h, 8192, PHXN_VCN_BO_F_READ, &rep) == Status::NoMemory);
    CHECK_EQ(rep.status, static_cast<uint32_t>(Status::NoMemory));
    CHECK_EQ(d.dev.boActive(), 0u);
    CHECK_EQ(d.dev.boBytes(), 0ull);
    CHECK_EQ(d.be.invalidateCalls, 0u);
    CHECK(d.dev.boFaults() >= 1u);
    d.be.failMap = false;
    CHECK(createBo(d.dev, 1, h, 8192, PHXN_VCN_BO_F_READ, &rep) == Status::Ok);
    const uint32_t first = rep.bo_handle;
    CHECK_EQ(d.dev.boBytes(), 8192ull);

    // Invalidate failure after a successful map: Device unmaps and frees the just-created BO outside the lock.
    d.be.failInvalidate = true;
    d.be.order.clear();
    const uint32_t unmapBefore = d.be.unmapPtCalls;
    const uint32_t freeBefore = d.be.freeCalls;
    CHECK(createBo(d.dev, 1, h, 8192, PHXN_VCN_BO_F_READ, &rep) == Status::Timeout);
    CHECK_EQ(rep.status, static_cast<uint32_t>(Status::Timeout));
    CHECK_EQ(d.be.unmapPtCalls, unmapBefore + 1u);
    CHECK_EQ(d.be.freeCalls, freeBefore + 1u);
    CHECK_EQ(d.dev.boActive(), 1u);
    CHECK_EQ(d.dev.boBytes(), 8192ull);
    CHECK_EQ(d.be.freeQuarantineCalls, 0u);
    d.be.failInvalidate = false;
    // Quota was released: an 8192-byte BO succeeds again and gets a fresh handle/VA.
    CHECK(createBo(d.dev, 1, h, 8192, PHXN_VCN_BO_F_READ, &rep) == Status::Ok);
    CHECK(rep.bo_handle != 0);
    CHECK_EQ(d.dev.boActive(), 2u);
    CHECK(freeBo(d.dev, 1, h, first) == Status::Ok);
    CHECK(freeBo(d.dev, 1, h, rep.bo_handle) == Status::Ok);
    CHECK(d.dev.release(1, h) == Status::Ok);
}

static void testNoHighUmaRefusedAndTimeoutLatch() {
    // Stage 3C-2 Option 1: PHXN_VCN_BO_F_NO_HIGH_UMA fails closed (Status::NoMemory) without leaking slots.
    {
        Dev d(true);
        const uint32_t h = d.create(1);
        phxn_vcn_bo rep{};
        CHECK(createBo(d.dev, 1, h, 4096,
                       PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE | PHXN_VCN_BO_F_NO_HIGH_UMA, &rep) ==
              Status::NoMemory);
        CHECK_EQ(rep.status, static_cast<uint32_t>(Status::NoMemory));
        CHECK_EQ(rep.va, 0ull);
        CHECK_EQ(rep.bo_handle, 0u);
        CHECK_EQ(d.dev.boActive(), 0u);
        CHECK_EQ(d.dev.boBytes(), 0ull);
        CHECK_EQ(d.be.invalidateCalls, 0u);
        CHECK(d.dev.release(1, h) == Status::Ok);
    }
    // Stage 3C-2 observability: a wait timeout sets lastStep=30 and populates the TimeoutDiagLatch snapshot.
    {
        Dev d(true);
        const uint32_t h = d.create(1);
        phxn_vcn_bo execRep{};
        CHECK(createBo(d.dev, 1, h, 4096, PHXN_VCN_BO_F_EXEC | PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE,
                       &execRep) == Status::Ok);
        phxn_vcn_submit_in sin{};
        sin.handle = h;
        sin.ib_dwords = 8;
        sin.timeout_ms = 1000;
        sin.ib_va = execRep.va;
        phxn_vcn_submit_out sout{};
        CHECK(d.dev.submit(1, sin, false, true, &sout) == Status::Ok);

        CHECK(!d.be.timeoutDiag.snapshot().valid);
        phxn_vcn_wait_in wi{};
        wi.handle = h;
        wi.fence_seq = sout.fence_seq;
        wi.timeout_ms = 1;
        phxn_vcn_wait_out wo{};
        CHECK(d.dev.wait(1, wi, true, &wo) == Status::Timeout);
        CHECK_EQ(d.dev.lastStep(), 30u);
        CHECK_EQ(d.be.diagCalls, 1u);
        const vcn::TimeoutDiagSnapshot td = d.be.timeoutDiag.snapshot();
        CHECK(td.valid);
        CHECK_EQ(td.seq, sout.fence_seq);
        CHECK_EQ(td.rptr, d.be.rptr);
        CHECK_EQ(td.wptr, d.be.rptr + 64u);
        CHECK_EQ(td.status, 0x00000002u);
        CHECK_EQ(td.vcpu, 0x00000101u);
        CHECK_EQ(td.pwr, 0x00000105u);
        CHECK_EQ(td.mmhubFault, 0u);
        CHECK_EQ(td.mmhubAddr, 0ull);
        CHECK(d.dev.release(1, h) == Status::Ok);
    }
}

static void testQuarantineDmaLive() {
    // In-flight BO free -> DMA-live quarantine (no unmap/free); context release quarantines the rest.
    {
        Dev d(true);
        const uint32_t h = d.create(1);
        phxn_vcn_bo dataRep{}, execRep{};
        CHECK(createBo(d.dev, 1, h, 4096, PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE, &dataRep) == Status::Ok);
        CHECK(createBo(d.dev, 1, h, 4096, PHXN_VCN_BO_F_EXEC | PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE,
                       &execRep) == Status::Ok);
        phxn_vcn_submit_in sin{};
        sin.handle = h; sin.ib_dwords = 8; sin.timeout_ms = 1000; sin.ib_va = execRep.va;
        phxn_vcn_submit_out sout{};
        CHECK(d.dev.submit(1, sin, false, true, &sout) == Status::Ok);   // in-flight, fence stays 0
        d.be.order.clear();
        const uint32_t unmapBefore = d.be.unmapPtCalls;
        const uint32_t freeBefore = d.be.freeCalls;
        CHECK(freeBo(d.dev, 1, h, dataRep.bo_handle) == Status::Ok);
        CHECK_EQ(d.be.freeQuarantineCalls, 1u);
        CHECK_EQ(d.be.unmapPtCalls, unmapBefore);
        CHECK_EQ(d.be.freeCalls, freeBefore);
        CHECK_EQ(d.dev.boActive(), 1u);
        CHECK_EQ(d.dev.boQuarantined(), 1u);
        phxn_vcn_bo q = mkBo(h, PHXN_VCN_BO_OP_QUERY);
        q.flags = 0; q.bo_handle = dataRep.bo_handle;
        phxn_vcn_bo qo{};
        CHECK(d.dev.boControl(1, q, &qo) == Status::NotFound);
        // Release: the remaining EXEC BO was in flight -> quarantined; the already-quarantined record is reaped
        // from the Device table without a second backend call.
        CHECK(d.dev.release(1, h) == Status::Ok);
        CHECK_EQ(d.be.freeQuarantineCalls, 2u);
        CHECK_EQ(d.be.freeCalls, freeBefore);
        CHECK_EQ(d.dev.boActive(), 0u);
        CHECK_EQ(d.dev.boBytes(), 0ull);
    }
    // Faulted context (kick failure): release quarantines.
    {
        Dev d(true);
        const uint32_t h = d.create(1);
        phxn_vcn_bo rep{};
        CHECK(createBo(d.dev, 1, h, 4096, PHXN_VCN_BO_F_EXEC, &rep) == Status::Ok);
        phxn_vcn_submit_in sin{};
        sin.handle = h; sin.ib_dwords = 8; sin.timeout_ms = 1000; sin.ib_va = rep.va;
        d.be.failKick = true;
        phxn_vcn_submit_out sout{};
        CHECK(d.dev.submit(1, sin, false, true, &sout) == Status::NotReady);   // faults the context
        d.be.failKick = false;
        CHECK(d.dev.release(1, h) == Status::Ok);
        CHECK_EQ(d.be.freeQuarantineCalls, 1u);
        CHECK_EQ(d.be.freeCalls, 0u);
        CHECK_EQ(d.be.unmapPtCalls, 0u);
    }
    // Device destroy with live BOs -> DMA-live quarantine, never free.
    {
        Sim sim;
        FakeBackend be;
        vcn::Device dev;
        CHECK(dev.init(sim.os, &be) == Status::Ok);
        dev.setGate(true);
        dev.setGpuVmGate(true);
        dev.noteFirmwareLoaded(0x81000000ull, 403600);
        vcn::CtxInfo info{};
        uint32_t h = 0;
        phxn_vcn_ctx_out co{};
        CHECK(dev.create(1, mkDynamic(), info, false, false, &h, &co) == Status::Ok);
        phxn_vcn_bo rep{};
        CHECK(createBo(dev, 1, h, 4096, PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE, &rep) == Status::Ok);
        dev.destroy();
        CHECK_EQ(be.freeQuarantineCalls, 1u);
        CHECK_EQ(be.freeCalls, 0u);
        CHECK_EQ(be.unmapPtCalls, 0u);
        bool retained = false;
        for (const auto &b : be.bos) if (b.used && b.quarantined) retained = true;
        CHECK(retained);
    }
    // Safe release (no in-flight work): unmap -> invalidate -> free; no quarantine.
    {
        Dev d(true);
        const uint32_t h = d.create(1);
        phxn_vcn_bo rep{};
        CHECK(createBo(d.dev, 1, h, 4096, PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE, &rep) == Status::Ok);
        d.be.order.clear();
        CHECK(d.dev.release(1, h) == Status::Ok);
        CHECK_EQ(d.be.unmapPtCalls, 1u);
        CHECK_EQ(d.be.freeCalls, 1u);
        CHECK_EQ(d.be.freeQuarantineCalls, 0u);
        CHECK(d.be.invalidateCalls >= 1u);
        CHECK_EQ(d.dev.boActive(), 0u);
    }
}

static std::string sourcePath(const char *rel) {
    const std::string file = __FILE__;
    const size_t slash = file.find_last_of('/');
    const std::string dir = slash == std::string::npos ? std::string(".") : file.substr(0, slash);
    return dir + "/../../" + rel;
}

static std::string readAll(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return std::string();
    std::string s;
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

static bool has(const std::string &s, const char *needle) { return s.find(needle) != std::string::npos; }

static std::string bodyOf(const std::string &src, const char *sig) {
    const size_t at = src.find(sig);
    if (at == std::string::npos) return std::string();
    const size_t open = src.find('{', at);
    if (open == std::string::npos) return std::string();
    int depth = 0;
    for (size_t i = open; i < src.size(); i++) {
        if (src[i] == '{') depth++;
        else if (src[i] == '}' && --depth == 0) return src.substr(open, i - open + 1);
    }
    return std::string();
}

static void testShellSourceContracts() {
    const std::string svc = readAll(sourcePath("src/phxbringup/v2/PhxBringupService.cpp"));
    CHECK(!svc.empty());
    // Sysctl debug.phx_vcn_gpuvm exists, default 0, registered separately.
    CHECK(has(svc, "{\"phx_vcn_gpuvm\", PHX_OS_SYSCTL_TYPE_INT"));
    CHECK(has(svc, "registerVcnGpuVmSysctls();"));
    CHECK(has(svc, "vcn_.setGpuVmGate(false);"));
    CHECK(has(svc, "phx-vcn-gpuvm"));
    // ENG0-only invalidation sequence (per active VMID bit, sem/req/ack), never MMHUB globals or ENG16.
    const std::string inv = bodyOf(svc, "phx::Status PhxBringup::VcnHw::gpuVmInvalidate(");
    CHECK(!inv.empty());
    CHECK(has(inv, "kMmhubInvEng0Sem"));
    CHECK(has(inv, "kMmhubInvEng0Req"));
    CHECK(has(inv, "kMmhubInvEng0Ack"));
    CHECK(has(inv, "kMmhubInvReqBase | (1u << vmid)"));
    CHECK(has(inv, "vmidMask"));
    CHECK(!has(inv, "kMmhubInvEng16"));
    CHECK(!has(inv, "kMmhubL2Cntl"));
    CHECK(!has(inv, "kMmhubSysAperLow"));
    CHECK(!has(inv, "kMmhubMxL1TlbCntl"));
    CHECK(!has(inv, "kMmhubAgpBase"));
    // Stage 3C-2 Option 1 backing: high-UMA only with MC-identity VA (va = a.mcBase = fbMcBase + a.vramOffset),
    // fail-closed on PHXN_VCN_BO_F_NO_HIGH_UMA / SYS_PAGES fallback; quarantine never frees.
    const std::string mapFn = bodyOf(svc, "phx::Status PhxBringup::VcnHw::gpuVmMap(");
    CHECK(!mapFn.empty());
    CHECK(has(mapFn, "kVcnGpuVmUmaOwnerId"));
    CHECK(has(mapFn, "PHXN_VCN_BO_F_NO_HIGH_UMA"));
    CHECK(has(mapFn, "resolveHighUmaMcIdentityVa"));
    CHECK(has(mapFn, "a.mcBase"));
    CHECK(has(mapFn, "coherentPt_.mapLocal"));
    CHECK(!has(mapFn, "PHX_OS_MEM_SYS_PAGES"));
    CHECK(!has(mapFn, "coherentPt_.mapMem"));
    CHECK(!has(mapFn, "vaAlloc_.alloc"));
    const std::string freeFn = bodyOf(svc, "phx::Status PhxBringup::VcnHw::gpuVmFreeBacking(");
    CHECK(!freeFn.empty());
    CHECK(has(freeFn, "b->quarantined = true;"));
    CHECK(freeFn.find("if (quarantine)") < freeFn.find("d->uma_.free("));
    CHECK(!has(freeFn, "vaAlloc_.free"));
    // Stage 3C-2 observability: logTimeoutDiag latches snapshot and publishVcnProps exports phx-vcn-timeout-*.
    const std::string diagFn = bodyOf(svc, "void PhxBringup::VcnHw::logTimeoutDiag(");
    CHECK(!diagFn.empty());
    CHECK(has(diagFn, "timeoutDiag_.record("));
    const std::string pubFn = bodyOf(svc, "void PhxBringup::publishVcnProps(");
    CHECK(!pubFn.empty());
    CHECK(has(pubFn, "phx-vcn-timeout-seq"));
    CHECK(has(pubFn, "phx-vcn-timeout-rptr"));
    CHECK(has(pubFn, "phx-vcn-timeout-wptr"));
    CHECK(has(pubFn, "phx-vcn-timeout-status"));
    CHECK(has(pubFn, "phx-vcn-timeout-vcpu"));
    CHECK(has(pubFn, "phx-vcn-timeout-pwr"));
    CHECK(has(pubFn, "phx-vcn-timeout-mmhub-fault"));
    CHECK(has(pubFn, "phx-vcn-timeout-mmhub-addr"));

    const std::string cl = readAll(sourcePath("src/phxbringup/v2/PhxNativeClient.cpp"));
    CHECK(!cl.empty());
    CHECK(has(cl, "case PHXN_SEL_VCN_BO: return doVcnBo(a);"));
    CHECK(has(cl, "case PHXN_SEL_VCN_BO_IO: return doVcnBoIo(a);"));
    const std::string bo = bodyOf(cl, "IOReturn IOAccelPhxNativeClient::doVcnBo(");
    CHECK(!bo.empty());
    CHECK(has(bo, "owner_->vcnGpuVmEnabled()"));
    CHECK(has(bo, "kIOReturnUnsupported"));
    CHECK(has(bo, "boControl"));
    const std::string bio = bodyOf(cl, "IOReturn IOAccelPhxNativeClient::doVcnBoIo(");
    CHECK(!bio.empty());
    CHECK(has(bio, "owner_->vcnGpuVmEnabled()"));
    CHECK(has(bio, "table_.pinSys"));
    CHECK(has(bio, "boCopy"));
    CHECK(has(bio, "table_.unpin"));
    CHECK(has(cl, "PHXN_HELLO_F_VCN_GPUVMB"));
    CHECK(has(cl, "PHXN_VCN_CTX_F_GPUVM_BO"));
    CHECK(has(cl, "vcnGpuVmBo_"));
}

} // namespace

int main() {
    testGateFailClosed();
    testLifecycleCopySubmit();
    testQuotas();
    testFailureRollback();
    testNoHighUmaRefusedAndTimeoutLatch();
    testQuarantineDmaLive();
    testShellSourceContracts();
    printf("test_vcn_gpuvm: OK\n");
    return 0;
}
