// SPDX-License-Identifier: MIT
// test_surface_ready.cpp — Phase B (async presentation fence) offline regression, ASan + UBSan.
//
// The chain under test, with the GPU modelled by a fake scheduler and the clock by the sim:
//     arm(ticket) -> scheduler result Ok -> Ready -> composited -> latch-confirmed present -> recycle
// The properties pinned here are the ones a "pending table" gets wrong:
//   * Ready requires the SCHEDULER'S RESULT for THIS ticket (seq + generation), not a retirement watermark: a
//     lost ticket sitting below retired() never becomes Ready, and a late completion of an older writer never
//     promotes or clears a newer writer;
//   * an arm binds the ticket generation and the registry backing generation; a pre-reset ticket, a different
//     ticket generation, a faulted ticket or a different backing on a duplicate arm is refused;
//   * a full queue refuses (Busy) instead of evicting a live version; the consumer keeps the newest consumable
//     frame while a newer one is still Producing;
//   * timeout/cancel fail the version and never report it ready; only the producer may cancel;
//   * generation change (reset / sleep) fails everything short of Presented and keeps the last on-screen frame;
//   * composited/present are ordered per (surface, plane); a present without latch evidence, or of an older
//     version after a newer composite, is refused;
//   * a successful present recycles older/dead records, so a sustained stream cannot exhaust the 64 slots;
//   * wait() is bounded, sleeps between checks, and returns Timeout / Faulted / StaleHandle precisely.
#include "os_sim_harness.h"
#include "phx_sched.h"
#include "sched_fixture.h"

#include "sched/surface_ready.h"

using namespace phx;
using namespace phx::test;

namespace {

constexpr uint64_t kMs = 1000000ull;
constexpr uint32_t kRef = 0x00000123u;   // a plausible SharedRef.raw (slot 0x23, generation 1)

// The scheduler view. `retiredSeq` is the current generation's watermark; `faultLo..faultHi` are tickets the
// scheduler says were lost even though the watermark may have moved past them (the case a watermark-only fence
// gets wrong). A ticket from another generation is never Ok. `autoSeq` retires at `autoAtNs` on the sim clock so
// the blocking wait() can observe completion without threads.
struct FakeRetire : sched::SurfaceRetire {
    phx_os_ctx *os = nullptr;
    uint64_t retiredSeq = 0;
    uint64_t autoSeq = 0;
    uint64_t autoAtNs = ~0ull;
    uint64_t faultLo = 0, faultHi = 0;
    uint32_t gen = 1;
    mutable uint32_t results = 0;

    uint64_t retiredNow() const {
        if (autoAtNs != ~0ull && phx_os_time_ns(os) >= autoAtNs) return autoSeq;
        return retiredSeq;
    }
    uint32_t generation() const override { return gen; }
    Status result(uint64_t seq, uint32_t g) const override {
        results++;
        if (g != gen) return Status::StaleHandle;
        if (faultLo && seq >= faultLo && seq <= faultHi) return Status::Faulted;
        return retiredNow() >= seq ? Status::Ok : Status::Busy;
    }
};

// The production adapter over the REAL Scheduler (the same shape as PhxBringupService's SurfaceRetire):
// generation() reads the live atomic and result() asks resultLockFree for the exact ticket. This is what makes
// the startup generation-0 case a real path rather than a fake's convention.
struct RealRetire : sched::SurfaceRetire {
    sched::Scheduler *s = nullptr;
    explicit RealRetire(sched::Scheduler *sched) : s(sched) {}
    uint32_t generation() const override { return __atomic_load_n(&s->generation, __ATOMIC_ACQUIRE); }
    Status result(uint64_t seq, uint32_t g) const override {
        sched::Ticket t{};
        t.seq = seq;
        t.generation = g;
        return s->resultLockFree(t);
    }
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

// The common arm: a real ticket under the fake's current generation, producer 7, backing kRef.
Status armAt(sched::SurfaceReady &sr, uint32_t id, uint32_t plane, uint64_t seq, uint32_t gen) {
    return sr.arm(id, plane, seq, 7, kRef, gen, 0);
}

void testBasicChain() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    CHECK(armAt(sr, 1, 0, 5, 1) == Status::Ok);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::Ok);
    CHECK(st == sched::SurfState::Producing);
    CHECK(!sr.newest(1, 0, sched::SurfState::Ready, nullptr, nullptr));
    CHECK(sr.composited(1, 0, 5, 7, 0) == Status::NotReady);                 // not consumable yet
    CHECK(sr.presentLatched(1, 0, 5, 0, 1, 0) == Status::NotReady);

