// SPDX-License-Identifier: MIT
#include "sched_fixture.h"
#include <thread>
#include <atomic>
using namespace phx; using namespace phx::test;
int main() {
    struct phx_os_pci_info info{}; info.bar5_len = 256ull << 20; phx_os_ctx *os = phx_os_ctx_create(&info); CHECK(os);
    struct phx_os_sim_config cfg{}; cfg.strict_lock_order = 1; cfg.mmio_dwords = 1u << 16; phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xffffu; }, nullptr, nullptr);
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    SchedFixture f; f.init(os); f.giveSpace(1); const auto t = f.submit(1, true, 1); std::atomic<bool> go{true};
    std::thread reader([&] { while (go.load()) { (void)f.s.progressEpochRead(); (void)f.s.isPidQuarantined(7, PHX_CTX_ROLE_APP); sched::FaultEvent e[4]; uint32_t a,b; (void)f.s.faultHistorySnapshot(e,4,&a,&b); } });
    std::thread writer([&] { for (int i=0;i<100;i++) { f.s.recordPidQuarantine(100+i, PHX_CTX_ROLE_APP, 1, i); f.finish(1,t.seq); f.retire(); } go.store(false); });
    writer.join(); reader.join(); f.teardown(); phx_os_ctx_destroy(os); printf("tsan_k3_fault_isolation: OK\n"); return 0;
}
