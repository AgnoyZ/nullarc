// SPDX-License-Identifier: MIT
// test_softreset.cpp — the queue soft reset: what a reset owes its callers.
//   1. a submission that will never finish is reported FAILED (Faulted), never Ok and never a wedge;
//   2. every such submission is announced exactly once (Ops::lost), each queue's history in order;
//   3. the ring restarts in place and is PROVEN alive (Item 265): the liveness probe packet (10 dwords) is retired
//      by the restarted ring, so wptr / writeback stand right after it, the packets are scrubbed, fence == gSeq, the
//      same BAR0 offsets;
//   4. the tickets of submissions that DID finish before the reset stay Ok (the lost range is exact);
//   5. generation: a ticket from before the reset can never be confused with one after it, and once
//      kLostHistory resets have passed an old ticket is StaleHandle rather than a guess;
//   6. wait(): a waiter on a lost ticket returns Faulted at once, without the GPU;
//   7. softReset runs Ops::softReset with NO lock held (a leaf-lock deadlock is refused by the sim);
//   8. softReset with nothing in flight is harmless: nothing lost, generation still moves;
//   9. the scheduler keeps working across many resets;
//  10. a DUAL-QUEUE reset records two ranges, so kLostHistory ranges cover fewer than kLostHistory resets: a
//      ticket whose range was evicted is StaleHandle -- never Ok, even though its generation distance is small.
#include "sched_fixture.h"

using namespace phx;
using namespace phx::test;