    r.retiredSeq = 5;
    sr.advance(0);
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::Ok && st == sched::SurfState::Ready);
    uint64_t seqOut = 0;
    CHECK(sr.newest(1, 0, sched::SurfState::Ready, &seqOut, &st));
    CHECK_EQ(seqOut, 5ull);
    CHECK(st == sched::SurfState::Ready);

    CHECK(sr.presentLatched(1, 0, 5, 0, 1, 0) == Status::NotReady);      // present needs the composite first
    CHECK(sr.composited(1, 0, 5, 7, 0) == Status::Ok);
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::Ok && st == sched::SurfState::Composited);
    CHECK(sr.presentLatched(1, 0, 5, 0, 1, 0) == Status::Ok);
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::Ok && st == sched::SurfState::Presented);

    CHECK(sr.retire(1, 0, 5) == Status::Ok);                              // fully consumed
    CHECK(sr.stateOf(1, 0, 5, &st) == Status::StaleHandle);
    CHECK_EQ(sr.stats().used, 0u);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

// The #30 live failure: Scheduler::init() starts at generation 0, submit() puts that 0 into a real Ticket, and
// arm() used to reject ticketGeneration == 0 before ever consulting the scheduler. This test drives the REAL
// Scheduler over the fake GPU so the startup generation-0 ticket is minted by production code, then checks that
// it arms, becomes Ready only after the scheduler retires it, composites, and that the surrounding exactness
// checks still hold (wrong generation/backing/producer, pre-reset ticket after the first soft reset).
void testStartupGenerationZeroRealScheduler() {
    phx_os_ctx *os = makeOs();
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    SchedFixture f;
    f.init(os);
    f.giveSpace(1);
    RealRetire r{&f.s};
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // Production startup state: no soft reset has happened, so the live generation and the ticket's are both 0.
    CHECK_EQ(r.generation(), 0u);
    const sched::Ticket t = f.submit(1, false, 1, 7);
    CHECK_EQ(t.seq, 1ull);
    CHECK_EQ(t.generation, 0u);
    CHECK(sr.arm(50, 0, t.seq, 7, kRef, t.generation, 0) == Status::Ok);

    // An incomplete real ticket is Producing, never Ready, and cannot be consumed yet.
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(50, 0, t.seq, &st) == Status::Ok && st == sched::SurfState::Producing);
    CHECK(sr.composited(50, 0, t.seq, 7, 0) == Status::NotReady);

    // The same ticket with a generation the scheduler is not in is refused as a mismatch (not accepted by kind).
    CHECK(sr.arm(50, 0, t.seq, 7, kRef, 1, 0) == Status::BadArgument);       // duplicate, different ticket generation
    CHECK(sr.arm(50, 1, t.seq, 7, kRef, 1, 0) == Status::StaleHandle);       // another key, wrong generation
    CHECK(sr.arm(50, 1, t.seq, 0, kRef, 0, 0) == Status::BadArgument);       // unauthorized producer id

    // The fake GPU really retires the submission, and the scheduler's own result makes the version Ready.
    f.finish(0, t.seq);
    f.retire();
    sr.advance(0);
    CHECK(sr.stateOf(50, 0, t.seq, &st) == Status::Ok && st == sched::SurfState::Ready);
    CHECK(sr.stateChecked(50, 0, t.seq, kRef, &st) == Status::Ok && st == sched::SurfState::Ready);
    CHECK(sr.stateChecked(50, 0, t.seq, kRef + 1, &st) == Status::StaleHandle);

    // Only the version's own producer may consume it; then READY/COMPOSITE report the exact state.
    CHECK(sr.composited(50, 0, t.seq, 8, 0) == Status::BadArgument);
    CHECK(sr.composited(50, 0, t.seq, 7, 0) == Status::Ok);
    CHECK(sr.stateOf(50, 0, t.seq, &st) == Status::Ok && st == sched::SurfState::Composited);

    // A generation-0 ticket minted BEFORE the first soft reset must not arm after it: the live generation moved
    // to 1, so the ticket's generation is stale even though 0 was valid at startup.
    const sched::Ticket pre = f.submit(1, false, 1, 7);
    CHECK_EQ(pre.generation, 0u);
    CHECK_EQ(f.s.softReset(), Status::Ok);
    CHECK_EQ(r.generation(), 1u);
    CHECK(sr.arm(51, 0, pre.seq, 7, kRef, pre.generation, 0) == Status::StaleHandle);
    CHECK(sr.stateOf(51, 0, pre.seq, &st) == Status::StaleHandle);

    // A post-reset ticket (generation 1) is accepted on the same real scheduler.
    const sched::Ticket post = f.submit(1, false, 1, 7);
    CHECK_EQ(post.generation, 1u);
    CHECK(sr.arm(51, 0, post.seq, 7, kRef, post.generation, 0) == Status::Ok);
    CHECK(sr.stateOf(51, 0, post.seq, &st) == Status::Ok && st == sched::SurfState::Producing);

    sr.destroy();
    f.teardown();
    phx_os_ctx_destroy(os);
}

