// SPDX-License-Identifier: MIT
// test_surface_ready.cpp — Phase B (async presentation fence) offline regression, ASan + UBSan.
//
// The chain under test, with the GPU modelled by a fake retire source and the clock by the sim:
//     arm(seq) -> GPU retires seq -> Ready -> composited -> presented -> retire
// The properties pinned here are the ones a "pending table" gets wrong:
//   * Ready requires the GPU to have retired THIS seq in THIS scheduler generation; a late retirement of an
//     older writer never promotes or clears a newer writer;
//   * a full queue refuses (Busy) instead of evicting a live version; the consumer keeps the newest consumable
//     frame while a newer one is still Producing;
//   * timeout/cancel fail the version and never report it ready;
//   * generation change (reset / sleep) fails everything short of Presented and keeps the last on-screen frame;
//   * composited/present are ordered per (surface, plane); a late present of an older version is refused;
//   * wait() is bounded, sleeps between checks, and returns Timeout / Faulted / StaleHandle precisely.
#include "os_sim_harness.h"

#include "sched/surface_ready.h"

using namespace phx;
using namespace phx::test;

namespace {

constexpr uint64_t kMs = 1000000ull;

// The scheduler view: `retiredSeq` is moved by hand; `autoSeq` retires on its own once the sim clock reaches
// `autoAtNs`, which is how the blocking wait() can observe a retirement happen without threads.
struct FakeRetire : sched::SurfaceRetire {
    phx_os_ctx *os = nullptr;
    uint64_t retiredSeq = 0;
    uint64_t autoSeq = 0;
    uint64_t autoAtNs = ~0ull;
    uint32_t gen = 1;

    uint64_t retired() const override {
        if (autoAtNs != ~0ull && phx_os_time_ns(os) >= autoAtNs) return autoSeq;
        return retiredSeq;
    }
    uint32_t generation() const override { return gen; }
};

phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{};
    info.vendor = 0x1002;
    info.device = 0x1900;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg);
    return os;
}

