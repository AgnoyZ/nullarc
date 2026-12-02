// SPDX-License-Identifier: MIT
// test_pm_gate.cpp — the counted PM admission gate (G2, ASan + UBSan).
//
// What is proven here, one property per test:
//   * enter/exit count, and the count returns to 0;
//   * try_enter refuses while the gate is suspending or suspended -- the watchdog / PM-tick contract: NEVER block;
//   * suspend_begin() drains an in-flight caller and does not return before it left;
//   * a blocked enter() is released by resume_complete() and is then counted;
//   * suspend_begin(timeout) returns false with a caller still inside and leaves the gate closed (the shell can
//     retry or abort), and a drain after that caller leaves succeeds;
//   * a timed-out suspend_begin() is recoverable: the shell calls resume_complete() as its abort path, which
//     reopens the gate (no permanent wedge) even while the stuck caller is still inside;
//   * no lock is leaked: the sim's mutex registry is empty after destroy.
#include <atomic>
#include <chrono>
#include <thread>

#include "os_sim_harness.h"
#include "pm_gate.h"

using namespace phx;
using namespace phx::test;

static phx_os_ctx *makeCtx() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    return os;
}

static void testEnterExit() {
    phx_os_ctx *os = makeCtx();
    mm::PmGate gate;
    CHECK_EQ((int)gate.init(os), (int)Status::Ok);
    CHECK(!gate.suspended());
    CHECK_EQ(gate.active(), 0);
    CHECK(gate.enter());
    CHECK(gate.enter());
    CHECK_EQ(gate.active(), 2);
    gate.exit();
    CHECK_EQ(gate.active(), 1);
    gate.exit();
    CHECK_EQ(gate.active(), 0);
    // try_enter is the timer path: admitted when open
    CHECK(gate.try_enter());
    CHECK_EQ(gate.active(), 1);
    gate.exit();
    CHECK_EQ(gate.active(), 0);
    gate.destroy();
    phx_os_ctx_destroy(os);
}

static void testTryEnterRefusedWhileSuspended() {
    phx_os_ctx *os = makeCtx();
    mm::PmGate gate;
    CHECK_EQ((int)gate.init(os), (int)Status::Ok);
    CHECK(gate.suspend_begin(0));            // nothing in flight: drains at once
    CHECK(gate.suspended());
    CHECK(!gate.try_enter());                 // the timer must not block and must not be counted
    CHECK_EQ(gate.active(), 0);
    gate.resume_complete();
    CHECK(!gate.suspended());
    CHECK(gate.try_enter());
    gate.exit();
    gate.destroy();
    phx_os_ctx_destroy(os);
}

static void testSuspendDrainsInFlight() {
    phx_os_ctx *os = makeCtx();
    mm::PmGate gate;
    CHECK_EQ((int)gate.init(os), (int)Status::Ok);
    std::atomic<bool> inside{false}, mayLeave{false}, left{false};
    std::atomic<int> drainedWithCallerInside{-1};
    std::thread worker([&] {
        CHECK(gate.enter());
        inside = true;
        while (!mayLeave) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        gate.exit();
        left = true;
    });
    while (!inside) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::atomic<bool> drainDone{false};
    std::thread pm([&] {
        CHECK(gate.suspend_begin(0));
        drainedWithCallerInside = left ? 0 : 1;   // 1: the drain returned while the worker was still inside
        drainDone = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(!drainDone);                            // still draining: the worker is inside
    mayLeave = true;
    pm.join();
    worker.join();
    CHECK_EQ(drainedWithCallerInside.load(), 0);  // suspend_begin returned only after exit()
    CHECK_EQ(gate.active(), 0);
    gate.resume_complete();
    gate.destroy();
    phx_os_ctx_destroy(os);
}

static void testResumeUnblocksWaiter() {
    phx_os_ctx *os = makeCtx();
    mm::PmGate gate;
    CHECK_EQ((int)gate.init(os), (int)Status::Ok);
    CHECK(gate.suspend_begin(0));
    std::atomic<bool> admitted{false}, returned{false};
    std::thread client([&] {
        admitted = gate.enter();                  // blocks until resume_complete()
        returned = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(!returned);                             // still blocked
    CHECK_EQ(gate.active(), 0);
    gate.resume_complete();
    client.join();
    CHECK(admitted);
    CHECK_EQ(gate.active(), 1);                   // and the caller is counted
    gate.exit();
    CHECK_EQ(gate.active(), 0);
    gate.destroy();
    phx_os_ctx_destroy(os);
}

static void testTimeoutWithStuckCaller() {
    phx_os_ctx *os = makeCtx();
    mm::PmGate gate;
    CHECK_EQ((int)gate.init(os), (int)Status::Ok);
    std::atomic<bool> leave{false};
    std::thread stuck([&] {
        CHECK(gate.enter());
        while (!leave) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        gate.exit();
    });
    while (gate.active() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!gate.suspend_begin(20ull * 1000ull * 1000ull));      // 20 ms: not drained
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(waited >= 15);                                        // it really waited (and did not return instantly)
    CHECK(gate.suspended());                                    // the gate stays CLOSED after a timeout
    CHECK(!gate.try_enter());
    // a refused blocking enter() with a timeout also answers false, and counts nothing
    CHECK(!gate.enter(5ull * 1000ull * 1000ull));
    CHECK_EQ(gate.active(), 1);
    leave = true;
    stuck.join();
    CHECK_EQ(gate.active(), 0);
    CHECK(gate.suspend_begin(0));                               // now it drains: the caller left
    gate.resume_complete();
    CHECK_EQ(gate.active(), 0);
    gate.destroy();
    phx_os_ctx_destroy(os);
}

static void testTimeoutAbortReopens() {
    phx_os_ctx *os = makeCtx();
    mm::PmGate gate;
    CHECK_EQ((int)gate.init(os), (int)Status::Ok);
    std::atomic<bool> leave{false};
    std::thread stuck([&] {
        CHECK(gate.enter());
        while (!leave) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        gate.exit();
    });
    while (gate.active() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(!gate.suspend_begin(10ull * 1000ull * 1000ull));   // 10 ms: not drained
    CHECK(gate.suspended());
    CHECK(!gate.try_enter());                                  // closed while the shell decides
    gate.resume_complete();                                    // the shell's abort path (setPowerState timeout)
    CHECK(!gate.suspended());
    CHECK(gate.try_enter());                                   // usable again: the device is not wedged
    gate.exit();
    leave = true;
    stuck.join();
    CHECK_EQ(gate.active(), 0);
    gate.destroy();
    phx_os_ctx_destroy(os);
}

int main() {
    testEnterExit();
    testTryEnterRefusedWhileSuspended();
    testSuspendDrainsInFlight();
    testResumeUnblocksWaiter();
    testTimeoutWithStuckCaller();
    testTimeoutAbortReopens();
    fprintf(stderr, "test_pm_gate: OK\n");
    return 0;
}