int main() {
    struct phx_os_pci_info info{};
    info.bar5_len = 256ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 16;
    phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);

    SchedFixture f;
    f.init(os);
    f.giveSpace(1); f.giveSpace(2); f.giveSpace(3);
    f.s.tsEnable = 1;

    // ---- 1-3. a hung queue, a reset, and what it owes -----------------------------------------------------------
    const uint64_t gen0 = f.s.generation;
    const sched::Ticket done = f.submit(1, true, 1);          // finishes before the reset
    f.finish(1, done.seq); f.retire();
    CHECK_EQ(f.s.result(done), Status::Ok);
    const sched::Ticket lostA = f.submit(2, true, 2);         // never finishes
    const sched::Ticket lostB = f.submit(3, true, 1);
    const sched::Ticket lostC = f.submit(1, false, 3);        // on the compute queue
    CHECK_EQ(f.s.result(lostA), Status::Busy);
    const uint64_t wptrBefore = f.s.q[1].wptr;
    const uint32_t doorbellBefore = *reinterpret_cast<const uint32_t *>(f.db.data() + kSfDb[1]);
    CHECK(wptrBefore > 0);
    CHECK(doorbellBefore != 0 || f.s.q[1].wptr == 0);
    phx_os_sim_reset_violation(os);
    CHECK_EQ(f.s.softReset(), Status::Ok);
    CHECK_EQ(f.h.resets, 1u);                                 // 7: Ops::softReset ran
    const struct phx_os_sim_violation *v = phx_os_sim_last_violation(os);
    CHECK(v == nullptr || !"lock-order violation during softReset");
    // 2: announced exactly once, each queue's history in order (compute first, then gfx)
    CHECK_EQ(f.h.lost.size(), 3u);
    CHECK_EQ(f.h.lost[0], lostC.seq);
    CHECK_EQ(f.h.lost[1], lostA.seq);
    CHECK_EQ(f.h.lost[2], lostB.seq);
    // 1: failed, not Ok, not Busy
    CHECK_EQ(f.s.result(lostA), Status::Faulted);
    CHECK_EQ(f.s.result(lostB), Status::Faulted);
    CHECK_EQ(f.s.result(lostC), Status::Faulted);
    // 4: the finished one is still Ok
    CHECK_EQ(f.s.result(done), Status::Ok);
    // 3: the ring restarted in place; the liveness probe was emitted at slot 0 and retired (Item 265), so the
    // write pointer and its writeback shadow stand right after the 10 probe dwords, and the probe packets are
    // scrubbed behind the CP's read pointer.
    CHECK_EQ(f.h.probeCompletions, 2u);                       // both adopted queues retired their probe
    CHECK_EQ(f.s.q[1].wptr, static_cast<uint64_t>(sched::kProbeDwords));
    CHECK_EQ(f.s.q[0].wptr, static_cast<uint64_t>(sched::kProbeDwords));
    for (uint32_t i = 0; i < sched::kProbeDwords; i++) {
        CHECK_EQ(*reinterpret_cast<const volatile uint32_t *>(f.fb.data() + kSfGeo[1][0] + i * 4u), 0u);
        CHECK_EQ(*reinterpret_cast<const volatile uint32_t *>(f.fb.data() + kSfGeo[0][0] + i * 4u), 0u);
    }
    CHECK_EQ(f.s.probePasses, 2);
    CHECK_EQ(f.s.probeFailures, 0);
    CHECK(!f.s.deviceLostLatch());
    CHECK_EQ(f.s.q[1].head, 0u); CHECK_EQ(f.s.q[1].tail, 0u);
    CHECK_EQ(f.s.q[0].head, 0u); CHECK_EQ(f.s.q[0].tail, 0u);
    CHECK_EQ(f.s.q[1].ringOff, kSfGeo[1][0]);                // the same BAR0 offsets
    CHECK_EQ(f.s.q[1].fenceOff, kSfGeo[1][2]);
    {
        const volatile uint32_t *wb = reinterpret_cast<const volatile uint32_t *>(f.fb.data() + kSfGeo[1][1] + 16);
        CHECK_EQ(__atomic_load_n(wb, __ATOMIC_ACQUIRE), static_cast<uint32_t>(sched::kProbeDwords));
        CHECK_EQ(__atomic_load_n(wb + 1, __ATOMIC_ACQUIRE), 0u);
        // the fence is the sequence the reset found: nothing before it is unfinished
        CHECK_EQ(f.s.queueFence(f.s.q[1]), f.s.gSeq);
        CHECK_EQ(f.s.queueFence(f.s.q[0]), f.s.gSeq);
    }
    // 5: generation moved; retired() is consistent
    CHECK_EQ(f.s.generation, gen0 + 1);
    CHECK_EQ(f.s.retired(), f.s.gSeq);
    CHECK_EQ(f.s.q[0].resets, 1u); CHECK_EQ(f.s.q[1].resets, 1u);

    // ---- 6. a waiter on a lost ticket is released at once ------------------------------------------------------
    {
        const uint64_t t0 = phx_os_time_ns(os);
        CHECK_EQ(f.s.wait(lostA, 1000000000ull), Status::Faulted);
        CHECK(phx_os_time_ns(os) - t0 < 1000000ull);          // did not wait the second out
        CHECK_EQ(f.s.wait(done, 0), Status::Ok);              // a finished one: at once
    }

    // ---- 9. the scheduler keeps working across many resets; 5: history and StaleHandle ---------------------
    {
        // a new ticket on the restarted ring: Busy then Ok
        const sched::Ticket n = f.submit(1, true, 1);
        CHECK(n.seq > lostC.seq);
        CHECK_EQ(f.s.result(n), Status::Busy);
        f.finish(1, n.seq); f.retire();
        CHECK_EQ(f.s.result(n), Status::Ok);
        // submissions that straddle a reset whose seq happens to be below the new fence: Faulted, never Ok
        sched::Ticket x{}, y{};
        for (uint32_t r = 0; r < sched::Scheduler::kLostHistory + 2; r++) {
            x = f.submit(2, true, 1);
            CHECK_EQ(f.s.softReset(), Status::Ok);
            CHECK_EQ(f.s.result(x), Status::Faulted);
            y = f.submit(2, true, 1);
            f.finish(1, y.seq); f.retire();
            CHECK_EQ(f.s.result(y), Status::Ok);
        }
        CHECK_EQ(f.s.generation, gen0 + 1 + sched::Scheduler::kLostHistory + 2);
        // the first lost tickets are now older than the remembered history: StaleHandle, a refusal to guess
        CHECK_EQ(f.s.result(lostA), Status::StaleHandle);
        CHECK_EQ(f.s.result(done), Status::StaleHandle);      // so is anything else from that far back
        // the most recent lost one is still remembered
        CHECK_EQ(f.s.result(x), Status::Faulted);
        CHECK_EQ(f.s.result(y), Status::Ok);
        CHECK_EQ(f.h.resets, gen0 + 1 + sched::Scheduler::kLostHistory + 2);
    }

    // ---- 10. dual-queue resets fill the history twice as fast as the generation watermark can see ---------------
    {
        const uint32_t g0 = f.s.generation;
        // 4 resets with both queues in flight = 8 ranges: the history is exactly full, nothing forgotten yet
        sched::Ticket g[5]{}, c[5]{};
        for (uint32_t r = 0; r < 5; r++) {
            g[r] = f.submit(1, true, 1);
            c[r] = f.submit(2, false, 1);
            CHECK_EQ(f.s.softReset(), Status::Ok);
            CHECK_EQ(f.s.result(g[r]), Status::Faulted);
            CHECK_EQ(f.s.result(c[r]), Status::Faulted);
            if (r == 3) {                                     // 8 ranges: full, but the oldest is still there
                CHECK_EQ(f.s.result(g[0]), Status::Faulted);
                CHECK_EQ(f.s.result(c[0]), Status::Faulted);
            }
        }
        CHECK_EQ(f.s.generation, g0 + 5);
        // The 5th dual-queue reset evicted BOTH ranges of generation g0. That ticket is only 5 generations old --
        // under kLostHistory, so the generation watermark alone calls it "recent" -- and the reset moved its
        // queue's fence to the newest sequence, so the fence alone calls it "finished". It must be StaleHandle.
        CHECK(g0 + 5 - g[0].generation < sched::Scheduler::kLostHistory);
        CHECK_EQ(f.s.result(g[0]), Status::StaleHandle);
        CHECK_EQ(f.s.result(c[0]), Status::StaleHandle);
        // the most recent dual-queue reset is still remembered, on both queues
        CHECK_EQ(f.s.result(g[4]), Status::Faulted);
        CHECK_EQ(f.s.result(c[4]), Status::Faulted);
        // ... and the scheduler is still usable
        const sched::Ticket n = f.submit(1, true, 1);
        f.finish(1, n.seq); f.retire();
        CHECK_EQ(f.s.result(n), Status::Ok);
    }

    // ---- 4b. a finished but not-yet-retired submission is NOT announced as lost ------------------------------
    // The GPU writes its fence when it finishes; the retire thread may not have popped the queue entry yet. A
    // reset must leave that ticket Ok -- announcing it lost would turn completed work into a false Faulted.
    {
        const sched::Ticket finished = f.submit(1, true, 1);   // gfx queue
        f.finish(1, finished.seq);                              // the GPU finished it...
        CHECK_EQ(f.s.result(finished), Status::Ok);             // ... but retire() is NOT called
        const sched::Ticket inFlight = f.submit(2, true, 1);
        const size_t before = f.h.lost.size();
        CHECK_EQ(f.s.softReset(), Status::Ok);
        CHECK_EQ(f.h.lost.size(), before + 1);                  // only the unfinished one is announced
        CHECK_EQ(f.h.lost.back(), inFlight.seq);
        CHECK_EQ(f.s.result(finished), Status::Ok);             // completed work stayed Ok
        CHECK_EQ(f.s.result(inFlight), Status::Faulted);
        f.retire();
    }

    // ---- 8. a reset with nothing in flight ---------------------------------------------------------------------
    {
        const uint64_t gen = f.s.generation, lostCount = f.h.lost.size();
        CHECK_EQ(f.s.softReset(), Status::Ok);
        CHECK_EQ(f.h.lost.size(), lostCount);                 // nothing lost
        CHECK_EQ(f.s.generation, gen + 1);
        const sched::Ticket z = f.submit(1, false, 1);
        f.finish(0, z.seq); f.retire();
        CHECK_EQ(f.s.result(z), Status::Ok);
    }

    f.teardown();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
    printf("test_softreset: OK (%llu resets, %zu lost, generation %u)\n", (unsigned long long)f.h.resets, f.h.lost.size(),
           f.s.generation);
    return 0;
}
