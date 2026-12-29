// SPDX-License-Identifier: MIT
#include "sched_fixture.h"
#include <thread>
#include <atomic>
#include <cstdio>
using namespace phx; using namespace phx::test;
static phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{}; info.bar5_len = 256ull << 20; phx_os_ctx *os = phx_os_ctx_create(&info); CHECK(os);
    struct phx_os_sim_config cfg{}; cfg.strict_lock_order = 1; cfg.mmio_dwords = 1u << 16; phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xffffu; }, nullptr, nullptr);
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr); return os;
}
int main() {
    phx_os_ctx *os = makeOs(); SchedFixture f; f.init(os); f.giveSpace(1);
    CHECK(f.s.registerCtx(1, 700, PHX_CTX_ROLE_APP, phx_os_time_ns(os))); f.s.hangMs = 1000000;
    std::atomic<bool> stop{false}; std::atomic<uint64_t> submitted{0};
    std::thread submitter([&] { for (int i = 0; i < 120 && !stop.load(); ++i) { sched::Ticket t{}; if (f.s.submit(1, true, f.ibVa, f.ibDw, 1, &t, 700) == Status::Ok) { submitted.fetch_add(1); f.finish(1, t.seq); } } });
    std::thread retire([&] { for (int i = 0; i < 180 && !stop.load(); ++i) { f.retire(); (void)f.s.progressEpochRead(); } });
    std::thread waiter([&] { for (int i = 0; i < 120 && !stop.load(); ++i) { (void)f.s.waitForProgress(f.s.progressEpochRead(), 1000000ull); sched::Ticket t{}; t.seq = 1; t.generation = __atomic_load_n(&f.s.generation, __ATOMIC_ACQUIRE); (void)f.s.resultLockFree(t); } });
    std::thread recovery([&] { for (int i = 0; i < 120 && !stop.load(); ++i) { const uint64_t t = phx_os_time_ns(os); (void)f.s.isPidQuarantined(700 + (i & 3), PHX_CTX_ROLE_APP); f.s.recordPidQuarantine(9000 + (i & 7), PHX_CTX_ROLE_APP, 1, t); sched::FaultEvent e[4]{}; uint32_t total = 0, dropped = 0; (void)f.s.faultHistorySnapshot(e, 4, &total, &dropped); f.s.tick(t); } });
    submitter.join(); retire.join(); waiter.join(); recovery.join(); stop.store(true); CHECK(submitted.load() > 0);
    f.teardown(); phx_os_ctx_destroy(os); std::printf("tsan_k3_fault_isolation: OK\n"); return 0;
}
