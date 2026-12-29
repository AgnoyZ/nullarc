// SPDX-License-Identifier: MIT
#include "sched_fixture.h"
#include <thread>
#include <chrono>
#include <cstdio>
using namespace phx; using namespace phx::test;

static phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{}; info.bar5_len = 256ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info); CHECK(os);
    struct phx_os_sim_config cfg{}; cfg.strict_lock_order = 1; cfg.mmio_dwords = 1u << 16;
    phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xffffu; }, nullptr, nullptr);
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    return os;
}

static void testWakeAndTimeout() {
    phx_os_ctx *os = makeOs(); SchedFixture f; f.init(os); f.giveSpace(1);
    const auto t = f.submit(1, true, 1);
    std::thread hw([&] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); f.finish(1, t.seq); });
    const auto begin = std::chrono::steady_clock::now();
    CHECK_EQ(f.s.wait(t, 0), Status::Ok); hw.join();
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count() < 200);

    const auto timeoutTicket = f.submit(1, true, 1);
    std::thread clock([&] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); phx_os_sim_advance(os, 25000000ull); });
    const auto timeoutBegin = std::chrono::steady_clock::now();
    CHECK_EQ(f.s.wait(timeoutTicket, 20000000ull), Status::Busy); clock.join();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - timeoutBegin).count();
    CHECK(ms >= 1 && ms < 500);
    f.finish(1, timeoutTicket.seq); f.retire();

    const auto ep = f.s.progressEpochRead(); const auto raceTicket = f.submit(1, true, 1);
    f.finish(1, raceTicket.seq); f.retire(); CHECK_EQ(f.s.waitForProgress(ep, 1000000ull), Status::Ok);
    f.teardown(); phx_os_ctx_destroy(os);
}

static void testWatchdogQuarantineAndCompositor() {
    phx_os_ctx *os = makeOs(); SchedFixture f; f.init(os); f.giveSpace(1); f.giveSpace(2); f.giveSpace(3); f.s.hangMs = 10;
    const uint64_t now = phx_os_time_ns(os);
    CHECK(f.s.registerCtx(1, 200, PHX_CTX_ROLE_APP, now));
    CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, now));
    CHECK(f.s.registerCtx(3, 300, PHX_CTX_ROLE_APP, now));
    // Three deterministic Stage-1 strikes transition the application to banned and quarantine its PID.
    for (int strike = 0; strike < 3; ++strike) {
        const auto bad = f.submit(1, true, 1, 200);
        f.s.tick(phx_os_time_ns(os)); phx_os_sim_advance(os, 11000000ull); f.s.tick(phx_os_time_ns(os));
        f.finish(1, bad.seq); f.retire();
    }
    CHECK(f.s.isCtxBanned(1)); CHECK(f.s.isPidQuarantined(200, PHX_CTX_ROLE_APP));
    CHECK(!f.s.isPidQuarantined(100, PHX_CTX_ROLE_COMPOSITOR));
    uint64_t va[1] = {0x100000ull}; uint32_t dw[1] = {16}; sched::Ticket rejected{};
    const Status quarantinedSubmit = f.s.submit(99, true, va, dw, 1, &rejected, 200); CHECK(quarantinedSubmit == Status::Faulted || quarantinedSubmit == Status::NotReady);
    f.s.unregisterCtx(1); CHECK(!f.s.registerCtx(4, 200, PHX_CTX_ROLE_APP, phx_os_time_ns(os)));
    CHECK(f.s.registerCtx(3, 300, PHX_CTX_ROLE_APP, phx_os_time_ns(os)));
    const auto ws = f.submit(2, true, 1, 100); f.finish(1, ws.seq); f.retire(); CHECK_EQ(f.s.result(ws), Status::Ok);
    const auto benign = f.submit(3, true, 1, 300); f.finish(1, benign.seq); f.retire(); CHECK_EQ(f.s.result(benign), Status::Ok);
    f.teardown(); phx_os_ctx_destroy(os);
}

