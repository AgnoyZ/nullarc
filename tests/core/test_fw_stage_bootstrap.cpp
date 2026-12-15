// SPDX-License-Identifier: MIT
// test_fw_stage_bootstrap.cpp -- Item #77 Stage 2: bounded in-kernel PSP firmware staging (selector 129).
//
// Pins, against a recording mock of the hardware seam:
//   * the exact bringup5.sh sequence and the 17-entry firmware table (file offsets, FW types, fw_buf offsets,
//     sizes, TOC 2304 bytes, psp destroy -> create 0x1100000 -> raw TOC -> raw TMR, AUTOLOAD_RLC, SMU 3/2/0x16,
//     2 s settle);
//   * strict phase ordering, contiguous stage coverage, <= 4 KiB chunks and no overflow;
//   * geometry validation with ZERO seam callbacks on refusal;
//   * terminal Done/Failed latches: every later mutating op is refused with ZERO seam callbacks.
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "os_sim_harness.h"
#include "ip/fw_stage_bootstrap.h"

using namespace phx;
using namespace phx::test;

namespace {

enum CallKind {
    CallWrite = 1, CallDestroy, CallCreate, CallLoadToc, CallSetupTmr,
    CallLoadIpFw, CallAutoload, CallSmu, CallDelay
};

struct Call {
    CallKind kind;
    uint64_t a = 0, b = 0, c = 0;
    uint32_t len = 0;
    std::vector<uint8_t> data;
};

struct FakeIo final : public phx::ip::FwStageIo {
    std::vector<Call> calls;
    int failOnCall = -1;             // 1-based call number that fails; -1 never fails
    Status failStatus = Status::Faulted;

    Status enter(CallKind kind, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0,
                 uint32_t len = 0, const void *data = nullptr) {
        Call call;
        call.kind = kind;
        call.a = a; call.b = b; call.c = c; call.len = len;
        if (data && len) {
            const uint8_t *p = static_cast<const uint8_t *>(data);
            call.data.assign(p, p + len);
        }
        calls.push_back(std::move(call));
        if (failOnCall > 0 && static_cast<int>(calls.size()) == failOnCall) return failStatus;
        return Status::Ok;
    }

    Status writeFwBuf(uint32_t offset, const void *data, uint32_t len) override {
        return enter(CallWrite, offset, 0, 0, len, data);
    }
    Status pspDestroy() override { return enter(CallDestroy); }
    Status pspCreate(uint32_t ringSize) override { return enter(CallCreate, ringSize); }
    Status pspLoadToc(uint64_t tocMc, uint32_t size) override { return enter(CallLoadToc, tocMc, size); }
    Status pspSetupTmr(uint64_t tmrMc, uint32_t size, uint64_t tmrPa) override {
        return enter(CallSetupTmr, tmrMc, size, tmrPa);
    }
    Status pspLoadIpFw(uint32_t fwType, uint64_t mcAddr, uint32_t size) override {
        return enter(CallLoadIpFw, fwType, mcAddr, size);
    }
    Status pspAutoloadRlc() override { return enter(CallAutoload); }
    Status smuSend(uint32_t msg, uint32_t param) override { return enter(CallSmu, msg, param); }
    void delayMs(uint32_t ms) override { (void)enter(CallDelay, ms); }

