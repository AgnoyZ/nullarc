// SPDX-License-Identifier: MIT
// test_item74_hang_recovery.cpp — Item #74 Stage 1 offline regression suite for GPU hang recovery: fence-timeout
// observation, first-fault/offending-VMID identification, selective VMID kill with an innocent client
// (WindowServer simulation) continuing cleanly, watchdog stage/reset state machine, generation/reset ordering and
// concurrent ticket-result vs soft-reset races. ASan + UBSan.
#include "sched_fixture.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

using namespace phx;
using namespace phx::test;

namespace {

phx_os_ctx *makeHangOs() {
    struct phx_os_pci_info info{};
    info.bar5_len = 256ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.log_to_stderr = 0;
    cfg.mmio_dwords = 1u << 16;
    phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    return os;
}

// ---- 1. selective VMID kill, innocent WindowServer queue, stages 1/2/3, snapshot, reset ordering ---------------
void testSelectiveKillAndInnocentClient() {
    phx_os_ctx *os = makeHangOs();
    SchedFixture f;
    f.init(os);
    f.s.hangMs = 100;
    f.giveSpace(1);
    f.giveSpace(2);
    f.h.namePid = 7001;
    snprintf(f.h.name, sizeof(f.h.name), "GuiltyApp");

    f.s.tick(phx_os_time_ns(os));   // idle tick arms lastProgress so the first busy tick starts the clock
    const uint32_t gen0 = f.s.generation;
    // Innocent WindowServer-style client takes the earlier sequence on gfx; the guilty client submits next on
    // compute. With the global retirement watermark at seq1, the finished innocent ticket can report Ok while the
    // guilty seq2 is still running (scheduler result() is a global watermark).
    const sched::Ticket innocent = f.submit(2, true, 1, 100);    // gfx queue (1), WindowServer simulation
    const sched::Ticket guilty = f.submit(1, false, 1, 7001);    // compute queue (0)
    const uint32_t vmidGuilty = f.s.lender->vmidOf(1);
    const uint32_t vmidInnocent = f.s.lender->vmidOf(2);
    CHECK(vmidGuilty != 0 && vmidInnocent != 0 && vmidGuilty != vmidInnocent);
    CHECK_EQ(f.s.result(guilty), Status::Busy);
    CHECK_EQ(f.s.result(innocent), Status::Busy);

    // A client wait budget timeout is observed with exact evidence, but while the watchdog is armed it must NOT
    // become the retained first fault and must not mask the watchdog's stage-1 capture.
    f.s.noteWaitTimeout(guilty.seq, 9999);    // wrong pid: no record
    CHECK_EQ(f.s.clientWaitTimeouts, 0);
    f.s.noteWaitTimeout(guilty.seq, 7001);
    CHECK_EQ(f.s.clientWaitTimeouts, 1);
    {
        sched::WaitTimeout w{};
        CHECK(f.s.waitTimeoutSnapshot(&w));
        CHECK_EQ(w.seq, guilty.seq);
        CHECK_EQ(w.pid, 7001);
        CHECK_EQ(w.queue, 0u);
        CHECK_EQ(w.generation, gen0);
        CHECK(w.fence < guilty.seq);
        CHECK_EQ(w.count, 1u);
    }
    CHECK(!f.s.faultValid());

    // Clock starts on the first busy tick. The innocent gfx submission completes 30 ms in, resetting that
    // queue's clock while the compute queue keeps aging; 99 ms is under hangMs, 101 ms fires stage 1 for compute
    // only.
    f.s.tick(phx_os_time_ns(os));
    phx_os_sim_advance(os, 30000000);
    f.finish(1, innocent.seq);
    f.retire();
    CHECK_EQ(f.s.result(innocent), Status::Ok);
    f.s.tick(phx_os_time_ns(os));              // gfx fence moved: its clock restarts, compute stays stuck
    CHECK_EQ(f.h.kills.size(), 0u);
    phx_os_sim_advance(os, 69000000);          // compute age: 99 ms
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.kills.size(), 0u);
    phx_os_sim_advance(os, 2000000);           // compute age: 101 ms
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.kills.size(), 1u);
    CHECK(!f.h.kills[0].all);
    CHECK_EQ(f.h.kills[0].vmid, vmidGuilty);
    CHECK(f.h.kills[0].vmid != vmidInnocent);
    CHECK_EQ(f.s.q[0].killedSeq, guilty.seq);
    CHECK(!f.s.q[0].killedAll);
    CHECK_EQ(f.s.q[1].killedSeq, 0u);          // the innocent gfx queue was never a kill target
    CHECK(!f.s.q[1].killedAll);

    // First-fault snapshot names the guilty submission/VMID/process/queue; it is captured once and retained.
    {
        sched::Fault snap{};
        CHECK(f.s.faultSnapshot(&snap));
        CHECK_EQ(snap.valid, 1u);
        CHECK_EQ(snap.reason, static_cast<uint32_t>(sched::FaultReason::HangStage1));
        CHECK_EQ(snap.stage, 1u);
        CHECK_EQ(snap.queue, 0u);
        CHECK_EQ(snap.vmid, vmidGuilty);
        CHECK_EQ(snap.pid, 7001);
        CHECK_EQ(snap.seq, guilty.seq);
        CHECK_EQ(snap.generation, gen0);
        CHECK_EQ(snap.vmCtx, 1u);
        CHECK(strcmp(snap.name, "GuiltyApp") == 0);
    }

    // The innocent WindowServer-style client on the gfx queue keeps completing while the compute queue is stuck.
    const sched::Ticket innocent2 = f.submit(2, true, 1, 100);
    {
        sched::Fault snap{};
        CHECK(f.s.faultSnapshot(&snap));
        CHECK_EQ(snap.pid, 7001);              // innocent submission did not disturb the retained cause
    }
    f.finish(1, innocent2.seq);
    f.retire();
    // The gfx queue drained its second innocent submission while compute is still hung: its history is empty and
    // its fence moved, even though the global watermark stays at the stuck seq until reset.
    CHECK_EQ(f.s.q[1].head, f.s.q[1].tail);
    CHECK(f.s.queueFence(f.s.q[1]) >= innocent2.seq);
    CHECK_EQ(f.h.kills.size(), 1u);

    // Stage 2: a full hangMs after stage 1, still stuck -> kill every wave.
    phx_os_sim_advance(os, 99000000);
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.kills.size(), 1u);
    phx_os_sim_advance(os, 2000000);
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.kills.size(), 2u);
    CHECK(f.h.kills[1].all);
    CHECK_EQ(f.h.kills[1].vmid, 0u);
    CHECK(f.s.q[0].killedAll);
    CHECK(!f.s.q[1].killedAll);
    {
        sched::Fault snap{};
        CHECK(f.s.faultSnapshot(&snap));
        CHECK_EQ(snap.reason, static_cast<uint32_t>(sched::FaultReason::HangStage1));
        CHECK_EQ(snap.stage, 1u);
        CHECK(snap.laterEvents >= 1u);
    }

    // Stage 3: a full hangMs after the kill-all -> soft reset. The generation must already be bumped when
    // restartQueue reports lost submissions, and the lost range must be tagged with the old generation.
    phx_os_sim_advance(os, 99000000);
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.resets, 0u);
    phx_os_sim_advance(os, 2000000);
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.resets, 1u);
    CHECK_EQ(f.h.lost.size(), 1u);
    CHECK_EQ(f.h.lost[0], guilty.seq);         // only the stuck compute submission was lost
    CHECK(f.h.lost.end() == std::find(f.h.lost.begin(), f.h.lost.end(), innocent.seq));
    CHECK(f.h.lost.end() == std::find(f.h.lost.begin(), f.h.lost.end(), innocent2.seq));
    CHECK(f.h.sawLost);
    CHECK_EQ(f.h.genAtReset, gen0);            // hardware reset callback runs before the generation bump
    CHECK_EQ(f.h.genAtLost, gen0 + 1u);        // bump happens BEFORE queue restart / lost callbacks
    CHECK_EQ(f.s.generation, gen0 + 1u);
    CHECK_EQ(f.s.result(guilty), Status::Faulted);
    CHECK_EQ(f.s.resultLockFree(guilty), Status::StaleHandle);
    CHECK_EQ(f.s.result(innocent), Status::Ok);   // completed before reset: still Ok
    CHECK_EQ(f.s.result(innocent2), Status::Ok);
    {
        sched::Fault snap{};
        CHECK(f.s.faultSnapshot(&snap));
        CHECK_EQ(snap.reason, static_cast<uint32_t>(sched::FaultReason::HangStage1));
        CHECK_EQ(snap.seq, guilty.seq);
        CHECK(snap.laterEvents >= 3u);         // stage 2 + stage 3 + reset capture attempt
    }

    // Both queues recover after the reset: fresh submissions complete and no further kills/resets fire.
    const sched::Ticket gNew = f.submit(1, false, 1, 7001);
    const sched::Ticket iNew = f.submit(2, true, 1, 100);
    CHECK_EQ(gNew.generation, gen0 + 1u);
    CHECK_EQ(iNew.generation, gen0 + 1u);
    f.finish(0, gNew.seq);
    f.finish(1, iNew.seq);
    f.retire();
    CHECK_EQ(f.s.result(gNew), Status::Ok);
    CHECK_EQ(f.s.result(iNew), Status::Ok);
    phx_os_sim_advance(os, 500000000);
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.kills.size(), 2u);
    CHECK_EQ(f.h.resets, 1u);

    f.teardown();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
    printf("  selective VMID kill + innocent client + stage machine/snapshot: OK\n");
}