void testArmSemantics() {    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // arming after the submission already retired is consumable at once
    r.retiredSeq = 10;
    CHECK(armAt(sr, 2, 0, 10, 1) == Status::Ok);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(2, 0, 10, &st) == Status::Ok && st == sched::SurfState::Ready);

    // an exact duplicate arm is idempotent (one record) ...
    CHECK(armAt(sr, 2, 0, 10, 1) == Status::Ok);
    CHECK_EQ(sr.stats().used, 1u);
    // ... but the same seq with a different backing is NOT the same version
    CHECK(sr.arm(2, 0, 10, 7, kRef + 1, 1, 0) == Status::BadArgument);
    uint32_t bound = 0;
    CHECK(sr.backingOf(2, 0, 10, &bound) && bound == kRef);

    // an older seq for the same key is stale, never a second writer
    CHECK(armAt(sr, 2, 0, 9, 1) == Status::StaleHandle);
    CHECK(sr.stats().refusedStale >= 1);

    // a different plane is a different key
    CHECK(armAt(sr, 2, 1, 1, 1) == Status::Ok);

    // invalid arguments: no surface, no seq, no producer, no backing. Generation 0 is NOT invalid by itself: it
    // is the scheduler's startup generation, so with the fake at generation 1 it is simply a generation mismatch.
    CHECK(armAt(sr, 0, 0, 11, 1) == Status::BadArgument);
    CHECK(armAt(sr, 2, 0, 0, 1) == Status::BadArgument);
    CHECK(sr.arm(2, 0, 11, 0, kRef, 1, 0) == Status::BadArgument);
    CHECK(sr.arm(2, 0, 11, 7, 0, 1, 0) == Status::BadArgument);
    CHECK(sr.arm(2, 0, 11, 7, kRef, 0, 0) == Status::StaleHandle);

    // a ticket minted before the last reset is refused even when it is armed after it
    CHECK(sr.arm(2, 0, 11, 7, kRef, 0xFFFFFFFFu, 0) == Status::StaleHandle);
    CHECK(sr.stats().refusedTicket >= 1);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testTicketResultNotWatermark() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // The scheduler lost seq 4 to a reset but the watermark is already past it (the reset set it to the newest
    // sequence). A watermark-only fence would call this Ready; the exact ticket result says Faulted.
    r.retiredSeq = 10;
    r.faultLo = 4; r.faultHi = 4;
    CHECK(armAt(sr, 12, 0, 4, 1) == Status::Faulted);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(12, 0, 4, &st) == Status::StaleHandle);   // never armed

    // The same can happen after the arm: the ticket is lost while the version is Producing (its result turns
    // Faulted); advance must fail it, never promote it because retired() moved.
    r.retiredSeq = 0;   // seq 5 is genuinely in flight now (the watermark has not passed it)
    r.faultLo = 0; r.faultHi = 0;
    CHECK(armAt(sr, 12, 1, 5, 1) == Status::Ok);
    r.faultLo = 5; r.faultHi = 5;
    sr.advance(0);
    CHECK(sr.stateOf(12, 1, 5, &st) == Status::Ok && st == sched::SurfState::Failed);
    CHECK(sr.composited(12, 1, 5, 7, 0) == Status::Faulted);
    CHECK(sr.wait(12, 1, 5, 0) == Status::Faulted);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testNewestWriterWins() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // two writes in flight on one surface: an early retirement of the first is not the newest frame
    CHECK(armAt(sr, 4, 0, 10, 1) == Status::Ok);
    CHECK(armAt(sr, 4, 0, 11, 1) == Status::Ok);
    r.retiredSeq = 10;
    sr.advance(0);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(4, 0, 10, &st) == Status::Ok && st == sched::SurfState::Ready);
    CHECK(sr.stateOf(4, 0, 11, &st) == Status::Ok && st == sched::SurfState::Producing);

    CHECK(sr.composited(4, 0, 10, 7, 0) == Status::Ok);
    uint64_t seqOut = 0;
    CHECK(sr.newest(4, 0, sched::SurfState::Ready, &seqOut, &st));
    CHECK_EQ(seqOut, 10ull);

    // the late writer retires and is consumed; the older composited version is untouched by it
    r.retiredSeq = 11;
    sr.advance(0);
    CHECK(sr.stateOf(4, 0, 11, &st) == Status::Ok && st == sched::SurfState::Ready);
    CHECK(sr.composited(4, 0, 11, 7, 0) == Status::Ok);
    CHECK(sr.presentLatched(4, 0, 11, 0, 1, 0) == Status::Ok);
    CHECK(sr.newest(4, 0, sched::SurfState::Ready, &seqOut, &st));
    CHECK_EQ(seqOut, 11ull);
    CHECK(st == sched::SurfState::Presented);

    // the older version was recycled by the present: a late present/composite of it is unknown, not accepted
    CHECK(sr.presentLatched(4, 0, 10, 0, 1, 0) == Status::StaleHandle);
    CHECK(sr.composited(4, 0, 10, 7, 0) == Status::StaleHandle);
    CHECK_EQ(sr.stats().recycled, 1u);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testPresentEvidenceAndOrdering() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);
    r.retiredSeq = 100;
    CHECK(armAt(sr, 20, 0, 1, 1) == Status::Ok);
    CHECK(armAt(sr, 20, 0, 2, 1) == Status::Ok);
    CHECK(sr.composited(20, 0, 1, 8, 0) == Status::BadArgument);   // another connection may not consume it
    CHECK(sr.composited(20, 0, 1, 7, 0) == Status::Ok);

    // a zero latch token is not evidence (a VBL arrival or "submitted" counter is not a latch)
    CHECK(sr.presentLatched(20, 0, 1, 0, 0, 0) == Status::BadArgument);
    CHECK(sr.stateOf(20, 0, 1, nullptr) == Status::BadArgument);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(20, 0, 1, &st) == Status::Ok && st == sched::SurfState::Composited);

    // a newer composite exists: the older frame may no longer be marked presented
    CHECK(sr.composited(20, 0, 2, 7, 0) == Status::Ok);
    CHECK(sr.presentLatched(20, 0, 1, 0, 1, 0) == Status::BadArgument);
    CHECK(sr.presentLatched(20, 0, 2, 3, 77, 0) == Status::Ok);
    CHECK(sr.stateOf(20, 0, 2, &st) == Status::Ok && st == sched::SurfState::Presented);

    // the newer frame's head and latch token are recorded implicitly by the transition; a second identical
    // present is refused (the version is no longer Composited)
    CHECK(sr.presentLatched(20, 0, 2, 3, 77, 0) == Status::NotReady);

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
        CHECK(armAt(sr, 9, 0, s, 1) == Status::Ok);
    CHECK(armAt(sr, 9, 0, 5, 1) == Status::Busy);
    CHECK(sr.stats().refusedBusy >= 1);
    CHECK(sr.stats().producing == sched::kSrMaxPendingPerSurface);

    // the global table is bounded too: 64 distinct versions, the next one is Busy
    sched::SurfaceReady sr2;
    CHECK(sr2.init(os, nullptr, &r, 100 * kMs) == Status::Ok);
    for (uint32_t i = 0; i < sched::kSrSlots; i++)
        CHECK(armAt(sr2, 1000 + i, 0, 1, 1) == Status::Ok);
    CHECK(armAt(sr2, 9999, 0, 1, 1) == Status::Busy);
    CHECK_EQ(sr2.stats().used, sched::kSrSlots);

    // freeing a dead record makes room again (an evictable Failed slot)
    CHECK(sr2.cancel(1000, 0, 1, 7) == Status::Ok);
    CHECK(armAt(sr2, 9999, 0, 1, 1) == Status::Ok);
    CHECK_EQ(sr2.stats().evicted, 1u);

    sr.destroy(); sr2.destroy();
    phx_os_ctx_destroy(os);
}

