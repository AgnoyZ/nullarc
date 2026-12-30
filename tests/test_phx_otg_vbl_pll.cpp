#include "phx_otg_vbl_pll.h"
#include "phx_dcn_cursor.h"
#include "phx_zc_async.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

static void testOtgVblPll() {
    using namespace phx::vblpll;

    assert(kRegOtgHTotal == 0x04feau);
    assert(kRegOtgVTotal == 0x04fefu);
    assert(kRegOtgVBlankStartEnd == 0x04ff6u);
    assert(kRegOtgControl == 0x05001u);
    assert(kRegOtgStatusPosition == 0x0500au);
    assert(kOtgStride == 0x00080u);

    // 3072x1920 @ 120 Hz: hTotal=3232, vTotal=2021, blankEnd=95, blankStart=2015, frameNs=8_333_333 ns
    Sample s{};
    s.otgControl = 0x00010201u;
    s.hTotalRaw  = 3232u - 1u;
    s.vTotalRaw  = 2021u - 1u;
    s.vBlankRaw  = (95u << 16) | 2015u;
    s.frameNs    = 8333333ull;

    // Halfway through active scanout (vPos = 1107, hPos = 0) -> ~half frame remaining until targetV = 107.
    s.positionRaw = (0u << 16) | 1107u;
    uint64_t delayNs = 0;
    assert(computeDelayNs(s, true, delayNs));
    // Remaining lines = (107 + 2021 - 1107) = 1021 lines out of 2021 (~4.21 ms)
    assert(delayNs > 4100000ull && delayNs < 4300000ull);

    // Periodic tick waking slightly early (2 lines before targetV = 105) must wrap to NEXT refresh (~1.00 frame),
    // never emitting a duplicate VBL interrupt 8 us later!
    s.positionRaw = (0u << 16) | 105u;
    assert(computeDelayNs(s, true, delayNs));
    assert(delayNs > 8300000ull && delayNs < 8350000ull);

    // Periodic tick right ON targetV (107) -> exactly 1 full frame (8_333_333 ns).
    s.positionRaw = (0u << 16) | 107u;
    assert(computeDelayNs(s, true, delayNs));
    assert(delayNs == 8333333ull);

    // Fail-closed guards on disabled OTG, MMIO 0xffffffff, out-of-range position, or invalid frameNs.
    Sample bad = s;
    bad.otgControl = 0u;
    assert(!computeDelayNs(bad, true, delayNs));
    bad = s; bad.positionRaw = UINT32_MAX;
    assert(!computeDelayNs(bad, true, delayNs));
    bad = s; bad.positionRaw = (0u << 16) | 2021u;
    assert(!computeDelayNs(bad, true, delayNs));
    bad = s; bad.frameNs = 0ull;
    assert(!computeDelayNs(bad, true, delayNs));
}

namespace {
struct FakeCallTok {
    void (*fn)(void *, void *);
    void *arg;
};
struct FakeAsyncCtx {
    uint64_t nowUs = 100000;
    uint64_t vblSeq = 10;
    int waits = 0;
    int lates = 0;
    std::vector<FakeCallTok *> calls;
    ~FakeAsyncCtx() { for (auto *t : calls) delete t; }
};
bool fakeEnabled(void *) { return true; }
bool fakeZcOn(void *) { return true; }
void fakeLock(void *) {}
void fakeUnlock(void *) {}
void fakeWake(void *, const void *) {}
uint64_t fakeNow(void *c) { return static_cast<FakeAsyncCtx *>(c)->nowUs; }
void fakeSleep(void *, const void *, uint64_t) {}
void *fakeAllocCall(void *c, void (*fn)(void *, void *), void *arg) {
    auto *ctx = static_cast<FakeAsyncCtx *>(c);
    auto *tok = new FakeCallTok{fn, arg};
    ctx->calls.push_back(tok);
    return tok;
}
void fakeEnterCall(void *, void *call) {
    auto *tok = static_cast<FakeCallTok *>(call);
    if (tok && tok->fn) tok->fn(tok->arg, nullptr);
}
void fakeRetain(void *, void *) {}
void fakeRelease(void *, void *) {}
unsigned fakeSurfId(void *, void *) { return 42u; }
bool fakeWaitReady(void *, unsigned) { return true; }
void fakeResolve(void *, void *, PhxZeroCopyFlipRequest *) {}
int fakeFlip(void *, void *, PhxZeroCopyFlipRequest *) { return 0; }
int fakeHome(void *, void *, unsigned) { return 1; }
bool fakeFront(void *, unsigned) { return true; }
void fakeProgrammed(void *, unsigned, uint64_t, uint64_t) {}
void fakeSignal(void *, void *) {}
void fakeDemote(void *) {}
void fakeCount(void *c, int counter, int64_t delta) {
    auto *ctx = static_cast<FakeAsyncCtx *>(c);
    if (counter == phx::zcasync::kCntVsyncWait) ctx->waits += (int)delta;
    if (counter == phx::zcasync::kCntVsyncLate) ctx->lates += (int)delta;
}
uint64_t fakeVblSeq(void *c) { return static_cast<FakeAsyncCtx *>(c)->vblSeq; }
}  // namespace