// ---- 2. fence progress clears watchdog escalation bookkeeping (stale killedSeq/killedAll regression) ------------
void testWatchdogProgressClearsEscalation() {
    phx_os_ctx *os = makeHangOs();
    SchedFixture f;
    f.init(os);
    f.s.hangMs = 100;
    f.giveSpace(1);

    f.s.tick(phx_os_time_ns(os));   // idle clock arm
    const sched::Ticket a = f.submit(1, true, 1, 11);
    f.s.tick(phx_os_time_ns(os));
    phx_os_sim_advance(os, 101000000);
    f.s.tick(phx_os_time_ns(os));              // stage 1
    CHECK_EQ(f.h.kills.size(), 1u);
    CHECK(!f.h.kills[0].all);
    phx_os_sim_advance(os, 101000000);
    f.s.tick(phx_os_time_ns(os));              // stage 2 (kill all)
    CHECK_EQ(f.h.kills.size(), 2u);
    CHECK(f.h.kills[1].all);
    CHECK(f.s.q[1].killedAll);
    CHECK_EQ(f.s.q[1].killedSeq, a.seq);

    // Partial progress: the fence moves (the submission completes) before stage 3. The tick must reset the
    // escalation state; before the fix killedSeq/killedAll survived the progress branch.
    f.finish(1, a.seq);
    f.retire();
    phx_os_sim_advance(os, 10000000);
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.kills.size(), 2u);
    CHECK_EQ(f.h.resets, 0u);
    CHECK_EQ(f.s.q[1].killedSeq, 0u);
    CHECK(!f.s.q[1].killedAll);
    CHECK_EQ(f.s.result(a), Status::Ok);

    // A later, fresh hang must start over at stage 1 (single-VMID kill), not inherit the previous stage.
    const sched::Ticket b = f.submit(1, true, 1, 11);
    f.s.tick(phx_os_time_ns(os));
    phx_os_sim_advance(os, 101000000);
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.kills.size(), 3u);
    CHECK(!f.h.kills[2].all);
    CHECK_EQ(f.h.kills[2].vmid, f.s.lender->vmidOf(1));
    CHECK_EQ(f.s.q[1].killedSeq, b.seq);
    CHECK(!f.s.q[1].killedAll);
    f.finish(1, b.seq);
    f.retire();
    CHECK_EQ(f.s.result(b), Status::Ok);

    f.teardown();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
    printf("  watchdog progress clears escalation bookkeeping: OK\n");
}

