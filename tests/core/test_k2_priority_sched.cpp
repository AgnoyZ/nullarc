#include "sched_fixture.h"
#include "sched/surface_ready.h"
#include <thread>
#include <chrono>

using namespace phx;
using namespace phx::test;

namespace {
using Clock = std::chrono::steady_clock;

phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{}; info.vendor = 0x1002; info.device = 0x1900;
    phx_os_ctx *os = phx_os_ctx_create(&info); CHECK(os);
    struct phx_os_sim_config cfg{}; cfg.strict_lock_order = 1; cfg.log_to_stderr = 0;
    phx_os_sim_configure(os, &cfg); return os;
}

bool waitUntilSpaceWaiters(const sched::Scheduler &s, uint32_t target, uint32_t timeoutMs) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (s.spaceWaitersRead() < target && Clock::now() < deadline) std::this_thread::yield();
    return s.spaceWaitersRead() >= target;
}

bool waitUntilCompositorWaiting(const sched::Scheduler &s, uint32_t timeoutMs) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (__atomic_load_n(&s.compositorWaiting, __ATOMIC_ACQUIRE) == 0u && Clock::now() < deadline)
        std::this_thread::yield();
    return __atomic_load_n(&s.compositorWaiting, __ATOMIC_ACQUIRE) != 0u;
}

void checkQuotaAndReservation() {
    phx_os_ctx *os = makeOs();
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    SchedFixture f; f.init(os);
    f.s.tsEnable = 0;
    f.s.compositorReserveDw = 0;
    for (uint32_t ctx = 1; ctx <= 3; ctx++) f.giveSpace(ctx);
    CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, 0));
    CHECK(f.s.registerCtx(1, 200, PHX_CTX_ROLE_APP, 0));
    CHECK(f.s.registerCtx(3, 300, PHX_CTX_ROLE_APP, 0));
    for (uint32_t i = 0; i < 32; i++) CHECK_EQ(f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200), Status::Ok);
    for (uint32_t i = 0; i < 23; i++) CHECK_EQ(f.s.submit(3, true, f.ibVa, f.ibDw, 1, nullptr, 300), Status::Ok);
    sched::Ticket blocked{};
    CHECK_EQ(f.s.submit(3, true, f.ibVa, f.ibDw, 1, &blocked, 300), Status::Busy);
    sched::SchedFairnessStats stats{}; f.s.fairnessStats(&stats);
    CHECK(stats.compositorReserveBlocks > 0);
    for (uint32_t i = 0; i < 8; i++) CHECK_EQ(f.s.submit(2, true, f.ibVa, f.ibDw, 1, nullptr, 100), Status::Ok);
    f.s.fairnessStats(&stats); CHECK_EQ(stats.compositorSubmits, 8ull);
    f.teardown(); phx_os_ctx_destroy(os);
}

void checkClientQuota() {
    phx_os_ctx *os = makeOs(); phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    SchedFixture f; f.init(os); f.s.tsEnable = 0; f.s.compositorReserveDw = 0;
    f.giveSpace(1); f.giveSpace(2); f.giveSpace(3);
    CHECK(f.s.registerCtx(1, 200, PHX_CTX_ROLE_APP, 0)); CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, 0)); CHECK(f.s.registerCtx(3, 300, PHX_CTX_ROLE_APP, 0));
    for (uint32_t i = 0; i < 32; i++) CHECK_EQ(f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200), Status::Ok);
    CHECK_EQ(f.s.submit(3, true, f.ibVa, f.ibDw, 1, nullptr, 300), Status::Ok);
    CHECK_EQ(f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200), Status::Busy);
    sched::SchedFairnessStats st{}; f.s.fairnessStats(&st); CHECK(st.normalQuotaBlocks > 0);
    f.teardown(); phx_os_ctx_destroy(os);
}

void checkQuotaTimeout() {
    phx_os_ctx *os = makeOs(); phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    SchedFixture f; f.init(os); f.s.tsEnable = 0; f.s.compositorReserveDw = 0; f.giveSpace(1); f.giveSpace(2);
    CHECK(f.s.registerCtx(1, 200, PHX_CTX_ROLE_APP, 0)); CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, 0));
    for (uint32_t i = 0; i < 32; i++) CHECK_EQ(f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200), Status::Ok);
    CHECK_EQ(f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200), Status::Busy);
    sched::SchedFairnessStats st{}; f.s.fairnessStats(&st); CHECK(st.normalQuotaBlocks > 0);
    CHECK_EQ(st.spaceWaitWakeups, 0ull); CHECK_EQ(f.s.spaceWaitersRead(), 0u);
    f.teardown(); phx_os_ctx_destroy(os);
}

void checkEventDrivenSubmitWake() {
    phx_os_ctx *os = makeOs(); phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    SchedFixture f; f.init(os); f.s.tsEnable = 0; f.s.compositorReserveDw = 0; f.giveSpace(1); f.giveSpace(2);
    f.s.submitWaitSliceNs = 100ull * 1000000ull;
    CHECK(f.s.registerCtx(1, 200, PHX_CTX_ROLE_APP, 0)); CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, 0));
    for (uint32_t i = 0; i < 32; i++) CHECK_EQ(f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200), Status::Ok);
    Status result = Status::Busy;
    const auto start = Clock::now();
    std::thread submitter([&] { result = f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200); });
    std::thread retire([&] { CHECK(waitUntilSpaceWaiters(f.s, 1u, 500)); f.finish(1, 1); f.retire(); });
    submitter.join(); retire.join();
    CHECK_EQ(result, Status::Ok); CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count() < 200);
    sched::SchedFairnessStats st{}; f.s.fairnessStats(&st); CHECK(st.spaceWaitWakeups > 0);
    CHECK_EQ(f.s.spaceWaitersRead(), 0u);
    f.teardown(); phx_os_ctx_destroy(os);
}