void testTimeoutNeverReady() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    CHECK(armAt(sr, 3, 0, 9, 1) == Status::Ok);
    sr.advance(99 * kMs);
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(3, 0, 9, &st) == Status::Ok && st == sched::SurfState::Producing);
    sr.advance(100 * kMs);
    CHECK(sr.stateOf(3, 0, 9, &st) == Status::Ok && st == sched::SurfState::Failed);
    CHECK_EQ(sr.stats().timeouts, 1u);
    CHECK(!sr.newest(3, 0, sched::SurfState::Ready, nullptr, nullptr));
    CHECK(sr.composited(3, 0, 9, 7, 0) == Status::Faulted);
    CHECK(sr.presentLatched(3, 0, 9, 0, 1, 0) == Status::Faulted);
    CHECK(sr.wait(3, 0, 9, 0) == Status::Faulted);           // a dead version is not a timeout

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testCancelPermissionAndLastFrame() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 100 * kMs) == Status::Ok);

    // one frame is on screen
    CHECK(armAt(sr, 5, 0, 1, 1) == Status::Ok);
    r.retiredSeq = 1;
    sr.advance(0);
    CHECK(sr.composited(5, 0, 1, 7, 0) == Status::Ok);
    CHECK(sr.presentLatched(5, 0, 1, 0, 1, 0) == Status::Ok);

    // a newer frame is cancelled by its producer before it is consumable; the presented frame stays
    CHECK(armAt(sr, 5, 0, 2, 1) == Status::Ok);
    CHECK(sr.cancel(5, 0, 2, 8) == Status::BadArgument);     // a different connection may not cancel it
    CHECK(sr.cancel(5, 0, 2, 7) == Status::Ok);
    CHECK_EQ(sr.stats().cancels, 1u);
    uint64_t seqOut = 0;
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.newest(5, 0, sched::SurfState::Presented, &seqOut, &st));
    CHECK_EQ(seqOut, 1ull);

    // cancel is idempotent on an already-failed version; a presented version is not cancellable
    CHECK(sr.cancel(5, 0, 2, 7) == Status::Ok);
    CHECK_EQ(sr.stats().cancels, 1u);
    CHECK(sr.cancel(5, 0, 1, 7) == Status::BadArgument);
    CHECK(sr.stateOf(5, 0, 1, &st) == Status::Ok && st == sched::SurfState::Presented);

    // a live version cannot be retired out from under the pipeline; dead/presented ones can
    CHECK(sr.retire(5, 0, 1) == Status::Ok);
    CHECK(sr.retire(5, 0, 2) == Status::Ok);
    CHECK(armAt(sr, 5, 0, 3, 1) == Status::Ok);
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
    CHECK(armAt(sr, 6, 0, 1, 1) == Status::Ok);
    r.retiredSeq = 1;
    sr.advance(0);
    CHECK(sr.composited(6, 0, 1, 7, 0) == Status::Ok);
    CHECK(sr.presentLatched(6, 0, 1, 0, 1, 0) == Status::Ok);
    CHECK(armAt(sr, 6, 0, 2, 1) == Status::Ok);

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

    // a ticket of the pre-reset generation is refused even if its seq is new
    CHECK(sr.arm(6, 0, 3, 7, kRef, 1, 0) == Status::StaleHandle);
    // a ticket of the current generation arms and is failed by the NEXT reset, not silently retired
    CHECK(sr.arm(6, 0, 3, 7, kRef, 2, 0) == Status::Ok);
    CHECK(sr.stateOf(6, 0, 3, &st) == Status::Ok && st == sched::SurfState::Producing);
    r.gen = 3;
    CHECK(sr.reset(3) == Status::Ok);
    CHECK(sr.stateOf(6, 0, 3, &st) == Status::Ok && st == sched::SurfState::Failed);
    CHECK_EQ(sr.stats().resets, 2u);
    CHECK(sr.reset(3) == Status::Ok);                         // the same generation again is a no-op
    CHECK_EQ(sr.stats().resets, 2u);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