    size_t count(CallKind k) const {
        size_t n = 0;
        for (const Call &c : calls) if (c.kind == k) n++;
        return n;
    }
};

struct EntrySpec {
    const char *file;
    uint32_t fileOffset, fwType, bufOffset, size;
};

// The 17 `L` lines of tools/phxctl/bringup5.sh, transcribed independently from the implementation.
const EntrySpec kExpected[phx::ip::kFwEntryCount] = {
    {"gc_11_0_1_pfp.bin",   256u,   2u,  0x000000u, 263168u},
    {"gc_11_0_1_me.bin",    256u,   1u,  0x100000u, 263168u},
    {"gc_11_0_1_mec.bin",   256u,   4u,  0x200000u, 267008u},
    {"sdma_6_0_1.bin",      256u,   71u, 0x380000u, 17408u},
    {"sdma_6_0_1.bin",      17664u, 72u, 0x3C0000u, 16896u},
    {"gc_11_0_1_mes_2.bin", 256u,   33u, 0x400000u, 135648u},
    {"gc_11_0_1_mes_2.bin", 135904u, 34u, 0x440000u, 131072u},
    {"gc_11_0_1_mes1.bin",  256u,   81u, 0x480000u, 104272u},
    {"gc_11_0_1_mes1.bin",  104528u, 82u, 0x4C0000u, 131072u},
    {"gc_11_0_1_imu.bin",   256u,   68u, 0x500000u, 66048u},
    {"gc_11_0_1_imu.bin",   66304u, 69u, 0x600000u, 66048u},
    {"gc_11_0_1_rlc.bin",   25344u, 20u, 0x700000u, 2560u},
    {"gc_11_0_1_rlc.bin",   27904u, 21u, 0x720000u, 21104u},
    {"gc_11_0_1_rlc.bin",   49008u, 26u, 0x800000u, 66048u},
    {"gc_11_0_1_rlc.bin",   115056u, 48u, 0x840000u, 33280u},
    {"gc_11_0_1_rlc.bin",   148336u, 25u, 0x880000u, 8704u},
    {"gc_11_0_1_rlc.bin",   256u,   8u,  0x300000u, 25088u},
};

phx::ip::FwStageGeometry liveGeometry() {
    phx::ip::FwStageGeometry live{};
    live.mcBase = 0x8000000000ull;
    live.fbPhys = 0x780000000ull;
    live.fbBytes = 0x100000000ull;
    live.apertureBytes = 0x10000000ull;
    return live;
}

void fillPattern(std::vector<uint8_t> &buf, uint32_t seed) {
    buf.resize(phx::ip::kFwTocBytes);
    for (uint32_t i = 0; i < buf.size(); i++) buf[i] = static_cast<uint8_t>((seed + i * 7u) & 0xffu);
}

Status stageBytes(FakeIo &io, phx::ip::FwStageBootstrap &m, uint32_t slot, const std::vector<uint8_t> &buf,
                  uint32_t chunk = 4096u) {
    (void)io;
    uint32_t off = 0;
    while (off < buf.size()) {
        uint32_t n = static_cast<uint32_t>(buf.size()) - off;
        if (n > chunk) n = chunk;
        const Status r = m.stageChunk(slot, off, buf.data() + off, n);
        if (r != Status::Ok) return r;
        off += n;
    }
    return Status::Ok;
}

// Independent copy of the TOC bytes staged at fw_buf offset 0, and one per-entry copy at its fixed bufOffset.
void testGeometryAndInit() {
    const phx::ip::FwStageGeometry g = phx::ip::FwStageBootstrap::derive(liveGeometry());
    CHECK_EQ(g.tocMc, 0x8004000000ull);
    CHECK_EQ(g.tmrMc, 0x8008000000ull);
    CHECK_EQ(g.tmrPa, 0x788000000ull);
    CHECK(phx::ip::FwStageBootstrap::geometryValid(g));

    phx::ip::FwStageGeometry b = g;
    b.mcBase = 0x800000000ull; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));
    b = g; b.fbPhys += 0x1000ull; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));
    b = g; b.fbBytes = 0x8000000ull; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));
    b = g; b.fbBytes = 0x0c000000ull; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));
    b = g; b.apertureBytes = 0x2000000ull; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));
    b = g; b.tocMc += 1; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));
    b = g; b.tmrMc += 1; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));
    b = g; b.tmrPa += 1; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));
    b = phx::ip::FwStageGeometry{}; CHECK(!phx::ip::FwStageBootstrap::geometryValid(b));

    FakeIo io;
    phx::ip::FwStageBootstrap m;
    CHECK(m.init(nullptr, phx::ip::FwStageBootstrap::derive(liveGeometry())) == Status::BadArgument);
    CHECK(!m.ready());
    CHECK(!m.geometryValid());
    phx::ip::FwStageGeometry badLive = liveGeometry();
    badLive.fbPhys += 1;
    CHECK(m.init(&io, badLive) == Status::Unsupported);
    CHECK(!m.ready());
    CHECK(!m.geometryValid());
    uint8_t byte = 0xAA;
    CHECK(m.stageChunk(0, 0, &byte, 1) == Status::Unsupported);
    CHECK(m.prelude() == Status::Unsupported);
    CHECK(m.loadEntry(0) == Status::Unsupported);
    CHECK(m.finalize() == Status::Unsupported);
    CHECK_EQ(io.calls.size(), 0u);
    CHECK(!m.latched());
}

