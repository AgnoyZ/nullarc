// SPDX-License-Identifier: MIT
// test_softreset_liveness.cpp — Item 265: the scheduler's post-reset liveness probe, the device-lost latch and the
// bounded reset retry policy, over SchedFixture (whose reset callback can complete or refuse the probe
// synchronously via Ops::probeArm). No GPU, no threads.
//
// Pinned behaviour:
//   1. a reset whose restarted ring retires the probe is Ok: probePasses counts the queues, tickets from before the
//      reset are Faulted, the ring continues right after the 10 probe dwords, and a new ticket works;
//   2. a reset whose ring never retires the probe returns Timeout and latches deviceLost(ProbeTimeout): no more
//      resets, submits refuse with Faulted, result()/resultLockFree() report unfinished tickets Faulted;
//   3. an Ops::softReset failure returns that status and latches deviceLost(ResetCallbackFailed);
//   4. the retry cap: the third hang inside resetRetryWindowMs latches deviceLost(ResetRetryCap) instead of
//      resetting again; the watchdog then performs no further kill or reset;
//   5. a ResetPlan prefix (the GFX clear-state preamble) is kept and the ring continues after it; an unaligned
//      plan is sanitized (never zeroes past the ring, never keeps a prefix longer than wptr);
//   6. the watchdog tick is a no-op once deviceLost is latched.
#include "sched_fixture.h"

using namespace phx;
using namespace phx::test;