static void testSoftResetWakeAndQuarantine() {
    phx_os_ctx *os = makeOs(); SchedFixture f; f.init(os); f.giveSpace(1);
    const uint64_t now = phx_os_time_ns(os); CHECK(f.s.registerCtx(1, 210, PHX_CTX_ROLE_APP, now));
    const auto lost = f.submit(1, true, 1, 210);
    std::atomic<bool> done{false}; Status waiter = Status::Busy;
    std::thread waitThread([&] { waiter = f.s.wait(lost, 5000000000ull); done.store(true); });
    CHECK_EQ(f.s.softReset(), Status::Ok); waitThread.join(); CHECK(done.load()); CHECK_EQ(waiter, Status::Faulted);
    f.s.recordPidQuarantine(210, PHX_CTX_ROLE_APP, static_cast<uint32_t>(sched::FaultReason::SoftReset), now);
    f.s.unregisterCtx(1);
    CHECK(!f.s.registerCtx(4, 210, PHX_CTX_ROLE_APP, now));
    CHECK(f.s.isPidQuarantined(210, PHX_CTX_ROLE_APP));
    f.teardown(); phx_os_ctx_destroy(os);
}

static void testFaultHistoryAndEmptyDeviceLost() {
    phx_os_ctx *os = makeOs(); SchedFixture f; f.init(os); f.giveSpace(1); f.s.hangMs = 0;
    sched::Ticket tickets[20]{};
    for (int i = 0; i < 20; ++i) tickets[i] = f.submit(1, true, 1, 500 + i);
    for (int i = 0; i < 20; ++i) f.s.noteWaitTimeout(tickets[i].seq, 500 + i);
    sched::FaultEvent events[16]{}; uint32_t total = 0, dropped = 0;
    CHECK_EQ(f.s.faultHistorySnapshot(events, 16, &total, &dropped), 16u);
    CHECK(total >= 20u); CHECK_EQ(dropped, total - 16u);
    for (uint32_t i = 1; i < 16; ++i) CHECK(events[i - 1].nowNs <= events[i].nowNs);
    f.h.resetStatus = Status::Faulted; CHECK_EQ(f.s.softReset(), Status::Faulted);
    CHECK(f.s.deviceLostLatch());
    total = dropped = 0; CHECK_EQ(f.s.faultHistorySnapshot(events, 16, &total, &dropped), 16u); CHECK(total >= 21u);
    bool sawLost = false; for (const auto &e : events) if (e.reason == static_cast<uint32_t>(sched::FaultReason::DeviceLost)) { sawLost = true; CHECK_EQ(e.queue, 0xffffffffu); CHECK_EQ(e.vmid, 0u); CHECK_EQ(e.ctx, 0u); }
    CHECK(sawLost);
    f.teardown(); phx_os_ctx_destroy(os);
}

static void testQuarantineSaturation() {
    phx_os_ctx *os = makeOs(); SchedFixture f; f.init(os);
    for (int i = 0; i < 40; ++i) f.s.recordPidQuarantine(4000 + i, PHX_CTX_ROLE_APP, 1, static_cast<uint64_t>(i));
    for (int i = 0; i < 8; ++i) CHECK(!f.s.isPidQuarantined(4000 + i, PHX_CTX_ROLE_APP));
    for (int i = 8; i < 40; ++i) CHECK(f.s.isPidQuarantined(4000 + i, PHX_CTX_ROLE_APP));
    CHECK(!f.s.isPidQuarantined(4000, PHX_CTX_ROLE_COMPOSITOR)); f.teardown(); phx_os_ctx_destroy(os);
}

int main() {
    testWakeAndTimeout(); testWatchdogQuarantineAndCompositor(); testSoftResetWakeAndQuarantine();
    testFaultHistoryAndEmptyDeviceLost(); testQuarantineSaturation();
    std::printf("test_k3_fault_isolation: OK (epoch wake, timeout, watchdog/compositor quarantine, soft reset, fault ring, saturation)\n");
    return 0;
}