// A steady stream of frames on one surface and on several surfaces must not exhaust the 64 records: a present
// recycles every older/dead version for its key.
void testSustainedRecycling() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 1000 * kMs) == Status::Ok);

    uint64_t seq = 0;
    for (uint32_t frame = 0; frame < 200; frame++) {
        seq++;
        CHECK(armAt(sr, 30 + (frame % 7), frame % 1, seq, 1) == Status::Ok);
        r.retiredSeq = seq;
        sr.advance(0);
        CHECK(sr.composited(30 + (frame % 7), 0, seq, 7, 0) == Status::Ok);
        CHECK(sr.presentLatched(30 + (frame % 7), 0, seq, 0, frame + 1, 0) == Status::Ok);
        CHECK(sr.stats().used <= 7u);   // one Presented per active surface (+ nothing in flight here)
    }
    CHECK_EQ(sr.stats().used, 7u);
    CHECK(sr.stats().recycled >= 193u);
    CHECK_EQ(sr.stats().presented, 7u);
    CHECK_EQ(sr.stats().failed, 0u);
    CHECK(sr.stats().evicted == 0u);

    // the same on a single surface, longer than the whole table
    sched::SurfaceReady sr2;
    CHECK(sr2.init(os, nullptr, &r, 1000 * kMs) == Status::Ok);
    seq++;
    for (uint32_t frame = 0; frame < 200; frame++) {
        seq++;
        CHECK(armAt(sr2, 40, 0, seq, 1) == Status::Ok);
        r.retiredSeq = seq;
        sr2.advance(0);
        CHECK(sr2.composited(40, 0, seq, 7, 0) == Status::Ok);
        CHECK(sr2.presentLatched(40, 0, seq, 0, frame + 1, 0) == Status::Ok);
        CHECK(sr2.stats().used <= 2u);
    }
    CHECK_EQ(sr2.stats().used, 1u);
    CHECK(sr2.stats().evicted == 0u);

    sr.destroy(); sr2.destroy();
    phx_os_ctx_destroy(os);
}

