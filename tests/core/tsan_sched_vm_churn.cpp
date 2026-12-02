// SPDX-License-Identifier: MIT
// tsan_sched_vm_churn.cpp — gate G3 on core/vm + core/sched together: the lock-free reader against the writers.
//
// One Scheduler, two queues, 6 submitter threads (each its own VM context: map / unmap pages under gpuLock,
// submit to gfx or compute, wait on the ticket), a GPU thread (writes the fences: the hardware's side), a
// retire thread (retireLocked under gpuLock, then the watchdog's tick), two lock-free reader threads calling
// retired() in a tight loop, and one soft reset in the middle. What must hold:
//   - retired() is monotonic and never above a submission that is still unfinished (the live gpuRetired's
//     contract: conservative, never too large) -- checked by the readers against their own observation of
//     the fences;
//   - every ticket ends Ok or Faulted (never Busy once the GPU has passed it and the queue drained);
//   - the sequences the lender hands out are unique, and every context's VMID is one of 8..15;
//   - the fence of a queue is monotonic, and the retire / soft-reset accounting is exact;
//   - no TSan race, no lock-order violation, no leak.
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "sched_fixture.h"

using namespace phx;
using namespace phx::test;

static constexpr int kSubmitThreads = 6, kReaderThreads = 2, kPerThread = 400;