struct Os {
    phx_os_ctx *p = nullptr;
    explicit Os(uint32_t mmioDwords = 1u << 16) {
        struct phx_os_pci_info info{};
        info.bar5_len = 256ull << 20;
        p = phx_os_ctx_create(&info);
        CHECK(p);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = mmioDwords;
        phx_os_sim_configure(p, &cfg);
        phx_os_sim_mmio_hook(p, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
        phx_os_sim_mmio_hook(p, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    }
    ~Os() { phx_os_ctx_destroy(p); }
};

static void testProbePass() {
    Os os;
    SchedFixture f;
    f.init(os.p);
    f.giveSpace(1);
    const sched::Ticket t = f.submit(1, true, 1);
    CHECK_EQ(f.s.result(t), Status::Busy);
    CHECK_EQ(f.s.softReset(), Status::Ok);
    CHECK_EQ(f.s.probePasses, 2);
    CHECK_EQ(f.s.probeFailures, 0);
    CHECK(!f.s.deviceLostLatch());
    CHECK_EQ(f.h.probeCompletions, 2u);
    CHECK_EQ(f.s.q[1].wptr, static_cast<uint64_t>(sched::kProbeDwords));
    CHECK_EQ(f.s.q[0].wptr, static_cast<uint64_t>(sched::kProbeDwords));
    CHECK_EQ(f.s.result(t), Status::Faulted);
    CHECK_EQ(f.s.retired(), f.s.gSeq);
    // the restarted ring works: a new ticket is Busy then Ok
    const sched::Ticket n = f.submit(1, true, 1);
    CHECK_EQ(f.s.result(n), Status::Busy);
    f.finish(1, n.seq); f.retire();
    CHECK_EQ(f.s.result(n), Status::Ok);
    f.teardown();
    printf("  liveness: probe pass path OK\n");
}

static void testProbeTimeoutLatchesDeviceLost() {
    Os os;
    SchedFixture f;
    f.init(os.p);
    f.giveSpace(1);
    f.s.probeTimeoutMs = 2;
    f.h.probeSilent = true;                 // the restarted ring never retires the probe
    const sched::Ticket t = f.submit(1, true, 1);
    const int32_t soft0 = f.s.softResets;
    CHECK_EQ(f.s.softReset(), Status::Timeout);
    CHECK(f.s.deviceLostLatch());
    CHECK_EQ(f.s.deviceLostWhy(), static_cast<uint32_t>(sched::DeviceLostReason::ProbeTimeout));
    CHECK_EQ(f.s.probeFailures, 2);
    CHECK_EQ(f.s.probePasses, 0);
    CHECK_EQ(f.s.softResets, soft0);         // a failed probe is not a soft reset
    CHECK_EQ(f.s.result(t), Status::Faulted);
    // new submits are refused outright, and the ring is not touched
    sched::Ticket z{};
    const uint64_t wptrBefore = f.s.q[1].wptr;
    CHECK_EQ(f.s.submit(1, true, f.ibVa, f.ibDw, 1, &z, 1), Status::Faulted);
    CHECK_EQ(f.s.q[1].wptr, wptrBefore);
    // a second reset attempt is refused without calling the hardware callback again
    const uint64_t resetsBefore = f.h.resets;
    CHECK_EQ(f.s.softReset(), Status::Faulted);
    CHECK_EQ(f.h.resets, resetsBefore);
    f.teardown();
    printf("  liveness: probe timeout latches deviceLost OK\n");
}

static void testResetCallbackFailureAndHotResult() {
    Os os;
    SchedFixture f;
    f.init(os.p);
    f.giveSpace(1);
    f.h.resetStatus = Status::Faulted;       // the hardware reset itself failed
    const sched::Ticket t = f.submit(1, true, 1);
    CHECK_EQ(f.s.softReset(), Status::Faulted);
    CHECK(f.s.deviceLostLatch());
    CHECK_EQ(f.s.deviceLostWhy(), static_cast<uint32_t>(sched::DeviceLostReason::ResetCallbackFailed));
    CHECK_EQ(f.s.resetFailures, 1);
    CHECK_EQ(f.s.lastResetHwStatus, static_cast<int32_t>(Status::Faulted));
    CHECK_EQ(f.s.result(t), Status::Faulted);
    CHECK_EQ(f.h.probeCompletions, 0u);       // no probe was attempted after the failed callback
    f.teardown();

    // result()/resultLockFree() on a live-generation unfinished ticket once deviceLost is latched (never Busy)
    Os os2;
    SchedFixture g;
    g.init(os2.p);
    g.giveSpace(1);
    const sched::Ticket b = g.submit(1, true, 1);
    CHECK_EQ(g.s.result(b), Status::Busy);
    CHECK_EQ(g.s.resultLockFree(b), Status::Busy);
    __atomic_store_n(&g.s.deviceLost, 1u, __ATOMIC_RELEASE);
    CHECK_EQ(g.s.result(b), Status::Faulted);
    CHECK_EQ(g.s.resultLockFree(b), Status::Faulted);
    g.teardown();
    printf("  liveness: reset callback failure + deviceLost result semantics OK\n");
}

static void testRetryCap() {
    Os os;
    SchedFixture f;
    f.init(os.p);
    f.giveSpace(1);
    f.s.hangMs = 100;
    f.s.resetRetryMax = 2;
    f.s.resetRetryWindowMs = 30000;
    auto hangUntilReset = [&]() {
        const sched::Ticket t = f.submit(1, true, 1);
        f.s.tick(phx_os_time_ns(os.p));                 // busy: the clock starts
        phx_os_sim_advance(os.p, 100000000ull);
        f.s.tick(phx_os_time_ns(os.p));                 // stage 1
        phx_os_sim_advance(os.p, 100000000ull);
        f.s.tick(phx_os_time_ns(os.p));                 // stage 2
        phx_os_sim_advance(os.p, 100000000ull);
        f.s.tick(phx_os_time_ns(os.p));                 // stage 3: reset or retry cap
        return t;
    };
    const sched::Ticket t1 = hangUntilReset();
    CHECK_EQ(f.h.resets, 1u);
    CHECK(!f.s.deviceLostLatch());
    CHECK_EQ(f.s.result(t1), Status::Faulted);
    CHECK_EQ(f.s.probePasses, 2);
    const sched::Ticket t2 = hangUntilReset();
    CHECK_EQ(f.h.resets, 2u);
    CHECK(!f.s.deviceLostLatch());
    CHECK_EQ(f.s.result(t2), Status::Faulted);
    CHECK_EQ(f.s.probePasses, 4);
    const sched::Ticket t3 = hangUntilReset();          // third hang inside the window -> retry cap
    CHECK_EQ(f.h.resets, 2u);                           // no third reset
    CHECK(f.s.deviceLostLatch());
    CHECK_EQ(f.s.deviceLostWhy(), static_cast<uint32_t>(sched::DeviceLostReason::ResetRetryCap));
    CHECK_EQ(f.s.resetRetryCapHits, 1);
    CHECK_EQ(f.s.result(t3), Status::Faulted);
    // the watchdog now stays silent: no kills, no resets, however long time runs
    const size_t kills = f.h.kills.size();
    phx_os_sim_advance(os.p, 2000000000ull);
    for (int i = 0; i < 10; i++) { f.s.tick(phx_os_time_ns(os.p)); phx_os_sim_advance(os.p, 500000000ull); }
    CHECK_EQ(f.h.kills.size(), kills);
    CHECK_EQ(f.h.resets, 2u);
    CHECK_EQ(f.s.probeFailures, 0);
    f.teardown();
    printf("  liveness: bounded reset retry cap OK\n");
}

static void testPlanPrefixPreserved() {
    Os os;
    SchedFixture f;
    f.init(os.p);
    f.giveSpace(1);
    f.s.probeTimeoutMs = 2;
    // The reset prepared a 16-dword preamble at the head of the gfx ring and continues at wptr 16.
    constexpr uint32_t kPre = 16;
    for (uint32_t i = 0; i < kPre; i++)
        *reinterpret_cast<volatile uint32_t *>(f.fb.data() + kSfGeo[1][0] + i * 4u) = 0xAA000000u + i;
    f.h.resetPlanSet = true;
    f.h.resetPlan.q[1].keepPrefixDw = kPre;
    f.h.resetPlan.q[1].wptr = kPre;
    CHECK_EQ(f.s.softReset(), Status::Ok);
    for (uint32_t i = 0; i < kPre; i++)
        CHECK_EQ(*reinterpret_cast<const volatile uint32_t *>(f.fb.data() + kSfGeo[1][0] + i * 4u), 0xAA000000u + i);
    // the probe went right after the prefix and was scrubbed; the ring continues after the probe
    for (uint32_t i = 0; i < sched::kProbeDwords; i++)
        CHECK_EQ(*reinterpret_cast<const volatile uint32_t *>(f.fb.data() + kSfGeo[1][0] + (kPre + i) * 4u), 0u);
    CHECK_EQ(f.s.q[1].wptr, static_cast<uint64_t>(kPre + sched::kProbeDwords));
    {
        const volatile uint32_t *wb = reinterpret_cast<const volatile uint32_t *>(f.fb.data() + kSfGeo[1][1] + 16);
        CHECK_EQ(__atomic_load_n(wb, __ATOMIC_ACQUIRE), kPre + sched::kProbeDwords);
    }
    CHECK_EQ(f.s.q[0].wptr, static_cast<uint64_t>(sched::kProbeDwords));   // compute had no prefix
    // the compute ring was zeroed before its probe, the gfx ring only after the prefix
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t *>(f.fb.data() + kSfGeo[0][0]), 0u);
    // the ring still accepts a submission after the prefix + probe
    const sched::Ticket n = f.submit(1, true, 1);
    CHECK(n.seq >= 1);
    f.finish(1, n.seq); f.retire();
    CHECK_EQ(f.s.result(n), Status::Ok);
    f.teardown();

    // an out-of-range plan is sanitized: wptr past the ring -> 0, prefix dropped
    Os os2;
    SchedFixture g;
    g.init(os2.p);
    g.h.resetPlanSet = true;
    g.h.resetPlan.q[1].keepPrefixDw = 8;
    g.h.resetPlan.q[1].wptr = 1000000;
    *reinterpret_cast<volatile uint32_t *>(g.fb.data() + kSfGeo[1][0]) = 0xDEADBEEFu;
    CHECK_EQ(g.s.softReset(), Status::Ok);
    CHECK_EQ(*reinterpret_cast<const volatile uint32_t *>(g.fb.data() + kSfGeo[1][0]), 0u);
    CHECK_EQ(g.s.q[1].wptr, static_cast<uint64_t>(sched::kProbeDwords));
    g.teardown();
    printf("  liveness: ResetPlan prefix kept + sanitized plan OK\n");
}

int main() {
    testProbePass();
    testProbeTimeoutLatchesDeviceLost();
    testResetCallbackFailureAndHotResult();
    testRetryCap();
    testPlanPrefixPreserved();
    printf("test_softreset_liveness: OK\n");
    return 0;
}