// The superseded-Composited TTL (#1B): a Composited version strictly OLDER than a newer Composited/Presented
// version of the same key can never be presented again (presentLatched orders on the newest composite), so after
// kSrSupersededCompositedTtlNs advance() fails it. The NEWEST Composited is never taken, nothing expires at
// nowNs == 0 (the deterministic clock), and a steady ARM -> COMPOSITE stream with no present can run far past
// kSrSlots because the superseded versions are freed.
void testSupersededCompositedTtl() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.retiredSeq = 1000000;   // every ticket has retired: arm starts Ready
    sched::SurfState st = sched::SurfState::None;

    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 1000 * kMs) == Status::Ok);
    CHECK(sr.arm(70, 0, 1, 7, kRef, 1, 0) == Status::Ok);
    CHECK(sr.composited(70, 0, 1, 7, 0) == Status::Ok);
    CHECK(sr.arm(70, 0, 2, 7, kRef, 1, 0) == Status::Ok);
    CHECK(sr.composited(70, 0, 2, 7, 0) == Status::Ok);

    // At nowNs == 0 and before the TTL the superseded version is untouched (the deterministic-clock guard).
    sr.advance(0);
    CHECK(sr.stateOf(70, 0, 1, &st) == Status::Ok && st == sched::SurfState::Composited);
    sr.advance(sched::kSrSupersededCompositedTtlNs - 1);
    CHECK(sr.stateOf(70, 0, 1, &st) == Status::Ok && st == sched::SurfState::Composited);
    // At the TTL it is Failed; the NEWEST Composited (seq 2) is never taken and stays presentable.
    sr.advance(sched::kSrSupersededCompositedTtlNs);
    CHECK(sr.stateOf(70, 0, 1, &st) == Status::Ok && st == sched::SurfState::Failed);
    CHECK(sr.stateOf(70, 0, 2, &st) == Status::Ok && st == sched::SurfState::Composited);
    CHECK(sr.presentLatched(70, 0, 2, 0, 1, 0) == Status::Ok);
    sr.destroy();

    // Steady state, never a present: 4x kSrSlots frames on one key. Every arm must still be accepted, because
    // each superseded version expires one TTL after it was composited; a capacity refusal would be Busy.
    sched::SurfaceReady sr2;
    CHECK(sr2.init(os, nullptr, &r, 1000 * kMs) == Status::Ok);
    const uint64_t step = kMs;   // 1 ms per frame: the 500 ms TTL covers 500 superseded records
    for (uint64_t frame = 1; frame <= 4ull * sched::kSrSlots; frame++) {
        const uint64_t now = frame * step;
        sr2.advance(now);
        CHECK(sr2.arm(70, 0, frame, 7, kRef, 1, now) == Status::Ok);
        CHECK(sr2.composited(70, 0, frame, 7, now) == Status::Ok);
        CHECK(sr2.stats().used <= sched::kSrSlots);
    }
    CHECK(sr2.stats().evicted > 0u);    // capacity came from expired (Failed) records, not from live ones
    CHECK(sr2.stats().used <= sched::kSrSlots);
    sr2.destroy();

    phx_os_ctx_destroy(os);
}