void testTableAndEntryBounds() {
    // The fixed kernel table equals the independently transcribed bringup5.sh lines.
    for (uint32_t i = 0; i < phx::ip::kFwEntryCount; i++) {
        const phx::ip::FwEntry &e = phx::ip::FwStageBootstrap::entry(i);
        CHECK(std::strcmp(e.file, kExpected[i].file) == 0);
        CHECK_EQ(e.fileOffset, kExpected[i].fileOffset);
        CHECK_EQ(e.fwType, kExpected[i].fwType);
        CHECK_EQ(e.bufOffset, kExpected[i].bufOffset);
        CHECK_EQ(e.size, kExpected[i].size);
        CHECK(e.bufOffset + e.size <= phx::ip::kFwBufSize);
    }
    FakeIo io;
    phx::ip::FwStageBootstrap m;
    CHECK(m.init(&io, liveGeometry()) == Status::Ok);
    CHECK(m.ready());
    CHECK(m.geometryValid());
    CHECK(m.phase() == phx::ip::FwStagePhase::Idle);
    CHECK_EQ(m.loadedMask(), 0u);
    CHECK_EQ(m.tocStaged(), 0u);

    std::vector<uint8_t> toc;
    fillPattern(toc, 3u);
    // Invalid arguments and phase/order refusals must not reach the seam.
    CHECK(m.stageChunk(0, 0, nullptr, 1) == Status::BadArgument);
    CHECK(m.stageChunk(0, 0, toc.data(), 0) == Status::BadArgument);
    CHECK(m.stageChunk(0, 0, toc.data(), phx::ip::kFwChunkMax + 1u) == Status::BadArgument);
    CHECK(m.stageChunk(18, 0, toc.data(), 1) == Status::BadArgument);
    CHECK(m.stageChunk(0, 1, toc.data(), 1) == Status::BadArgument);                  // gap
    CHECK(m.stageChunk(0, 0, toc.data(), phx::ip::kFwTocBytes + 1u) == Status::BadArgument);
    CHECK(m.stageChunk(0, 0xFFFFFFFFu, toc.data(), 1) == Status::BadArgument);
    CHECK(m.stageChunk(1, 0, toc.data(), 1) == Status::NotReady);                     // TOC/prelude first
    CHECK(m.loadEntry(0) == Status::NotReady);                                        // prelude first
    CHECK(m.finalize() == Status::NotReady);
    CHECK_EQ(io.calls.size(), 0u);
    CHECK(!m.latched());

    // A partial TOC cannot prelude.
    CHECK(m.stageChunk(0, 0, toc.data(), 1024) == Status::Ok);
    CHECK_EQ(m.tocStaged(), 1024u);
    CHECK(m.stageChunk(0, 1024, toc.data() + 1024, 1024) == Status::Ok);
    CHECK_EQ(m.tocStaged(), 2048u);
    CHECK(m.prelude() == Status::NotReady);
    CHECK_EQ(io.calls.size(), 2u);
    CHECK(m.stageChunk(0, 2048, toc.data() + 2048, 256) == Status::Ok);
    CHECK_EQ(m.tocStaged(), phx::ip::kFwTocBytes);
    CHECK(m.stageChunk(0, 2304, toc.data(), 1) == Status::BadArgument);              // past the TOC
    CHECK_EQ(io.calls.size(), 3u);
}

