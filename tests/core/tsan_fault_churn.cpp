// SPDX-License-Identifier: MIT
// tsan_fault_churn.cpp — gate G3 on the first-fault publication: the lock-free reader against the writers.
//
// One Scheduler with the watchdog DISABLED (hangMs = 0), so a matched client budget timeout publishes the fault
// snapshot -- exactly the configuration where a plain `fault = f` (including its valid field) used to race a
// lock-free atomic load of that same field. The threads:
//   * submitters: submit, call noteWaitTimeout with the exact ticket and pid, wait, repeat -- some timeouts are
//     matched, some are healthy short waits (the GPU thread already moved the fence), some find no history entry
//     because a reset took it away;
//   * a GPU thread writing the fences, a retire/tick thread, and a soft-reset thread: the reset's capture-before-
//     callback path runs concurrently with everything else (its hardware callback probes faultValid() and
//     faultSnapshot());
//   * two readers: faultValid() in a tight loop (the lock-free publication word), and faultSnapshot() /
//     waitTimeoutSnapshot() copies under gpuLock.
// What must hold:
//   - faultValid() never becomes false once true (the publication is monotone);
//   - every copied snapshot is self-consistent: valid == 1, reason inside the enum, and the wait-timeout count is
//     monotone across the reader's samples;
//   - the deterministic first capture (made before the churn starts, while the GPU is paused) is seen by both
//     readers and is never rewritten -- the retained reason stays WaitTimeout whatever the later resets do;
//   - no TSan race, no lock-order violation, no leak.
#include <atomic>
#include <thread>
#include <vector>

#include "sched_fixture.h"

using namespace phx;
using namespace phx::test;