// The un-consumed Ready TTL (#1B): a Ready version nobody composites is Failed after kSrUnconsumedReadyTtlNs,
// freeing slot capacity. Producing keeps its own 100 ms deadline, and nowNs == 0 expires nothing.
void testUnconsumedReadyTtl() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.retiredSeq = 1000000;
    sched::SurfState st = sched::SurfState::None;

    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 1000 * kMs) == Status::Ok);
    CHECK(sr.arm(80, 0, 1, 7, kRef, 1, 0) == Status::Ok);
    CHECK(sr.stateOf(80, 0, 1, &st) == Status::Ok && st == sched::SurfState::Ready);
    sr.advance(0);
    CHECK(sr.stateOf(80, 0, 1, &st) == Status::Ok && st == sched::SurfState::Ready);
    sr.advance(sched::kSrUnconsumedReadyTtlNs - 1);
    CHECK(sr.stateOf(80, 0, 1, &st) == Status::Ok && st == sched::SurfState::Ready);
    sr.advance(sched::kSrUnconsumedReadyTtlNs);
    CHECK(sr.stateOf(80, 0, 1, &st) == Status::Ok && st == sched::SurfState::Failed);
    CHECK(sr.composited(80, 0, 1, 7, 0) == Status::Faulted);   // never silently consumed after expiry

    // Producing is unchanged: its own deadline (1000 ms here) still fails it, independent of the Ready TTL.
    r.retiredSeq = 0;   // seq 1 has not retired: arm starts Producing
    CHECK(sr.arm(81, 0, 1, 7, kRef, 1, 0) == Status::Ok);
    sr.advance(999 * kMs);
    CHECK(sr.stateOf(81, 0, 1, &st) == Status::Ok && st == sched::SurfState::Producing);
    sr.advance(1000 * kMs);
    CHECK(sr.stateOf(81, 0, 1, &st) == Status::Ok && st == sched::SurfState::Failed);
    sr.destroy();

    // Capacity: a table full of orphaned Ready records is refused Busy; after the TTL fails them all, the same
    // arm succeeds because slotLocked reclaims a Failed record.
    r.retiredSeq = 1000000;
    sched::SurfaceReady sr2;
    CHECK(sr2.init(os, nullptr, &r, 1000 * kMs) == Status::Ok);
    for (uint32_t i = 0; i < sched::kSrSlots; i++)
        CHECK(sr2.arm(2000 + i, 0, 1, 7, kRef, 1, 0) == Status::Ok);
    CHECK_EQ(sr2.stats().used, sched::kSrSlots);
    CHECK(sr2.arm(9999, 0, 1, 7, kRef, 1, 0) == Status::Busy);
    sr2.advance(sched::kSrUnconsumedReadyTtlNs);
    CHECK_EQ(sr2.stats().ready, 0u);
    CHECK_EQ(sr2.stats().failed, sched::kSrSlots);
    CHECK(sr2.arm(9999, 0, 1, 7, kRef, 1, sched::kSrUnconsumedReadyTtlNs) == Status::Ok);
    CHECK_EQ(sr2.stats().evicted, 1u);
    sr2.destroy();

    phx_os_ctx_destroy(os);
}

// Neither the NEWEST Composited version nor any Presented frame may be expired by a TTL, no matter how old: the
// first is the only presentable frame of its key, the second is what the display is showing.
void testNewestCompositedAndPresentedImmutable() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.retiredSeq = 1000000;
    sched::SurfState st = sched::SurfState::None;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 1000 * kMs) == Status::Ok);

    CHECK(sr.arm(90, 0, 1, 7, kRef, 1, 0) == Status::Ok);   // key 90: the newest (only) Composited
    CHECK(sr.composited(90, 0, 1, 7, 0) == Status::Ok);
    CHECK(sr.arm(91, 0, 1, 7, kRef, 1, 0) == Status::Ok);   // key 91: Presented
    CHECK(sr.composited(91, 0, 1, 7, 0) == Status::Ok);
    CHECK(sr.presentLatched(91, 0, 1, 0, 1, 0) == Status::Ok);

    for (int i = 0; i < 4; i++) sr.advance(30ull * 1000 * kMs);   // 30 s per step, 2 minutes in total
    CHECK(sr.stateOf(90, 0, 1, &st) == Status::Ok && st == sched::SurfState::Composited);
    CHECK(sr.stateOf(91, 0, 1, &st) == Status::Ok && st == sched::SurfState::Presented);
    CHECK(sr.presentLatched(90, 0, 1, 0, 1, 0) == Status::Ok);   // the newest Composited is still presentable
    CHECK(sr.newest(91, 0, sched::SurfState::Composited, nullptr, &st) && st == sched::SurfState::Presented);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