void testPreludeAndStageOrder() {
    FakeIo io;
    phx::ip::FwStageBootstrap m;
    CHECK(m.init(&io, liveGeometry()) == Status::Ok);
    std::vector<uint8_t> toc;
    fillPattern(toc, 9u);
    CHECK(stageBytes(io, m, 0, toc, 4096u) == Status::Ok);
    CHECK_EQ(io.calls.size(), 1u);
    CHECK_EQ(io.calls[0].kind, CallWrite);
    CHECK_EQ(io.calls[0].a, 0u);
    CHECK_EQ(io.calls[0].len, phx::ip::kFwTocBytes);
    CHECK(io.calls[0].data == toc);

    // Entry staging before PRELUDE is refused with zero seam activity.
    const std::vector<uint8_t> small(16, 0x5A);
    CHECK(m.stageChunk(1, 0, small.data(), 16) == Status::NotReady);
    CHECK_EQ(io.calls.size(), 1u);

    CHECK(m.prelude() == Status::Ok);
    CHECK(m.phase() == phx::ip::FwStagePhase::TmrReady);
    CHECK_EQ(io.calls.size(), 5u);
    CHECK_EQ(io.calls[1].kind, CallDestroy);
    CHECK_EQ(io.calls[2].kind, CallCreate);
    CHECK_EQ(io.calls[2].a, phx::ip::kFwRingSize);
    CHECK_EQ(io.calls[3].kind, CallLoadToc);
    CHECK_EQ(io.calls[3].a, 0x8004000000ull);
    CHECK_EQ(io.calls[3].b, 2304u);
    CHECK_EQ(io.calls[4].kind, CallSetupTmr);
    CHECK_EQ(io.calls[4].a, 0x8008000000ull);
    CHECK_EQ(io.calls[4].b, 0x4000000u);
    CHECK_EQ(io.calls[4].c, 0x788000000ull);

    // After PRELUDE the TOC slot is closed and a second PRELUDE is refused without IO.
    CHECK(m.prelude() == Status::Busy);
    CHECK(m.stageChunk(0, 0, toc.data(), 1) == Status::BadArgument);
    CHECK_EQ(io.calls.size(), 5u);

    // Entry 0 bounds and contiguous coverage.
    const phx::ip::FwEntry &e = phx::ip::FwStageBootstrap::entry(0);
    std::vector<uint8_t> fw(e.size);
    for (uint32_t i = 0; i < e.size; i++) fw[i] = static_cast<uint8_t>((i * 13u + 1u) & 0xffu);
    CHECK(m.loadEntry(0) == Status::NotReady);                                       // nothing staged yet
    CHECK(m.loadEntry(17) == Status::BadArgument);
    CHECK(m.stageChunk(1, 1, fw.data(), 1) == Status::BadArgument);                  // gap
    CHECK(m.stageChunk(1, 0, fw.data(), phx::ip::kFwChunkMax + 1u) == Status::BadArgument);
    CHECK(m.stageChunk(1, 0, nullptr, 1) == Status::BadArgument);
    CHECK(m.stageChunk(1, 0xFFFFFFFFu, fw.data(), 1) == Status::BadArgument);
    CHECK(m.stageChunk(1, e.size, fw.data(), 1) == Status::BadArgument);             // overflow past entry
    CHECK(m.stageChunk(1, e.size - 1u, fw.data(), 2) == Status::BadArgument);        // len crosses end
    CHECK(m.stageChunk(1, 0, fw.data(), 4096u) == Status::Ok);
    CHECK(m.loadEntry(0) == Status::NotReady);                                       // partial entry
    CHECK(m.stageChunk(1, 0, fw.data(), 1) == Status::BadArgument);                  // overlap
    CHECK(m.stageChunk(1, 4097u, fw.data(), 1) == Status::BadArgument);              // gap
    uint32_t off = 4096u;
    while (off < e.size) {
        uint32_t n = e.size - off;
        if (n > 4096u) n = 4096u;
        CHECK(m.stageChunk(1, off, fw.data() + off, n) == Status::Ok);
        off += n;
    }
    CHECK_EQ(m.stagedBytes(1), e.size);
    const size_t beforeLoad = io.calls.size();
    CHECK(m.loadEntry(0) == Status::Ok);
    CHECK_EQ(m.loadedMask(), 1u);
    CHECK_EQ(m.loadedEntries(), 1u);
    CHECK_EQ(io.calls.size(), beforeLoad + 1u);
    const Call &load = io.calls.back();
    CHECK_EQ(load.kind, CallLoadIpFw);
    CHECK_EQ(load.a, e.fwType);
    CHECK_EQ(load.b, 0x8000000000ull + phx::ip::kFwBufOffset + e.bufOffset);
    CHECK_EQ(load.c, e.size);
    // Duplicate load and staging into an already-loaded entry are refused with zero IO.
    CHECK(m.loadEntry(0) == Status::Busy);
    CHECK(m.stageChunk(1, 0, fw.data(), 1) == Status::Busy);
    CHECK_EQ(io.calls.size(), beforeLoad + 1u);
    // FINALIZE before all 17 entries is refused with zero IO.
    CHECK(m.finalize() == Status::NotReady);
    CHECK_EQ(io.calls.size(), beforeLoad + 1u);
}