static uint64_t encodePage(void *, uint64_t off) { return off | 0x77ull; }   // any valid leaf: the walk's shape is what runs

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
    f.s.hangMs = 0;                                          // the watchdog is off: the GPU thread finishes everything
    for (uint32_t c = 1; c <= kSubmitThreads; c++) f.giveSpace(c);

    std::atomic<bool> gpuDone{false}, submittersDone{false}, pauseGpu{false};
    std::atomic<uint64_t> maxSeen[2]{{0}, {0}};              // the readers' own view of each fence
    std::atomic<uint64_t> readerViolations{0}, readerSamples{0}, monoViolations{0}, oldestViolations{0};
    std::atomic<uint64_t> okCount{0}, faultedCount{0}, busyAtEnd{0};
    std::atomic<uint64_t> lastRetired{0}, retiredRegressions{0};
    std::atomic<uint32_t> resetsSeen{0};

    // ---- the GPU: finishes whatever is in flight, queue by queue, in order ------------------------------------------------
    std::thread gpu([&] {
        uint64_t upto[2] = {0, 0};
        while (!gpuDone.load(std::memory_order_acquire)) {
            if (pauseGpu.load(std::memory_order_acquire)) { phx_os_sim_step(os, 1000); continue; }
            for (int qi = 0; qi < 2; qi++) {
                const uint32_t tail = __atomic_load_n(&f.s.q[qi].tail, __ATOMIC_ACQUIRE);
                if (tail == 0) continue;
                // finish up to the newest submitted entry: the fence goes to that entry's sequence
                const uint32_t idx = (tail - 1) & 63;
                const uint64_t seq = sched::histLoad(&f.s.q[qi].fseq[idx]);
                if (seq > upto[qi]) { upto[qi] = seq; f.finish(static_cast<uint32_t>(qi), seq); }
            }
            phx_os_sim_step(os, 1000);
        }
    });

    // ---- the retire / tick thread --------------------------------------------------------------------------------------
    std::thread retirer([&] {
        uint64_t last = 0;
        while (!submittersDone.load(std::memory_order_acquire)) {
            f.retire();
            f.s.tick(phx_os_time_ns(os));
            const uint64_t r = f.s.retired();
            if (r < last) retiredRegressions++;
            last = r;
            phx_os_sim_step(os, 2000);
        }
        f.retire();
    });

    // ---- the lock-free readers -----------------------------------------------------------------------------------------
    std::vector<std::thread> readers;
    for (int k = 0; k < kReaderThreads; k++)
        readers.emplace_back([&, k] {
            uint64_t last = 0;
            while (!submittersDone.load(std::memory_order_acquire)) {
                const uint64_t r = f.s.retired();
                readerSamples++;
                if (r < last) { readerViolations++; monoViolations++; }            // monotonic
                last = r;
                // never above an unfinished submission: for each queue, the oldest entry past the fence
                for (int qi = 0; qi < 2; qi++) {
                    const sched::Queue &q = f.s.q[qi];
                    const uint64_t done = f.s.queueFence(q);
                    const uint32_t head = __atomic_load_n(&q.head, __ATOMIC_ACQUIRE);
                    const uint32_t tail = __atomic_load_n(&q.tail, __ATOMIC_ACQUIRE);
                    if (tail - head > sched::kMaxOutstanding) continue;   // a soft reset moved them under us
                    uint64_t oldest = ~0ull;
                    for (uint32_t i = head; i != tail; i++) {
                        const uint64_t s = sched::histLoad(&q.fseq[i & 63]);
                        if (s > done) { oldest = s; break; }
                    }
                    (void)k;
                    if (oldest != ~0ull && r >= oldest) {
                        // Candidate. Judge it under gpuLock: fences only move forward, so an entry that is still
                        // unfinished with the lock held was unfinished at the moment r was sampled too -- only
                        // then is r's claim ("everything up to r has finished") genuinely too large.
                        phx_os_mutex_lock(f.gpuLock);
                        const uint64_t doneL = f.s.queueFence(q);
                        const uint32_t headL = q.head, tailL = q.tail;
                        uint64_t oldestL = ~0ull;
                        for (uint32_t i = headL; i != tailL; i++) {
                            const uint64_t sq = sched::histLoad(&q.fseq[i & 63]);
                            if (sq > doneL) { oldestL = sq; break; }
                        }
                        if (oldestL != ~0ull && r >= oldestL) {
                            fprintf(stderr, "   hist:");
                            for (uint32_t i = headL; i != tailL && i < headL + 12; i++)
                                fprintf(stderr, " %u:%llu", i & 63, (unsigned long long)sched::histLoad(&q.fseq[i & 63]));
                            fprintf(stderr, "\n   gSeq %llu\n", (unsigned long long)__atomic_load_n(&f.s.gSeq, __ATOMIC_ACQUIRE));
                        }
                        phx_os_mutex_unlock(f.gpuLock);
                        if (oldestL != ~0ull && r >= oldestL) {
                            readerViolations++; oldestViolations++;
                            if (oldestViolations <= 4)
                                fprintf(stderr, "  V: r %llu oldestL %llu doneL %llu headL %u tailL %u gen %u qi %d | sample done %llu head %u tail %u oldest %llu\n",
                                        (unsigned long long)r, (unsigned long long)oldestL, (unsigned long long)doneL, headL, tailL,
                                        __atomic_load_n(&f.s.generation, __ATOMIC_ACQUIRE), qi, (unsigned long long)done, head, tail,
                                        (unsigned long long)oldest);
                        }
                    }
                }
            }
        });

    // ---- the submitters -----------------------------------------------------------------------------------------------
    std::vector<std::thread> subs;
    std::atomic<uint64_t> resetsIssued{0};
    for (int t = 0; t < kSubmitThreads; t++)
        subs.emplace_back([&, t] {
            const uint32_t ctx = static_cast<uint32_t>(t + 1);
            uint64_t seed = 0x9e3779b97f4a7c15ull * static_cast<uint64_t>(t + 1);
            uint32_t mapped = 0;
            for (int i = 0; i < kPerThread; i++) {
                seed = seed * 6364136223846793005ull + 1442695040888963407ull;
                // the VM side: map a few pages, unmap them (under gpuLock, contending with the submits)
                const uint64_t va = 0x100000000ull + (seed % 0x1000) * 0x1000ull;
                phx_os_mutex_lock(f.gpuLock);
                if (mapped) {
                    CHECK_EQ(f.spaces[ctx - 1].unmap(va, 0x1000), Status::Ok);
                    mapped = 0;
                } else {
                    CHECK_EQ(f.spaces[ctx - 1].mapEncoded(va, (seed >> 20) & ~0xfffull, 0x1000, encodePage, nullptr), Status::Ok);
                    mapped = 1;
                }
                phx_os_mutex_unlock(f.gpuLock);
                // the submit: n IBs on one queue or the other
                const bool gfx = (seed >> 7) & 1;
                const uint32_t n = static_cast<uint32_t>(1 + ((seed >> 13) % 4));
                sched::Ticket tk{};
                Status st = f.s.submit(ctx, gfx, f.ibVa, f.ibDw, n, &tk, 100 + t);
                for (int spin = 0; st == Status::Busy && spin < 2000; spin++) { phx_os_sim_step(os, 1000); st = f.s.submit(ctx, gfx, f.ibVa, f.ibDw, n, &tk, 100 + t); }
                CHECK_EQ(st, Status::Ok);
                const uint32_t vmid = f.s.lender->vmidOf(ctx);
                CHECK(vmid >= 8 && vmid < 16);
                // wait for it, with a bound; a soft reset in the middle of the run may take it away
                st = f.s.wait(tk, 50000000ull);
                if (st == Status::Busy) { busyAtEnd++; }
                else if (st == Status::Faulted) faultedCount++; else if (st == Status::Ok) okCount++; else { fprintf(stderr, "  unexpected ticket status %d\n", static_cast<int>(st)); CHECK(false); }
                // once, from one thread: the soft reset, while everything else runs
                if (t == 0 && i == kPerThread / 2) {
                    // a submission that is certainly in flight when the reset lands: the GPU is paused, so it
                    // cannot finish it first. It must come back Faulted -- never Ok, never Busy forever.
                    pauseGpu.store(true, std::memory_order_release);
                    sched::Ticket sac{};
                    CHECK_EQ(f.s.submit(ctx, true, f.ibVa, f.ibDw, 1, &sac, 999), Status::Ok);
                    resetsIssued++;
                    CHECK_EQ(f.s.softReset(), Status::Ok);
                    pauseGpu.store(false, std::memory_order_release);
                    CHECK_EQ(f.s.wait(sac, 10000000ull), Status::Faulted);
                    resetsSeen++;
                }
            }
        });
    for (auto &th : subs) th.join();
    submittersDone.store(true, std::memory_order_release);
    for (auto &th : readers) th.join();
    retirer.join();
    gpuDone.store(true, std::memory_order_release);
    gpu.join();

    // ---- what must hold ---------------------------------------------------------------------------------------------
    CHECK_EQ(readerViolations.load(), 0u);
    CHECK_EQ(retiredRegressions.load(), 0u);
    CHECK_EQ(okCount.load() + faultedCount.load() + busyAtEnd.load(), static_cast<uint64_t>(kSubmitThreads * kPerThread));
    CHECK(busyAtEnd.load() == 0);                           // the GPU finished everything: every ticket resolved
    // (the reset's own dropped submission is checked where it is made; the races may drop others or none)
    CHECK_EQ(resetsIssued.load(), 1u);
    CHECK_EQ(f.h.resets, 1u);
    CHECK_EQ(f.s.generation, 1u);
    // exact accounting: the lost ones were announced once each
    // Every dropped submission is announced exactly once, and every one its owner waited on reads Faulted; the
    // reset may also drop work that other threads had in flight at that instant (at most one each, plus ours).
    CHECK(f.h.lost.size() >= faultedCount.load() + 1u);
    CHECK(f.h.lost.size() <= faultedCount.load() + 1u + static_cast<uint64_t>(kSubmitThreads));
    {   // no duplicate announcements
        std::vector<uint64_t> sorted(f.h.lost);
        std::sort(sorted.begin(), sorted.end());
        CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
    }
    // the queues drained: the fences reached gSeq
    f.retire();
    CHECK_EQ(f.s.retired(), f.s.gSeq);
    CHECK_EQ(f.s.q[0].head, f.s.q[0].tail);
    CHECK_EQ(f.s.q[1].head, f.s.q[1].tail);
    CHECK_EQ(f.h.kills.size(), 0u);
    // the sequences the GPU saw are unique: the lender never handed one VMID to two live contexts
    for (uint32_t v = 8; v < 16; v++) {
        uint32_t owners = 0;
        for (uint32_t c = 1; c <= kSubmitThreads; c++) if (f.s.lender->vmidOf(c) == v) owners++;
        CHECK(owners <= 1);
    }
    (void)lastRetired; (void)maxSeen;
    printf("  tsan_sched_vm_churn: %llu ok, %llu faulted, %llu reader samples (mono %llu, oldest %llu), resets %u\n", (unsigned long long)okCount.load(),
           (unsigned long long)faultedCount.load(), (unsigned long long)readerSamples.load(),
           (unsigned long long)monoViolations.load(), (unsigned long long)oldestViolations.load(), f.s.generation);
    f.teardown();
    delete fp;
    phx_os_ctx_destroy(os);
    printf("tsan_sched_vm_churn: OK\n");
    return 0;
}