// The end-to-end contract surfaceResolve()/surfaceDcnAcquire() now enforce: newest(atLeast = Composited) may
// return an already-Presented frame, and presentLatched() refuses it. Filtering to Composited is therefore what
// keeps a re-flip of an unchanged buffer from arming a doomed latch (phxfb_zc_present_refused) instead of
// reporting a new present.
void testPresentedFrameIsNotComposited() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.retiredSeq = 1000000;
    sched::SurfState st = sched::SurfState::None;
    uint64_t seq = 0;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 1000 * kMs) == Status::Ok);
    CHECK(sr.arm(95, 0, 1, 7, kRef, 1, 0) == Status::Ok);
    CHECK(sr.composited(95, 0, 1, 7, 0) == Status::Ok);
    CHECK(sr.presentLatched(95, 0, 1, 0, 1, 0) == Status::Ok);

    // newest() at Composited returns the Presented version (atLeast is inclusive) ...
    CHECK(sr.newest(95, 0, sched::SurfState::Composited, &seq, &st));
    CHECK_EQ(seq, 1ull);
    CHECK(st == sched::SurfState::Presented);
    // ... and presentLatched() accepts ONLY Composited, so that version must not be handed to it.
    CHECK(sr.presentLatched(95, 0, 1, 0, 2, 0) == Status::NotReady);
    // The consumer still sees the on-screen frame through the Ready-or-later view.
    CHECK(sr.newest(95, 0, sched::SurfState::Ready, &seq, &st));
    CHECK(st == sched::SurfState::Presented);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

void testWait() {
    phx_os_ctx *os = makeOs();
    FakeRetire r; r.os = os;
    sched::SurfaceReady sr;
    CHECK(sr.init(os, nullptr, &r, 200 * kMs) == Status::Ok);

    // a poll (timeout 0) of a still-producing version is Timeout, not Ready
    CHECK(sr.arm(7, 0, 1, 1, kRef, 1, phx_os_time_ns(os)) == Status::Ok);
    CHECK(sr.wait(7, 0, 1, 0) == Status::Timeout);
    CHECK(sr.wait(7, 0, 42, 0) == Status::StaleHandle);      // unknown version

    // ... and it is still producing (a poll did not age it out)
    sched::SurfState st = sched::SurfState::None;
    CHECK(sr.stateOf(7, 0, 1, &st) == Status::Ok && st == sched::SurfState::Producing);

    // a version whose retirement arrives during the wait is Ready, and the wait returns without busy polling
    CHECK(sr.arm(8, 0, 1, 1, kRef, 1, phx_os_time_ns(os)) == Status::Ok);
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
    CHECK(sr.arm(8, 1, 1, 1, kRef, 1, phx_os_time_ns(os)) == Status::Ok);
    CHECK(sr.wait(8, 1, 1, 200 * 1000ull) == Status::Timeout);
    CHECK(sr.stateOf(8, 1, 1, &st) == Status::Ok && st == sched::SurfState::Producing);

    sr.destroy();
    phx_os_ctx_destroy(os);
}

} // namespace

int main() {
    testBasicChain();
    testStartupGenerationZeroRealScheduler();
    testArmSemantics();
    testTicketResultNotWatermark();
    testNewestWriterWins();
    testPresentEvidenceAndOrdering();
    testFullQueue();
    testTimeoutNeverReady();
    testCancelPermissionAndLastFrame();
    testGenerationReset();
    testSustainedRecycling();
    testSupersededCompositedTtl();
    testUnconsumedReadyTtl();
    testNewestCompositedAndPresentedImmutable();
    testPresentedFrameIsNotComposited();
    testWait();
    printf("test_surface_ready: OK\n");
    return 0;
}