void testFullSequenceParity() {
    FakeIo io;
    phx::ip::FwStageBootstrap m;
    CHECK(m.init(&io, liveGeometry()) == Status::Ok);
    const phx::ip::FwStageGeometry g = phx::ip::FwStageBootstrap::derive(liveGeometry());

    std::vector<uint8_t> toc;
    fillPattern(toc, 17u);
    CHECK(stageBytes(io, m, 0, toc, 2304u) == Status::Ok);
    CHECK(m.prelude() == Status::Ok);

    // Reconstruct the fw_buf from the recorded writes: contiguous coverage per region, exact bytes, no overlaps.
    const uint32_t fwBufSize = static_cast<uint32_t>(phx::ip::kFwBufSize);
    std::vector<uint8_t> staged(fwBufSize, 0u);
    std::vector<uint8_t> covered(fwBufSize, 0u);
    for (const Call &c : io.calls) {
        if (c.kind != CallWrite) continue;
        CHECK(c.a + c.len <= fwBufSize);
        for (uint32_t i = 0; i < c.len; i++) {
            const uint32_t at = static_cast<uint32_t>(c.a) + i;
            CHECK_EQ(covered[at], 0u);      // no overlap across TOC and entries
            covered[at] = 1u;
            staged[at] = c.data[i];
        }
    }
    CHECK(std::memcmp(staged.data(), toc.data(), toc.size()) == 0);
    // Entry 0 (pfp) reuses fw_buf offset 0x0, overwriting the TOC region after pspLoadToc consumed it (as in
    // bringup5.sh); entry coverage is checked from here on.
    for (uint32_t i = 0; i < fwBufSize; i++) covered[i] = 0u;

    uint32_t expectedMask = 0u;
    for (uint32_t i = 0; i < phx::ip::kFwEntryCount; i++) {
        const phx::ip::FwEntry &e = phx::ip::FwStageBootstrap::entry(i);
        CHECK(std::strcmp(e.file, kExpected[i].file) == 0);
        CHECK_EQ(e.fileOffset, kExpected[i].fileOffset);
        CHECK_EQ(e.fwType, kExpected[i].fwType);
        CHECK_EQ(e.bufOffset, kExpected[i].bufOffset);
        CHECK_EQ(e.size, kExpected[i].size);
        std::vector<uint8_t> fw(e.size);
        for (uint32_t k = 0; k < e.size; k++) fw[k] = static_cast<uint8_t>((i * 31u + k * 5u + 7u) & 0xffu);
        // Stage with an irregular chunk size to exercise boundary arithmetic on every entry.
        const uint32_t chunk = 4096u - (i % 7u) * 13u;
        const size_t beforeStage = io.calls.size();
        CHECK(stageBytes(io, m, i + 1u, fw, chunk) == Status::Ok);
        // Verify every write in this entry landed at bufOffset + sequential offset with exact bytes.
        uint32_t expectOff = 0;
        for (size_t k = beforeStage; k < io.calls.size(); k++) {
            const Call &c = io.calls[k];
            CHECK_EQ(c.kind, CallWrite);
            CHECK_EQ(c.a, static_cast<uint64_t>(e.bufOffset) + expectOff);
            CHECK_EQ(c.len, c.data.size());
            CHECK(std::memcmp(fw.data() + expectOff, c.data.data(), c.len) == 0);
            for (uint32_t q = 0; q < c.len; q++) {
                const uint32_t at = static_cast<uint32_t>(c.a) + q;
                CHECK_EQ(covered[at], 0u);
                covered[at] = 1u;
                staged[at] = c.data[q];
            }
            expectOff += c.len;
        }
        CHECK_EQ(expectOff, e.size);
        CHECK(std::memcmp(staged.data() + e.bufOffset, fw.data(), e.size) == 0);
        CHECK_EQ(covered[e.bufOffset + e.size - 1u], 1u);
        CHECK_EQ(m.loadEntry(i), Status::Ok);
        expectedMask |= 1u << i;
        CHECK_EQ(m.loadedMask(), expectedMask);
        CHECK_EQ(m.loadedEntries(), i + 1u);
        const Call &load = io.calls.back();
        CHECK_EQ(load.kind, CallLoadIpFw);
        CHECK_EQ(load.a, e.fwType);
        CHECK_EQ(load.b, g.mcBase + phx::ip::kFwBufOffset + e.bufOffset);
        CHECK_EQ(load.c, e.size);
    }
    CHECK_EQ(m.loadedMask(), 0x1FFFFu);
    const size_t beforeFinal = io.calls.size();
    CHECK(m.finalize() == Status::Ok);
    CHECK(m.phase() == phx::ip::FwStagePhase::Done);
    CHECK(m.latched());
    CHECK_EQ(m.lastStep(), static_cast<uint32_t>(phx::ip::StepFinalize));
    CHECK(m.lastError() == Status::Ok);
    CHECK_EQ(io.calls.size(), beforeFinal + 5u);
    CHECK_EQ(io.calls[beforeFinal + 0].kind, CallAutoload);
    CHECK_EQ(io.calls[beforeFinal + 1].kind, CallSmu);
    CHECK_EQ(io.calls[beforeFinal + 1].a, 3u);
    CHECK_EQ(io.calls[beforeFinal + 1].b, 0u);
    CHECK_EQ(io.calls[beforeFinal + 2].kind, CallSmu);
    CHECK_EQ(io.calls[beforeFinal + 2].a, 2u);
    CHECK_EQ(io.calls[beforeFinal + 2].b, 0u);
    CHECK_EQ(io.calls[beforeFinal + 3].kind, CallSmu);
    CHECK_EQ(io.calls[beforeFinal + 3].a, 0x16u);
    CHECK_EQ(io.calls[beforeFinal + 3].b, 1u);
    CHECK_EQ(io.calls[beforeFinal + 4].kind, CallDelay);
    CHECK_EQ(io.calls[beforeFinal + 4].a, 2000u);

    // Terminal Done latch: every mutating op refused with ZERO seam callbacks.
    const size_t doneCalls = io.calls.size();
    uint8_t b = 0;
    CHECK(m.stageChunk(0, 0, &b, 1) == Status::Busy);
    CHECK(m.stageChunk(1, 0, &b, 1) == Status::Busy);
    CHECK(m.prelude() == Status::Busy);
    CHECK(m.loadEntry(0) == Status::Busy);
    CHECK(m.loadEntry(16) == Status::Busy);
    CHECK(m.finalize() == Status::Busy);
    CHECK_EQ(io.calls.size(), doneCalls);
}

