// SPDX-License-Identifier: MIT
// test_watchdog.cpp — sched::Scheduler::tick against the pinned hangCheck's rules, and the third stage the core
// adds. One variable per block: the clock, the fence, the kill-all's effect.
//   1. the clock restarts on every tick that sees the queue idle or its fence moved;
//   2. a full limit of a still fence -> stage 1, the oldest unfinished submission's VMID;
//   3. stage 2 (every wave) is a FULL limit after stage 1 (stage 1 restarts the clock, the outer gate is first);
//   4. stage 3 (the soft reset) is a full limit after stage 2 -- the kill-all gets the same recovery window
//      stage 1 gets -- and never before;
//   5. once the fence moves, the stage bookkeeping is forgotten and nothing fires again;
//   6. a kill that frees the queue stops the escalation: no kill-all, no reset;
//   7. two queues hang independently;
//   8. hangMs = 0 disables the watchdog.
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
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    // ^ RLC safe mode: the fake answers "exited" at once, so a kill costs no simulated time here (the golden
    //   test covers the 1 ms; here the clock is the variable under test)

    SchedFixture f;
    f.init(os);
    f.s.hangMs = 100;
    f.giveSpace(1); f.giveSpace(2);

    // ---- 1. the clock restarts ---------------------------------------------------------------------------------
    {
        const uint64_t t0 = phx_os_time_ns(os);
        f.s.tick(t0);                                       // idle: lastProgress = t0
        phx_os_sim_advance(os, 90000000);
        f.s.tick(phx_os_time_ns(os));                       // still idle at +90 ms: clock restarted again
        CHECK(f.h.kills.empty());
        const sched::Ticket a = f.submit(1, true, 1);
        f.s.tick(phx_os_time_ns(os));                       // busy: clock starts
        const uint64_t busy = f.s.q[1].lastProgress;
        CHECK_EQ(busy, phx_os_time_ns(os));
        phx_os_sim_advance(os, 60000000);
        f.finish(1, a.seq); f.retire();
        f.s.tick(phx_os_time_ns(os));                       // the fence moved: clock restarts, nothing fires
        CHECK(f.h.kills.empty());
        CHECK_EQ(f.s.q[1].lastProgress, phx_os_time_ns(os));
    }

    // ---- 2. a full limit of a still fence -> stage 1, the oldest's VMID -----------------------------------------
    {
        const sched::Ticket a = f.submit(1, true, 1);
        const sched::Ticket b = f.submit(2, true, 1);       // two in flight: the oldest (a, ctx 1) is the victim
        f.s.tick(phx_os_time_ns(os));                       // finds it busy
        phx_os_sim_advance(os, 99000000);
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.kills.size(), 0u);                     // 99 ms: under the limit
        phx_os_sim_advance(os, 2000000);                    // 101 ms
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.kills.size(), 1u);
        CHECK(!f.h.kills[0].all);
        CHECK_EQ(f.h.kills[0].vmid, f.s.lender->vmidOf(1));
        CHECK_EQ(f.s.q[1].killedSeq, a.seq);
        f.s.tick(phx_os_time_ns(os));                       // same instant: nothing more
        CHECK_EQ(f.h.kills.size(), 1u);
        (void)b;
        // ---- 3. a full limit later: stage 2 ----------------------------------------------------------------------
        phx_os_sim_advance(os, 99000000);
        f.s.tick(phx_os_time_ns(os));                       // 99 ms after the kill: still only stage 1
        CHECK_EQ(f.h.kills.size(), 1u);
        phx_os_sim_advance(os, 2000000);                    // 101 ms after the kill
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.kills.size(), 2u);
        CHECK(f.h.kills[1].all);
        CHECK(f.s.q[1].killedAll);
        // ---- 4. a full limit after the kill-all: stage 3, the soft reset -----------------------------------------
        // stage 2 restarted the clock (stage 3 is not a trigger-happy reset on the next tick: the kill-all is
        // given the same full limit stage 1 got before the queue is taken away).
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.resets, 0u);                           // dt == 0 after the kill-all: nothing
        phx_os_sim_advance(os, 99000000);
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.resets, 0u);                           // 99 ms after the kill-all: still nothing
        CHECK_EQ(f.h.kills.size(), 2u);
        phx_os_sim_advance(os, 2000000);                    // 101 ms after the kill-all
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.resets, 1u);
        CHECK_EQ(f.h.lost.size(), 2u);
        CHECK_EQ(f.h.lost[0], a.seq);
        CHECK_EQ(f.h.lost[1], b.seq);
        CHECK_EQ(f.s.result(a), Status::Faulted);
        CHECK_EQ(f.s.result(b), Status::Faulted);
        CHECK_EQ(f.s.q[1].resets, 1u);
        CHECK_EQ(f.s.generation, 1u);
    }

    // ---- 5. the fence moved: the bookkeeping is forgotten -----------------------------------------------------
    {
        phx_os_sim_advance(os, 1000000);
        const sched::Ticket a = f.submit(1, true, 1);
        f.s.tick(phx_os_time_ns(os));                       // busy: the clock starts (lastDone = gSeq, no kill)
        phx_os_sim_advance(os, 200000000);
        f.finish(1, a.seq); f.retire();
        f.s.tick(phx_os_time_ns(os));                       // the fence moved past everything: idle, restart
        CHECK_EQ(f.s.q[1].killedAll, false);
        CHECK_EQ(f.s.q[1].killedSeq, 0u);
        CHECK_EQ(f.h.kills.size(), 2u);
        CHECK_EQ(f.h.resets, 1u);
    }
    // ---- 6. a kill that frees the queue stops the escalation ---------------------------------------------------
    {
        phx_os_sim_advance(os, 1000000);
        const sched::Ticket a = f.submit(1, true, 1);
        f.s.tick(phx_os_time_ns(os));
        phx_os_sim_advance(os, 100000000);
        f.s.tick(phx_os_time_ns(os));                       // stage 1
        CHECK_EQ(f.h.kills.size(), 3u);
        f.finish(1, a.seq); f.retire();                     // ... and it worked: the queue drains
        f.s.tick(phx_os_time_ns(os));
        phx_os_sim_advance(os, 500000000);                  // a long time later
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.kills.size(), 3u);                     // no kill-all
        CHECK_EQ(f.h.resets, 1u);                           // no reset
        CHECK_EQ(f.s.result(a), Status::Ok);
    }

    // ---- 7. two queues hang independently ----------------------------------------------------------------------
    {
        const sched::Ticket g = f.submit(1, true, 1);       // gfx hangs
        f.s.tick(phx_os_time_ns(os));                       // gfx busy: its clock starts
        CHECK_EQ(f.h.kills.size(), 3u);
        const sched::Ticket c = f.submit(2, false, 1);      // compute hangs too
        f.s.tick(phx_os_time_ns(os));                       // compute busy: its own clock starts
        phx_os_sim_advance(os, 100000000);
        f.s.tick(phx_os_time_ns(os));                       // both at a full limit: stage 1 each, compute first
        CHECK_EQ(f.h.kills.size(), 5u);
        CHECK(!f.h.kills[3].all);
        CHECK_EQ(f.h.kills[3].vmid, f.s.lender->vmidOf(2));
        CHECK(!f.h.kills[4].all);
        CHECK_EQ(f.h.kills[4].vmid, f.s.lender->vmidOf(1));
        phx_os_sim_advance(os, 100000000);
        f.s.tick(phx_os_time_ns(os));                       // both at stage 2
        CHECK_EQ(f.h.kills.size(), 7u);
        CHECK(f.h.kills[5].all);
        CHECK(f.h.kills[6].all);
        f.s.tick(phx_os_time_ns(os));                       // dt == 0 after both kill-alls: no reset
        CHECK_EQ(f.h.resets, 1u);
        phx_os_sim_advance(os, 100000000);                  // a full limit after the kill-alls
        f.s.tick(phx_os_time_ns(os));                       // both at stage 3: one soft reset for both queues
        CHECK_EQ(f.h.resets, 2u);
        CHECK_EQ(f.h.lost.size(), 4u);
        CHECK_EQ(f.s.result(g), Status::Faulted);
        CHECK_EQ(f.s.result(c), Status::Faulted);
        CHECK_EQ(f.s.q[0].resets, 2u);                       // a soft reset is the device's: both queues restart
        CHECK_EQ(f.s.q[1].resets, 2u);
        // both queues are usable again
        const sched::Ticket a = f.submit(1, true, 1), b = f.submit(2, false, 1);
        f.finish(1, a.seq); f.finish(0, b.seq); f.retire();
        CHECK_EQ(f.s.result(a), Status::Ok);
        CHECK_EQ(f.s.result(b), Status::Ok);
        phx_os_sim_advance(os, 1000000000);                  // nothing is left to escalate
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.kills.size(), 7u);
        CHECK_EQ(f.h.resets, 2u);
    }

    // ---- 8. hangMs = 0: the watchdog is off ---------------------------------------------------------------------
    {
        f.s.hangMs = 0;
        f.submit(1, false, 1);
        f.s.tick(phx_os_time_ns(os));
        phx_os_sim_advance(os, 1000000000);
        f.s.tick(phx_os_time_ns(os));
        CHECK_EQ(f.h.kills.size(), 7u);
        CHECK_EQ(f.h.resets, 2u);
        f.s.hangMs = 100;
        f.finish(0, f.s.gSeq); f.retire();
        f.s.tick(phx_os_time_ns(os));                       // back on, but idle: still nothing
        CHECK_EQ(f.h.kills.size(), 7u);
    }

    f.teardown();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
    printf("test_watchdog: OK (%zu kills, %llu resets, %zu lost)\n", f.h.kills.size(),
           (unsigned long long)f.h.resets, f.h.lost.size());
    return 0;
}