struct EventRetire : sched::SurfaceRetire {
    sched::Scheduler *s; explicit EventRetire(sched::Scheduler *scheduler) : s(scheduler) {}
    uint32_t generation() const override { return __atomic_load_n(&s->generation, __ATOMIC_ACQUIRE); }
    Status result(uint64_t seq, uint32_t g) const override { sched::Ticket t{seq, g}; return s->resultLockFree(t); }
    bool supportsEventWait() const override { return true; }
    uint64_t progressEpoch() const override { return s->progressEpochRead(); }
    Status waitProgress(uint64_t ep, uint64_t ns) override { return s->waitForProgress(ep, ns); }
};

void checkSurfaceWaitEvents() {
    for (uint32_t which = 0; which < 4; which++) {
        phx_os_ctx *os = makeOs(); phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
        SchedFixture f; f.init(os); f.s.tsEnable = 0; f.giveSpace(1);
        const bool lostReset = which == 1 || which == 2;
        if (lostReset) {
            f.h.resetStatus = which == 2 ? Status::Faulted : Status::Ok;
            f.h.probeSilent = which == 2;
        } else {
            f.giveSpace(2); CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, 0));
        }
        EventRetire retire(&f.s); sched::SurfaceReady sr; CHECK_EQ(sr.init(os, nullptr, &retire, 500 * 1000000ull), Status::Ok);
        const sched::Ticket t = f.submit(1, false, 1, 200);
        CHECK_EQ(sr.arm(8, 0, t.seq, 7, 0x123, t.generation, phx_os_time_ns(os)), Status::Ok);
        Status result = Status::Busy; const auto start = Clock::now();
        std::thread helper([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (which == 0) { f.finish(0, t.seq); f.retire(); }
            else if (which == 1) (void)f.s.softReset();
            else if (which == 2) (void)f.s.softReset();
            else phx_os_sim_advance(os, 15 * 1000000ull);
        });
        result = sr.wait(8, 0, t.seq, which == 3 ? 10 * 1000000ull : 300 * 1000000ull); helper.join();
        CHECK_EQ(result, which == 0 ? Status::Ok : (which == 3 ? Status::Timeout : Status::Faulted));
        if (which != 3) CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count() < 200);
        sr.destroy(); f.teardown(); phx_os_ctx_destroy(os);
    }
}

void checkCompositorYield() {
    phx_os_ctx *os = makeOs(); phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    SchedFixture f; f.init(os); f.s.tsEnable = 0; f.s.compositorReserveDw = 0;
    f.s.submitWaitSliceNs = 100ull * 1000000ull;
    for (uint32_t i = 1; i <= 3; i++) f.giveSpace(i);
    CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, 0)); CHECK(f.s.registerCtx(1, 200, PHX_CTX_ROLE_APP, 0)); CHECK(f.s.registerCtx(3, 300, PHX_CTX_ROLE_APP, 0));
    for (uint32_t i = 0; i < 55; i++) CHECK_EQ(f.s.submit(i % 2 ? 3 : 1, true, f.ibVa, f.ibDw, 1, nullptr, i % 2 ? 300 : 200), Status::Ok);
    for (uint32_t i = 0; i < 8; i++) CHECK_EQ(f.s.submit(2, true, f.ibVa, f.ibDw, 1, nullptr, 100), Status::Ok);
    Status comp = Status::Busy, normal = Status::Busy;
    std::thread ct([&] { comp = f.s.submit(2, true, f.ibVa, f.ibDw, 1, nullptr, 100); });
    CHECK(waitUntilCompositorWaiting(f.s, 500));
    std::thread nt([&] { normal = f.s.submit(1, true, f.ibVa, f.ibDw, 1, nullptr, 200); });
    CHECK(waitUntilSpaceWaiters(f.s, 2u, 500)); f.finish(1, 1); f.retire();
    ct.join(); nt.join(); CHECK_EQ(comp, Status::Ok);
    sched::SchedFairnessStats st{}; f.s.fairnessStats(&st); CHECK(st.compositorYieldBlocks > 0);
    CHECK_EQ(f.s.spaceWaitersRead(), 0u);
    f.finish(1, 1000); f.retire(); (void)normal; f.teardown(); phx_os_ctx_destroy(os);
}

void checkStrictLane() {
    phx_os_ctx *os = makeOs(); phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr); SchedFixture f; f.init(os);
    f.s.q[0].ready = 0; f.s.allowNormalFallbackToGfx = false; f.giveSpace(1); f.giveSpace(2);
    CHECK(f.s.registerCtx(2, 100, PHX_CTX_ROLE_COMPOSITOR, 0));
    CHECK_EQ(f.s.submit(1, false, f.ibVa, f.ibDw, 1, nullptr, 1), Status::NotReady);
    sched::SchedFairnessStats stats{}; f.s.fairnessStats(&stats); CHECK_EQ(stats.strictLaneRefusals, 1ull);
    CHECK_EQ(f.s.submit(2, true, f.ibVa, f.ibDw, 1, nullptr, 100), Status::Ok);
    f.s.allowNormalFallbackToGfx = true;
    CHECK_EQ(f.s.submit(1, false, f.ibVa, f.ibDw, 1, nullptr, 1), Status::Ok);
    f.teardown(); phx_os_ctx_destroy(os);
}

} // namespace

int main() { checkQuotaAndReservation(); checkClientQuota(); checkEventDrivenSubmitWake(); checkCompositorYield(); checkSurfaceWaitEvents(); checkStrictLane(); checkQuotaTimeout(); puts("test_k2_priority_sched: OK"); return 0; }