// ---- 3. concurrent result()/resultLockFree() vs repeated softReset(): no lost ticket may ever read Ok -----------
void testConcurrentResultResetRace() {
    phx_os_ctx *os = makeHangOs();
    SchedFixture f;
    f.init(os);
    f.s.hangMs = 100;
    f.giveSpace(1);
    f.giveSpace(2);

    constexpr uint32_t kMaxTickets = 512;
    constexpr uint32_t kRounds = 160;
    std::vector<sched::Ticket> tickets(kMaxTickets);
    std::atomic<uint32_t> count{0};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> badOk{0}, badOther{0}, reads{0};

    std::vector<std::thread> readers;
    for (int k = 0; k < 2; k++) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_acquire)) {
                const uint32_t n = count.load(std::memory_order_acquire);
                for (uint32_t i = 0; i < n; i++) {
                    const sched::Ticket t = tickets[i];
                    const Status r1 = f.s.result(t);
                    if (r1 == Status::Ok) badOk.fetch_add(1, std::memory_order_relaxed);
                    else if (r1 != Status::Busy && r1 != Status::Faulted && r1 != Status::StaleHandle)
                        badOther.fetch_add(1, std::memory_order_relaxed);
                    const Status r2 = f.s.resultLockFree(t);
                    if (r2 == Status::Ok) badOk.fetch_add(1, std::memory_order_relaxed);
                    else if (r2 != Status::Busy && r2 != Status::StaleHandle)
                        badOther.fetch_add(1, std::memory_order_relaxed);
                    reads.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (uint32_t r = 0; r < kRounds; r++) {
        const sched::Ticket a = f.submit(1, true, 1, 500);
        const sched::Ticket b = f.submit(2, false, 1, 600);
        const uint32_t idx = count.load(std::memory_order_relaxed);
        CHECK(idx + 2 <= kMaxTickets);
        tickets[idx] = a;
        tickets[idx + 1] = b;
        count.store(idx + 2, std::memory_order_release);
        CHECK_EQ(f.s.softReset(), Status::Ok);
    }
    stop.store(true, std::memory_order_release);
    for (auto &t : readers) t.join();

    CHECK_EQ(badOk.load(), 0u);
    CHECK_EQ(badOther.load(), 0u);
    CHECK(reads.load() > 0u);
    CHECK_EQ(f.h.resets, kRounds);
    CHECK_EQ(f.s.generation, kRounds);

    // Every ticket was dropped by a reset; the recent ones are Faulted and the evicted older ones StaleHandle.
    const uint32_t n = count.load(std::memory_order_acquire);
    uint32_t faulted = 0, stale = 0;
    for (uint32_t i = 0; i < n; i++) {
        const Status st = f.s.result(tickets[i]);
        CHECK(st != Status::Ok && st != Status::Busy);
        if (st == Status::Faulted) faulted++;
        else if (st == Status::StaleHandle) stale++;
        else CHECK(false);
        CHECK_EQ(f.s.resultLockFree(tickets[i]), Status::StaleHandle);
    }
    CHECK(faulted >= 8u);
    CHECK(stale > 0u);
    CHECK_EQ(f.h.lost.size(), kRounds * 2u);

    f.teardown();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
    printf("  concurrent result vs softReset race: OK (%llu reads, %u faulted, %u stale)\n",
           (unsigned long long)reads.load(), faulted, stale);
}

// ---- 4. client wait-timeout capture when the watchdog is disabled (no confirmation path) ------------------------
void testWaitTimeoutCaptureWhenWatchdogOff() {
    phx_os_ctx *os = makeHangOs();
    SchedFixture f;
    f.init(os);
    f.s.hangMs = 0;
    f.giveSpace(1);
    f.h.namePid = 42;
    snprintf(f.h.name, sizeof(f.h.name), "Waiter");

    const uint32_t gen0 = f.s.generation;
    // A completed fence (even before retirement pops it) is a healthy short wait, not a fault.
    const sched::Ticket done = f.submit(1, false, 1, 42);
    f.finish(0, done.seq);
    f.s.noteWaitTimeout(done.seq, 42);
    CHECK_EQ(f.s.clientWaitTimeouts, 0);
    CHECK(!f.s.faultValid());

    const sched::Ticket t = f.submit(1, false, 1, 42);
    f.s.noteWaitTimeout(t.seq, 42);
    CHECK_EQ(f.s.clientWaitTimeouts, 1);
    sched::WaitTimeout w{};
    CHECK(f.s.waitTimeoutSnapshot(&w));
    CHECK_EQ(w.seq, t.seq);
    CHECK_EQ(w.pid, 42);
    CHECK_EQ(w.queue, 0u);
    CHECK_EQ(w.generation, gen0);
    sched::Fault snap{};
    CHECK(f.s.faultSnapshot(&snap));
    CHECK_EQ(snap.reason, static_cast<uint32_t>(sched::FaultReason::WaitTimeout));
    CHECK_EQ(snap.stage, 0u);
    CHECK_EQ(snap.queue, 0u);
    CHECK_EQ(snap.pid, 42);
    CHECK_EQ(snap.seq, t.seq);
    CHECK_EQ(snap.vmid, f.s.lender->vmidOf(1));
    CHECK(strcmp(snap.name, "Waiter") == 0);

    // Watchdog disabled: a long tick does nothing; reset recovers and retains the captured cause.
    phx_os_sim_advance(os, 1000000000);
    f.s.tick(phx_os_time_ns(os));
    CHECK_EQ(f.h.kills.size(), 0u);
    CHECK_EQ(f.h.resets, 0u);
    CHECK_EQ(f.s.softReset(), Status::Ok);
    CHECK_EQ(f.s.result(t), Status::Faulted);
    CHECK_EQ(f.s.result(done), Status::Ok);
    sched::Fault snap2{};
    CHECK(f.s.faultSnapshot(&snap2));
    CHECK_EQ(snap2.reason, static_cast<uint32_t>(sched::FaultReason::WaitTimeout));
    CHECK_EQ(snap2.laterEvents, 1u);

    f.teardown();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(os, &objs, &bytes);
    CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
    phx_os_ctx_destroy(os);
    printf("  client wait-timeout capture (watchdog off): OK\n");
}

} // namespace

int main() {
    testSelectiveKillAndInnocentClient();
    testWatchdogProgressClearsEscalation();
    testConcurrentResultResetRace();
    testWaitTimeoutCaptureWhenWatchdogOff();
    printf("test_item74_hang_recovery: OK\n");
    return 0;
}