static constexpr int kSubmitters = 4, kPerThread = 250;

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

    SchedFixture *fp = new SchedFixture();
    SchedFixture &f = *fp;
    f.init(os);
    f.s.hangMs = 0;                                          // disabled: a matched timeout publishes
    for (uint32_t c = 1; c <= kSubmitters; c++) f.giveSpace(c);

    std::atomic<bool> gpuDone{false}, submittersDone{false}, pauseGpu{true};   // paused for the first capture
    std::atomic<uint32_t> pauseAcks{0};
    std::atomic<uint64_t> submitCount{0}, okCount{0}, faultedCount{0}, busyCount{0}, staleCount{0};
    std::atomic<uint64_t> readerSamples{0}, snapshotSamples{0}, waitSamples{0};
    std::atomic<uint64_t> validFlips{0}, reasonViolations{0}, countRegressions{0}, sawValid{0};
    std::atomic<uint32_t> resetsDone{0};

    // ---- the readers first: they must observe the deterministic capture appear -------------------------------------------
    std::vector<std::thread> readers;
    for (int k = 0; k < 2; k++)
        readers.emplace_back([&, k] {
            bool lastValid = false;
            int32_t lastCount = 0;
            while (!submittersDone.load(std::memory_order_acquire)) {
                const bool v = f.s.faultValid();
                readerSamples++;
                if (lastValid && !v) validFlips++;
                if (v) sawValid++;
                lastValid = v;
                if (v) {
                    sched::Fault snap{};
                    if (f.s.faultSnapshot(&snap)) {
                        snapshotSamples++;
                        if (snap.valid != 1u || snap.reason > static_cast<uint32_t>(sched::FaultReason::SoftReset))
                            reasonViolations++;
                    }
                }
                sched::WaitTimeout w{};
                if (f.s.waitTimeoutSnapshot(&w)) {
                    waitSamples++;
                    const int32_t now = __atomic_load_n(&f.s.clientWaitTimeouts, __ATOMIC_ACQUIRE);
                    if (now < lastCount) countRegressions++;
                    lastCount = now;
                    if (w.count == 0 || w.queue > 1u) countRegressions++;
                }
                (void)k;
            }
        });

    // ---- the GPU: finishes whatever is in flight (and stays quiet while paused) ------------------------------------------
    std::thread gpu([&] {
        uint64_t upto[2] = {0, 0};
        while (!gpuDone.load(std::memory_order_acquire)) {
            if (pauseGpu.load(std::memory_order_acquire)) {
                pauseAcks.fetch_add(1, std::memory_order_release);
                phx_os_sim_step(os, 1000);
                continue;
            }
            for (int qi = 0; qi < 2; qi++) {
                const uint32_t tail = __atomic_load_n(&f.s.q[qi].tail, __ATOMIC_ACQUIRE);
                if (tail == 0) continue;
                const uint64_t seq = sched::histLoad(&f.s.q[qi].fseq[(tail - 1) & 63]);
                if (seq > upto[qi]) { upto[qi] = seq; f.finish(static_cast<uint32_t>(qi), seq); }
            }
            phx_os_sim_step(os, 1000);
        }
    });

    // ---- the deterministic first capture, with the GPU paused -----------------------------------------------
    {
        sched::Ticket t{};
        CHECK_EQ(f.s.submit(1, false, f.ibVa, f.ibDw, 1, &t, 777), Status::Ok);
        CHECK(t.seq > 0);
        f.s.noteWaitTimeout(t.seq, 777);                     // fence cannot have moved: paused GPU
        CHECK(f.s.faultValid());
        CHECK_EQ(__atomic_load_n(&f.s.clientWaitTimeouts, __ATOMIC_ACQUIRE), 1);
        sched::Fault snap{};
        CHECK(f.s.faultSnapshot(&snap));
        CHECK_EQ(snap.reason, static_cast<uint32_t>(sched::FaultReason::WaitTimeout));
        CHECK_EQ(snap.seq, t.seq);
        CHECK_EQ(snap.pid, 777);
        pauseGpu.store(false, std::memory_order_release);
    }

    // ---- the retire / tick thread --------------------------------------------------------------------------------------
    std::thread retirer([&] {
        while (!submittersDone.load(std::memory_order_acquire)) {
            f.retire();
            f.s.tick(phx_os_time_ns(os));
            phx_os_sim_step(os, 2000);
        }
        f.retire();
    });

    // ---- the reset thread: capture-before-callback races everything ----------------------------------------------------
    std::thread resetter([&] {
        while (!submittersDone.load(std::memory_order_acquire)) {
            pauseGpu.store(true, std::memory_order_release);
            const uint32_t ack0 = pauseAcks.load(std::memory_order_acquire);
            for (int i = 0; i < 16 && pauseAcks.load(std::memory_order_acquire) == ack0; i++) phx_os_sim_step(os, 100);
            CHECK_EQ(f.s.softReset(), Status::Ok);
            resetsDone++;
            pauseGpu.store(false, std::memory_order_release);
            phx_os_sim_step(os, 5000);
        }
    });

    // ---- the submitters ------------------------------------------------------------------------------------------------
    std::vector<std::thread> subs;
    for (int t = 0; t < kSubmitters; t++)
        subs.emplace_back([&, t] {
            const uint32_t ctx = static_cast<uint32_t>(t + 1);
            const int32_t pid = 100 + t;
            uint64_t seed = 0x9e3779b97f4a7c15ull * static_cast<uint64_t>(t + 1);
            for (int i = 0; i < kPerThread; i++) {
                seed = seed * 6364136223846793005ull + 1442695040888963407ull;
                const bool gfx = (seed >> 7) & 1;
                const uint32_t n = static_cast<uint32_t>(1 + ((seed >> 13) % 4));
                sched::Ticket tk{};
                Status st = f.s.submit(ctx, gfx, f.ibVa, f.ibDw, n, &tk, pid);
                for (int spin = 0; st == Status::Busy && spin < 2000; spin++) {
                    phx_os_sim_step(os, 1000);
                    st = f.s.submit(ctx, gfx, f.ibVa, f.ibDw, n, &tk, pid);
                }
                CHECK_EQ(st, Status::Ok);
                submitCount++;
                // The exact client budget timeout: usually matched (paused/racing fence), sometimes healthy.
                f.s.noteWaitTimeout(tk.seq, pid);
                st = f.s.wait(tk, 20000000ull);
                if (st == Status::Busy) {
                    busyCount++;
                    f.s.noteWaitTimeout(tk.seq, pid);        // still waiting when the budget expired
                } else if (st == Status::Faulted) faultedCount++;
                else if (st == Status::Ok) okCount++;
                else if (st == Status::StaleHandle) staleCount++;
                else { fprintf(stderr, "  unexpected ticket status %d\n", static_cast<int>(st)); CHECK(false); }
            }
        });
    for (auto &th : subs) th.join();
    submittersDone.store(true, std::memory_order_release);
    for (auto &th : readers) th.join();
    retirer.join();
    resetter.join();
    gpuDone.store(true, std::memory_order_release);
    gpu.join();

    // ---- what must hold ---------------------------------------------------------------------------------------------
    CHECK_EQ(validFlips.load(), 0u);                          // the publication never un-publishes
    CHECK_EQ(reasonViolations.load(), 0u);                    // every copied snapshot is self-consistent
    CHECK_EQ(countRegressions.load(), 0u);
    CHECK(sawValid.load() > 0);                               // both readers saw the deterministic capture
    CHECK(snapshotSamples.load() > 0);
    CHECK(waitSamples.load() > 0);
    CHECK_EQ(submitCount.load(), static_cast<uint64_t>(kSubmitters) * kPerThread);
    CHECK_EQ(okCount.load() + faultedCount.load() + busyCount.load() + staleCount.load(),
             static_cast<uint64_t>(kSubmitters) * kPerThread);
    CHECK(resetsDone.load() > 0);                             // the reset path really ran
    CHECK_EQ(f.h.resets, static_cast<uint64_t>(resetsDone.load()));
    // The first deterministic capture is retained: later matched timeouts count themselves, the reset never
    // rewrites the cause.
    sched::Fault last{};
    CHECK(f.s.faultSnapshot(&last));
    CHECK_EQ(last.reason, static_cast<uint32_t>(sched::FaultReason::WaitTimeout));
    CHECK_EQ(last.pid, 777);
    const int32_t timeouts = __atomic_load_n(&f.s.clientWaitTimeouts, __ATOMIC_ACQUIRE);
    CHECK(timeouts >= 1);
    const uint32_t laterEvents = last.laterEvents;
    f.teardown();
    delete fp;
    phx_os_ctx_destroy(os);
    printf("  tsan_fault_churn: %llu submits (%llu ok, %llu faulted, %llu busy, %llu stale), %u resets,"
           " %llu reader samples, %llu snapshots, %llu wait records, timeouts %d, laterEvents %u\n",
           (unsigned long long)submitCount.load(), (unsigned long long)okCount.load(),
           (unsigned long long)faultedCount.load(), (unsigned long long)busyCount.load(),
           (unsigned long long)staleCount.load(), resetsDone.load(), (unsigned long long)readerSamples.load(),
           (unsigned long long)snapshotSamples.load(), (unsigned long long)waitSamples.load(),
           timeouts, laterEvents);
    printf("tsan_fault_churn: OK\n");
    return 0;
}