void testBasicChain() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    CHECK(sr.arm(1, 0, 5, 7, 0) == Status::Ok);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::Ok);
    CHECK(st == sched::SurfState::Producing);
    CHECK(!sr.newest(1, 0, sched::SurfState::Ready, nullptr, nullptr));
    CHECK(sr.composited(1, 0, 5, 0) == Status::NotReady);   // not consumable yet
    CHECK(sr.present(1, 0, 5, 0) == Status::NotReady);

    r.retiredSeq = 5;
    sr.advance(0);
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::Ok && st == sched::SurfState::Ready);
    uint64_t seqOut = 0;
    CHECK(sr.newest(1, 0, sched::SurfState::Ready, &seqOut, &st));
    CHECK_EQ(seqOut, 5ull);
    CHECK(st == sched::SurfState::Ready);

    CHECK(sr.present(1, 0, 5, 0) == Status::NotReady);      // present needs the composite first
    CHECK(sr.composited(1, 0, 5, 0) == Status::Ok);
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::Ok && st == sched::SurfState::Composited);
    CHECK(sr.present(1, 0, 5, 0) == Status::Ok);
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::Ok && st == sched::SurfState::Presented);

    CHECK(sr.retire(1, 0, 5) == Status::Ok);                // fully consumed
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::StaleHandle);
    CHECK_EQ(sr.stats().used, 0u);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testArmSemantics() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // arming after the submission already retired is consumable at once
    r.retiredSeq = 10;
    CHECK(sr.arm(2, 0, 10, 7, 0) == Status::Ok);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(2, 0, 10, &st) == Status::Ok && st == sched::SurfState::Ready);

    // an exact duplicate arm is idempotent (one record)
    CHECK(sr.arm(2, 0, 10, 7, 0) == Status::Ok);
    CHECK_EQ(sr.stats().used, 1u);

    // an older seq for the same key is stale, never a second writer
    CHECK(sr.arm(2, 0, 9, 7, 0) == Status::StaleHandle);
    CHECK(sr.stats().refusedStale >= 1);

    // a different plane is a different key
    CHECK(sr.arm(2, 1, 1, 7, 0) == Status::Ok);

    // invalid arguments
    CHECK(sr.arm(0, 0, 11, 7, 0) == Status::BadArgument);
    CHECK(sr.arm(2, 0, 0, 7, 0) == Status::BadArgument);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testNewestWriterWins() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // two writes in flight on one surface: an early retirement of the first is not the newest frame
    CHECK(sr.arm(4, 0, 10, 1, 0) == Status::Ok);
    CHECK(sr.arm(4, 0, 11, 1, 0) == Status::Ok);
    r.retiredSeq = 10;
    sr.advance(0);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(4, 0, 10, &st) == Status::Ok && st == sched::SurfState::Ready);
    CHECK(sr.stateOf(4, 0, 11, &st) == Status::Ok && st == sched::SurfState::Producing);

    CHECK(sr.composited(4, 0, 10, 0) == Status::Ok);
    uint64_t seqOut = 0;
    CHECK(sr.newest(4, 0, sched::SurfState::Ready, &seqOut, &st));
    CHECK_EQ(seqOut, 10ull);

    // the late writer retires and is consumed; the older composited version is untouched by it
    r.retiredSeq = 11;
    sr.advance(0);
    CHECK(sr.stateOf(4, 0, 11, &st) == Status::Ok && st == sched::SurfState::Ready);
    CHECK(sr.composited(4, 0, 11, 0) == Status::Ok);
    CHECK(sr.present(4, 0, 11, 0) == Status::Ok);
    CHECK(sr.newest(4, 0, sched::SurfState::Ready, &seqOut, &st));
    CHECK_EQ(seqOut, 11ull);
    CHECK(st == sched::SurfState::Presented);

    // a present of the older version after the newer one reached the display is refused
    CHECK(sr.present(4, 0, 10, 0) == Status::BadArgument);
    // ... and a late composite of an older version too
    CHECK(sr.composited(4, 0, 10, 0) == Status::NotReady);   // it is no longer Ready

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testFullQueue() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // bounded per (surface, plane): four in flight, the fifth is refused, never evicts a live version
    for (uint64_t s = 1; s <= sched::kSrMaxPendingPerSurface; s++)
        CHECK(sr.arm(9, 0, s, 1, 0) == Status::Ok);
    CHECK(sr.arm(9, 0, 5, 1, 0) == Status::Busy);
    CHECK(sr.stats().refusedBusy >= 1);
    CHECK(sr.stats().producing == sched::kSrMaxPendingPerSurface);

    // the global table is bounded too: 64 distinct versions, the next one is Busy
    sched::SurfaceReady sr2;
    CHECK(sr2.init(os, nullptr, &r, 100 * kMs) == Status::Ok);
    for (uint32_t i = 0; i < sched::kSrSlots; i++)
        CHECK(sr2.arm(1000 + i, 0, 1, 1, 0) == Status::Ok);
    CHECK(sr2.arm(9999, 0, 1, 1, 0) == Status::Busy);
    CHECK_EQ(sr2.stats().used, sched::kSrSlots);

    // freeing a dead record makes room again (an evictable Failed slot)
    CHECK(sr2.cancel(1000, 0, 1) == Status::Ok);
    CHECK(sr2.arm(9999, 0, 1, 1, 0) == Status::Ok);
    CHECK_EQ(sr2.stats().evicted, 1u);

    sr.destroy(); sr2.destroy();
    phx_os_ctx_destroy(os);
}

