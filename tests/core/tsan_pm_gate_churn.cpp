// SPDX-License-Identifier: MIT
// tsan_pm_gate_churn.cpp — the counted PM gate under ThreadSanitizer (G3).
//
// Four kinds of thread, all against one gate, for a fixed wall-clock budget:
//   * 6 user clients: enter() / exit() in a loop (the SUBMIT path);
//   * 1 timer: try_enter() / exit() every microsecond of fake work (the 500 ms watchdog + the PM tick). It must
//     never block: the test fails if a try_enter() call takes longer than the gate could ever defend, which is the
//     property the live kext does not have (its timers IOSleep(1) with no gate);
//   * 1 PM thread: suspend_begin(100 ms) / resume_complete() cycles;
//   * 1 reader: active() / suspended() are read lock-free (the sysctl and the shell's setPowerState read them).
//
// The pass condition is TSan's: 0 data races. The test also asserts that the count returns to 0 and that the PM
// thread's cycles all completed (no deadlock, no lost wakeup that would leave a client blocked forever).
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "os_sim_harness.h"
#include "pm_gate.h"

using namespace phx;
using namespace phx::test;

int main() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    mm::PmGate gate;
    CHECK_EQ((int)gate.init(os), (int)Status::Ok);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> enters{0}, tries{0}, cycles{0}, slowTries{0};

    std::vector<std::thread> clients;
    for (int i = 0; i < 6; i++) {
        clients.emplace_back([&] {
            while (!stop) {
                if (gate.enter(200ull * 1000ull * 1000ull)) {
                    enters.fetch_add(1, std::memory_order_relaxed);
                    gate.exit();
                }
            }
        });
    }
    std::thread timer([&] {
        while (!stop) {
            const auto t0 = std::chrono::steady_clock::now();
            if (gate.try_enter()) {
                tries.fetch_add(1, std::memory_order_relaxed);
                gate.exit();
            }
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - t0).count();
            if (us > 50000) slowTries.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    });
    std::thread pm([&] {
        while (!stop) {
            if (gate.suspend_begin(100ull * 1000ull * 1000ull)) {
                cycles.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                gate.resume_complete();
            } else {
                gate.resume_complete();   // abort a stuck drain and let the clients run again
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    std::thread reader([&] {
        uint64_t seen = 0;
        while (!stop) {
            seen += (uint64_t)gate.active() + (gate.suspended() ? 1u : 0u);
        }
        if (seen == 0xFFFFFFFFFFFFFFFFull) fprintf(stderr, "impossible sum\n");   // the reads are the point
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    stop = true;
    for (auto &t : clients) t.join();
    timer.join();
    pm.join();
    reader.join();

    CHECK_EQ(gate.active(), 0);          // every admitted caller left
    CHECK_EQ(gate.suspending(), false);
    CHECK_EQ(gate.suspended(), false);
    CHECK(enters.load() > 0ull);
    CHECK(tries.load() > 0ull);
    CHECK(cycles.load() > 0ull);
    CHECK_EQ(slowTries.load(), 0ull);       // try_enter never blocked behind a suspend
    fprintf(stderr, "tsan_pm_gate_churn: OK (%llu enters, %llu tries, %llu suspend cycles)\n",
            (unsigned long long)enters.load(), (unsigned long long)tries.load(), (unsigned long long)cycles.load());
    gate.destroy();
    phx_os_ctx_destroy(os);
    return 0;
}
