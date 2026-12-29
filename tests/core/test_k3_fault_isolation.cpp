// SPDX-License-Identifier: MIT
#include "sched_fixture.h"
#include <thread>
#include <chrono>
using namespace phx; using namespace phx::test;
int main() {
    struct phx_os_pci_info info{}; info.bar5_len = 256ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info); CHECK(os);
    struct phx_os_sim_config cfg{}; cfg.strict_lock_order = 1; cfg.mmio_dwords = 1u << 16; phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xffffu; }, nullptr, nullptr);
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    SchedFixture f; f.init(os); f.giveSpace(1);
    const auto t = f.submit(1, true, 1);
    std::thread finisher([&] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); f.finish(1, t.seq); f.retire(); });
    const auto begin = std::chrono::steady_clock::now();
    CHECK_EQ(f.s.wait(t, 5000000000ull), Status::Ok);
    finisher.join();
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count() < 100);
    const auto ep = f.s.progressEpochRead();
    const auto t2 = f.submit(1, true, 1);
    f.finish(1, t2.seq); f.retire();
    CHECK_EQ(f.s.waitForProgress(ep, 1000000ull), Status::Ok);
    f.s.recordPidQuarantine(4242, PHX_CTX_ROLE_APP, 1, 1);
    CHECK(f.s.isPidQuarantined(4242, PHX_CTX_ROLE_APP));
    CHECK(!f.s.isPidQuarantined(4242, PHX_CTX_ROLE_COMPOSITOR));
    sched::FaultEvent events[16]{}; uint32_t total = 0, dropped = 0;
    CHECK_EQ(f.s.faultHistorySnapshot(events, 16, &total, &dropped), 0u);
    f.teardown(); phx_os_ctx_destroy(os);
    printf("test_k3_fault_isolation: OK\n"); return 0;
}