void testTimeoutNeverReady() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    CHECK(sr.arm(3, 0, 9, 1, 0) == Status::Ok);
    sr.advance(99 * kMs);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(3, 0, 9, &st) == Status::Ok && st == sched::SurfState::Producing);
    sr.advance(100 * kMs);
    CHECK(sr.stateOf(3, 0, 9, &st) == Status::Ok && st == sched::SurfState::Failed);
    CHECK_EQ(sr.stats().timeouts, 1u);
    CHECK(!sr.newest(3, 0, sched::SurfState::Ready, nullptr, nullptr));
    CHECK(sr.composited(3, 0, 9, 0) == Status::Faulted);
    CHECK(sr.present(3, 0, 9, 0) == Status::Faulted);
    CHECK(sr.wait(3, 0, 9, 0) == Status::Faulted);           // a dead version is not a timeout

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testCancelAndKeepLastFrame() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // one frame is on screen
    CHECK(sr.arm(5, 0, 1, 1, 0) == Status::Ok);
    r.retiredSeq = 1;
    sr.advance(0);
    CHECK(sr.composited(5, 0, 1, 0) == Status::Ok);
    CHECK(sr.present(5, 0, 1, 0) == Status::Ok);

    // a newer frame is cancelled before it is consumable; the presented frame is still the newest consumable
    CHECK(sr.arm(5, 0, 2, 1, 0) == Status::Ok);
    CHECK(sr.cancel(5, 0, 2) == Status::Ok);
    CHECK_EQ(sr.stats().cancels, 1u);
    uint64_t seqOut = 0;
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.newest(5, 0, sched::SurfState::Presented, &seqOut, &st));
    CHECK_EQ(seqOut, 1ull);

    // cancel is idempotent on an already-failed version; a presented version is not cancellable
    CHECK(sr.cancel(5, 0, 2) == Status::Ok);
    CHECK_EQ(sr.stats().cancels, 1u);
    CHECK(sr.cancel(5, 0, 1) == Status::BadArgument);
    CHECK(sr.stateOf(5, 0, 1, &st) == Status::Ok && st == sched::SurfState::Presented);

    // a live version cannot be retired out from under the pipeline; a failed one can
    CHECK(sr.retire(5, 0, 1) == Status::Ok);
    CHECK(sr.retire(5, 0, 2) == Status::Ok);
    CHECK(sr.arm(5, 0, 3, 1, 0) == Status::Ok);
    CHECK(sr.retire(5, 0, 3) == Status::BadArgument);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testGenerationReset() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // an on-screen frame and one in flight
    CHECK(sr.arm(6, 0, 1, 1, 0) == Status::Ok);
    r.retiredSeq = 1;
    sr.advance(0);
    CHECK(sr.composited(6, 0, 1, 0) == Status::Ok);
    CHECK(sr.present(6, 0, 1, 0) == Status::Ok);
    CHECK(sr.arm(6, 0, 2, 1, 0) == Status::Ok);

    // the GPU reset: nothing short of Presented survives, and the last frame stays on screen
    r.gen = 2;
    sr.advance(0);
    CHECK_EQ(sr.stats().resets, 1u);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(6, 0, 1, &st) == Status::Ok && st == sched::SurfState::Presented);
    CHECK(sr.stateOf(6, 0, 2, &st) == Status::Ok && st == sched::SurfState::Failed);
    uint64_t seqOut = 0;
    CHECK(sr.newest(6, 0, sched::SurfState::Ready, &seqOut, &st));
    CHECK_EQ(seqOut, 1ull);

    // a generation mismatch at arm time also fails the new version, not silently retires it
    CHECK(sr.arm(6, 0, 3, 1, 0) == Status::Ok);   // arm captures gen 2
    CHECK(sr.stateOf(6, 0, 3, &st) == Status::Ok && st == sched::SurfState::Producing);
    r.gen = 3;
    CHECK(sr.reset(3) == Status::Ok);
    CHECK(sr.stateOf(6, 0, 3, &st) == Status::Ok && st == sched::SurfState::Failed);
    CHECK_EQ(sr.stats().resets, 2u);
    CHECK(sr.reset(3) == Status::Ok);             // the same generation again is a no-op
    CHECK_EQ(sr.stats().resets, 2u);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testWait() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 200 * kMs) == Status::Ok);

    // a poll (timeout 0) of a still-producing version is Timeout, not Ready
    CHECK(sr.arm(7, 0, 1, 1, phx_os_time_ns(os)) == Status::Ok);
    CHECK(sr.wait(7, 0, 1, 0) == Status::Timeout);
    CHECK(sr.wait(7, 0, 42, 0) == Status::StaleHandle);      // unknown version

    // ... and it is still producing (a poll did not age it out)
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(7, 0, 1, &st) == Status::Ok && st == sched::SurfState::Producing);

    // a version whose retirement arrives during the wait is Ready, and the wait returns without busy polling
    CHECK(sr.arm(8, 0, 1, 1, phx_os_time_ns(os)) == Status::Ok);
    r.autoSeq = 1;
    r.autoAtNs = phx_os_time_ns(os) + 1000;                 // 1 us from now
    const uint64_t t0 = phx_os_time_ns(os);
    CHECK(sr.wait(8, 0, 1, 5 * kMs) == Status::Ok);
    const uint64_t elapsed = phx_os_time_ns(os) - t0;
    CHECK(elapsed >= 1000);                                 // it actually slept at least once
    CHECK(elapsed < 5 * kMs);
    CHECK(sr.stateOf(8, 0, 1, &st) == Status::Ok && st == sched::SurfState::Ready);

    // a wait that never sees the retirement is bounded and does not fail the version early
    r.autoAtNs = ~0ull;
    CHECK(sr.arm(8, 1, 1, 1, phx_os_time_ns(os)) == Status::Ok);
    CHECK(sr.wait(8, 1, 1, 200 * 1000ull) == Status::Timeout);
    CHECK(sr.stateOf(8, 1, 1, &st) == Status::Ok && st == sched::SurfState::Producing);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

} // namespace

int main() {
    testBasicChain();
    testArmSemantics();
    testNewestWriterWins();
    testFullQueue();
    testTimeoutNeverReady();
    testCancelAndKeepLastFrame();
    testGenerationReset();
    testWait();
    printf("test_surface_ready: OK\n");
    return 0;
}
