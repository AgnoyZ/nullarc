#include "sched_fixture.h"
#include "sched/surface_ready.h"
#include <thread>

using namespace phx;
using namespace phx::test;

namespace {
phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{}; info.vendor = 0x1002; info.device = 0x1900;
    phx_os_ctx *os = phx_os_ctx_create(&info); CHECK(os);
    struct phx_os_sim_config cfg{}; cfg.strict_lock_order = 1; cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg); return os;
}
struct EventRetire : sched::SurfaceRetire {
    sched::Scheduler *s; explicit EventRetire(sched::Scheduler *scheduler) : s(scheduler) {}
    uint32_t generation() const override { return __atomic_load_n(&s->generation, __ATOMIC_ACQUIRE); }
    Status result(uint64_t seq, uint32_t g) const override { return s->resultLockFree(sched::Ticket{seq, g}); }
    bool supportsEventWait() const override { return true; }
    uint64_t progressEpoch() const override { return s->progressEpochRead(); }
    Status waitProgress(uint64_t ep, uint64_t ns) override { return s->waitForProgress(ep, ns); }
};
}

int main() {
    phx_os_ctx *os = makeOs();
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    SchedFixture f; f.init(os); f.s.tsEnable = 0; f.s.compositorReserveDw = 0;
    for (uint32_t ctx = 1; ctx <= 3; ctx++) f.giveSpace(ctx);
    CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, 0));
    CHECK(f.s.registerCtx(1, 200, PHX_CTX_ROLE_APP, 0)); CHECK(f.s.registerCtx(3, 300, PHX_CTX_ROLE_APP, 0));
    EventRetire adapter(&f.s); sched::SurfaceReady sr; CHECK_EQ(sr.init(os, nullptr, &adapter, 500000000ull), Status::Ok);
    std::atomic<uint32_t> done{0};
    std::thread a([&] { for (uint32_t i = 0; i < 30; i++) if (f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200) == Status::Ok) done.fetch_add(1); });
    std::thread b([&] { for (uint32_t i = 0; i < 30; i++) if (f.s.submit(3, true, f.ibVa, f.ibDw, 1, nullptr, 300) == Status::Ok) done.fetch_add(1); });
    std::thread c([&] { for (uint32_t i = 0; i < 12; i++) if (f.s.submit(2, true, f.ibVa, f.ibDw, 1, nullptr, 100) == Status::Ok) done.fetch_add(1); });
    std::thread retire([&] { for (uint32_t i = 0; i < 100; i++) { f.finish(1, i + 1); f.retire(); sched::SchedFairnessStats st{}; f.s.fairnessStats(&st); std::this_thread::yield(); } });
    std::thread consumer([&] {
        for (uint32_t i = 0; i < 8; i++) {
            sched::Ticket t{};
            (void)f.s.submit(1, false, f.ibVa, f.ibDw, 1, &t, 200);
            if (t.seq) { (void)sr.arm(9, 0, t.seq, 7, 0x123, t.generation, phx_os_time_ns(os)); (void)sr.wait(9, 0, t.seq, 10000000ull); sr.advance(phx_os_time_ns(os)); }
        }
    });
    a.join(); b.join(); c.join(); retire.join(); consumer.join();
    sched::SchedFairnessStats st{}; f.s.fairnessStats(&st);
    CHECK(done.load() > 0); CHECK(st.normalSubmits > 0); CHECK(st.compositorSubmits > 0);
    sr.destroy(); f.teardown(); phx_os_ctx_destroy(os); puts("tsan_k2_priority_sched: OK"); return 0;
}