void testFailLatchAtEachStep() {
    // Write failure while staging the TOC.
    {
        FakeIo io;
        io.failOnCall = 1;
        io.failStatus = Status::Faulted;
        phx::ip::FwStageBootstrap m;
        CHECK(m.init(&io, liveGeometry()) == Status::Ok);
        std::vector<uint8_t> toc;
        fillPattern(toc, 1u);
        CHECK(m.stageChunk(0, 0, toc.data(), 16) == Status::Faulted);
        CHECK(m.phase() == phx::ip::FwStagePhase::Failed);
        CHECK(m.latched());
        CHECK_EQ(m.lastStep(), static_cast<uint32_t>(phx::ip::StepStageToc));
        CHECK(m.lastError() == Status::Faulted);
        CHECK_EQ(m.tocStaged(), 0u);
        const size_t n = io.calls.size();
        CHECK(m.stageChunk(0, 0, toc.data(), 16) == Status::Busy);
        CHECK(m.prelude() == Status::Busy);
        CHECK(m.loadEntry(0) == Status::Busy);
        CHECK(m.finalize() == Status::Busy);
        CHECK_EQ(io.calls.size(), n);
    }
    // TMR setup failure inside PRELUDE: destroy/create/TOC ran, TMR failed, nothing after.
    {
        FakeIo io;
        io.failOnCall = 4;   // write, destroy, create, TOC, TMR -> call 5? calls: 1 write, 2 destroy,
                             // 3 create, 4 toc, 5 tmr. Fail TMR.
        io.failOnCall = 5;
        io.failStatus = Status::Timeout;
        phx::ip::FwStageBootstrap m;
        CHECK(m.init(&io, liveGeometry()) == Status::Ok);
        std::vector<uint8_t> toc;
        fillPattern(toc, 2u);
        CHECK(stageBytes(io, m, 0, toc) == Status::Ok);
        CHECK(m.prelude() == Status::Timeout);
        CHECK(m.phase() == phx::ip::FwStagePhase::Failed);
        CHECK(m.latched());
        CHECK_EQ(m.lastStep(), static_cast<uint32_t>(phx::ip::StepPrelude));
        CHECK(m.lastError() == Status::Timeout);
        const size_t n = io.calls.size();
        CHECK_EQ(n, 5u);
        CHECK_EQ(io.calls[3].kind, CallLoadToc);
        CHECK_EQ(io.calls[4].kind, CallSetupTmr);
        CHECK(m.stageChunk(0, 0, toc.data(), 1) == Status::Busy);
        CHECK(m.stageChunk(1, 0, toc.data(), 1) == Status::Busy);
        CHECK(m.prelude() == Status::Busy);
        CHECK(m.loadEntry(0) == Status::Busy);
        CHECK(m.finalize() == Status::Busy);
        CHECK_EQ(io.calls.size(), n);
    }
    // LOAD_IP_FW failure on the first entry.
    {
        FakeIo io;
        phx::ip::FwStageBootstrap m;
        CHECK(m.init(&io, liveGeometry()) == Status::Ok);
        std::vector<uint8_t> toc;
        fillPattern(toc, 4u);
        CHECK(stageBytes(io, m, 0, toc) == Status::Ok);
        CHECK(m.prelude() == Status::Ok);
        const phx::ip::FwEntry &e = phx::ip::FwStageBootstrap::entry(0);
        std::vector<uint8_t> fw(e.size, 0x33);
        CHECK(e.size > 8192u);
        CHECK(stageBytes(io, m, 1, fw, 4096u) == Status::Ok);
        io.failStatus = Status::Faulted;
        // The very next call is LOAD_IP_FW; fail it.
        io.failOnCall = static_cast<int>(io.calls.size()) + 1;
        CHECK(m.loadEntry(0) == Status::Faulted);
        CHECK(m.phase() == phx::ip::FwStagePhase::Failed);
        CHECK_EQ(m.loadedMask(), 0u);
        CHECK_EQ(m.lastStep(), static_cast<uint32_t>(phx::ip::StepLoadEntry));
        const size_t n = io.calls.size();
        CHECK(m.loadEntry(0) == Status::Busy);
        CHECK(m.finalize() == Status::Busy);
        CHECK_EQ(io.calls.size(), n);
    }
    // SMU failure in FINALIZE: AUTOLOAD and SMU 0x3/0 ran; 0x2 failed; delayMs never called.
    {
        FakeIo io;
        phx::ip::FwStageBootstrap m;
        CHECK(m.init(&io, liveGeometry()) == Status::Ok);
        std::vector<uint8_t> toc;
        fillPattern(toc, 5u);
        CHECK(stageBytes(io, m, 0, toc) == Status::Ok);
        CHECK(m.prelude() == Status::Ok);
        for (uint32_t i = 0; i < phx::ip::kFwEntryCount; i++) {
            const phx::ip::FwEntry &e = phx::ip::FwStageBootstrap::entry(i);
            std::vector<uint8_t> fw(e.size, static_cast<uint8_t>(i));
            CHECK(stageBytes(io, m, i + 1u, fw, 4096u) == Status::Ok);
            CHECK(m.loadEntry(i) == Status::Ok);
        }
        const size_t beforeFinal = io.calls.size();
        io.failOnCall = static_cast<int>(beforeFinal) + 3;   // autoload +1, SMU 3 +2, SMU 2 +3
        io.failStatus = Status::Faulted;
        CHECK(m.finalize() == Status::Faulted);
        CHECK(m.phase() == phx::ip::FwStagePhase::Failed);
        CHECK(m.latched());
        CHECK_EQ(m.lastStep(), static_cast<uint32_t>(phx::ip::StepFinalize));
        CHECK_EQ(io.calls.size(), beforeFinal + 3u);
        CHECK_EQ(io.calls[beforeFinal + 0].kind, CallAutoload);
        CHECK_EQ(io.calls[beforeFinal + 1].a, 3u);
        CHECK_EQ(io.calls[beforeFinal + 2].a, 2u);
        CHECK_EQ(io.count(CallDelay), 0u);
        const size_t n = io.calls.size();
        CHECK(m.finalize() == Status::Busy);
        CHECK(m.prelude() == Status::Busy);
        CHECK(m.loadEntry(0) == Status::Busy);
        CHECK_EQ(io.calls.size(), n);
        // The full mask was reached, but Failure is terminal: the status getters still report it.
        CHECK_EQ(m.loadedMask(), 0x1FFFFu);
    }
}

} // namespace

int main() {
    testGeometryAndInit();
    testTableAndEntryBounds();
    testPreludeAndStageOrder();
    testFullSequenceParity();
    testFailLatchAtEachStep();
    std::printf("test_fw_stage_bootstrap: OK\n");
    return 0;
}