static void testAsyncFlipPendingHold() {
    FakeAsyncCtx ctx{};
    phx::zcasync::Host h{};
    h.ctx = &ctx;
    h.enabled = &fakeEnabled;
    h.zero_copy_on = &fakeZcOn;
    h.lock = &fakeLock;
    h.unlock = &fakeUnlock;
    h.wake = &fakeWake;
    h.now_us = &fakeNow;
    h.sleep_us = &fakeSleep;
    h.alloc_call = &fakeAllocCall;
    h.enter_call = &fakeEnterCall;
    h.retain_surface = &fakeRetain;
    h.release_surface = &fakeRelease;
    h.surface_id = &fakeSurfId;
    h.wait_ready = &fakeWaitReady;
    h.resolve_present = &fakeResolve;
    h.flip = &fakeFlip;
    h.home = &fakeHome;
    h.front = &fakeFront;
    h.programmed = &fakeProgrammed;
    h.signal = &fakeSignal;
    h.demote = &fakeDemote;
    h.count = &fakeCount;
    h.vbl_seq = &fakeVblSeq;

    phx::zcasync::Engine eng{};
    eng.init(h, 2);

    PhxZeroCopyFlipRequest req{};
    req.version = PHX_FB_ABI_ZEROCOPY_VERSION;
    req.width = 3072;
    req.height = 1920;
    req.pitch = 3072 * 4;
    int dummyPipe = 0, dummyFb = 0, dummySurf = 0;
    assert(eng.submit(0, &dummyPipe, &dummyFb, &dummySurf, req, 10000) == phx::zcasync::Engine::kStarted);

    // Same VBL seq (10): still waiting.
    assert(!eng.seq_advanced(0, 10));
    assert(eng.completion(0, true, true, 8333, 101000, 10, false) == phx::zcasync::Engine::kWaitTick);

    // VBL seq advanced to 11, but HUBP0 kFlipPending is STILL 1 (boundary race right after VUPDATE):
    // must hold one extra VBL tick instead of retiring early!
    assert(eng.seq_advanced(0, 11));
    assert(eng.completion(0, true, true, 8333, 102000, 11, true) == phx::zcasync::Engine::kWaitTick);

    // Still on seq 11 after re-latching: waits for seq 12.
    assert(!eng.seq_advanced(0, 11));
    assert(eng.completion(0, true, true, 8333, 103000, 11, false) == phx::zcasync::Engine::kWaitTick);

    // Next VBL (seq 12) with kFlipPending == 0: completes cleanly!
    assert(eng.seq_advanced(0, 12));
    assert(eng.completion(0, true, true, 8333, 109000, 12, false) == phx::zcasync::Engine::kComplete);
}

static void testExternalHiDpiCursorHelpers() {
    using namespace phx::dcncur;
    assert(kCnvcStride == 0x016bu);
    assert(kCursor1VramOffset == 0x00FE0000ull);

    // 3200x1800 backing onto 1920x1080 physical raster (0.6x scale)
    assert(mapCursorCoordToRaster(1600, 3200, 1920) == 960);
    assert(mapCursorCoordToRaster(-10, 3200, 1920) == -6);
    assert(scaledCursorDim(64, 3200, 1920) == 38u);
    assert(scaledCursorDim(128, 3840, 1920) == 64u);

    // Premultiplied-alpha bilinear downsample of a 4x4 half-opaque white + half-transparent cursor to 2x2:
    // RGB of semi-transparent edge must stay pure white (0xffffff), never darkened by transparent neighbors!
    const uint32_t src[16] = {
        0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u,
        0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u,
        0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
        0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    };
    std::vector<uint32_t> dst(64 * 2, 0xdeadbeefu);
    assert(rescaleAndRepackCursorImage32(src, 4, 4, dst.data(), 2, 2, 64, static_cast<uint32_t>(dst.size())));
    // Top-left pixel (0,0) is opaque white, padding cleared to 0, bottom-right is transparent 0.
    assert((dst[0] >> 24) >= 0xfeu && (dst[0] & 0x00ffffffu) == 0x00ffffffu);
    assert(dst[2] == 0u);
    assert(dst[64 + 1] == 0u);
}

int main() {
    testOtgVblPll();
    testAsyncFlipPendingHold();
    testExternalHiDpiCursorHelpers();
    std::printf("test_phx_otg_vbl_pll: PASS\n");
    return 0;
}
