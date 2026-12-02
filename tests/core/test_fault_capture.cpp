// SPDX-License-Identifier: MIT
// test_fault_capture.cpp — the first-fault snapshot and the once-per-boot adoption/claim guard (CPU + FakeMMIO).
//
// What the gates ask a healthy device and a broken one to be able to tell apart:
//   * a healthy submit that retires leaves NO snapshot, even after the watchdog looks at it;
//   * a wait that times out captures reason/process/queue/VMID/sequence/generation/fence, plus the GPUVM binding;
//   * the FIRST snapshot is retained: later kills/resets only bump laterEvents, never rewrite the cause;
//   * a reset with no earlier capture records what it is about to erase, before restartQueue clears it;
//   * re-adopting the SAME queue geometry is a no-op, and a DIFFERENT geometry on an adopted queue is refused.
#include <cstring>

#include "sched_fixture.h"

using namespace phx;
using namespace phx::test;

// The same fake device test_watchdog uses: the TLB engine acks (a VMID bind must succeed) and RLC safe mode is
// already exited (a kill costs no simulated time). The clock starts at 1 s, so submitNs is never 0.
static phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{};
    info.bar5_len = 256ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 16;
    phx_os_sim_configure(os, &cfg);
    phx_os_sim_mmio_hook(os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
    phx_os_sim_mmio_hook(os, ip::kRegRlcSafeMode, [](void *) -> uint32_t { return 0u; }, nullptr, nullptr);
    return os;
}

static sched::Fault snapshotOrDie(sched::Scheduler &s) {
    sched::Fault f{};
    CHECK(s.faultSnapshot(&f));
    CHECK_EQ(f.valid, 1u);
    return f;
}

static void checkName(const sched::Fault &f, const char *want) {
    char got[sizeof f.name + 1] = {};
    std::memcpy(got, f.name, sizeof f.name);
    CHECK(std::strcmp(got, want) == 0);
}

// A submission that finishes is not a fault: no snapshot is taken by a watchdog pass, and a late wait on the
// retired sequence cannot create one (the fence is already past it).
static void testHealthySubmitLeavesNoSnapshot() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 3000;
    const sched::Ticket t = fx.submit(1, false, 2, 11);
    CHECK_EQ(t.seq, 1u);
    fx.finish(0, t.seq);
    fx.retire();
    CHECK_EQ(fx.s.retired(), t.seq);
    fx.s.tick(1000000000ull);
    fx.s.tick(4000000000ull);
    fx.s.tick(7000000000ull);
    CHECK(!fx.s.faultValid());
    fx.s.noteWaitTimeout(t.seq, 11);   // retired between the client's last poll and this call: not a fault
    CHECK(!fx.s.faultValid());
    sched::Fault f{};
    CHECK(!fx.s.faultSnapshot(&f));
    CHECK_EQ(fx.h.kills.size(), 0u);
    CHECK_EQ(fx.h.resets, 0u);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// The client-observed failure (VK_TIMEOUT): capture the exact submission, its process, queue, VMID, generation and
// the GPUVM binding; a later watchdog stage must retain it and only count itself.
static void testWaitTimeoutCapturesAndRetains() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 3000;
    fx.h.namePid = 77;
    std::memcpy(fx.h.name, "vkprobe", 8);
    const sched::Ticket t = fx.submit(1, false, 2, 77);
    CHECK_EQ(t.seq, 1u);
    CHECK_EQ(t.generation, 0u);

    fx.s.noteWaitTimeout(t.seq, 77);
    const sched::Fault f = snapshotOrDie(fx.s);
    CHECK_EQ(f.reason, static_cast<uint32_t>(sched::FaultReason::WaitTimeout));
    CHECK_EQ(f.queue, 0u);                      // compute
    CHECK_EQ(f.stage, 0u);
    CHECK_EQ(f.generation, 0u);
    CHECK_EQ(f.seq, t.seq);
    CHECK_EQ(f.vmid, vm::kFirstHwVmid);
    CHECK_EQ(f.pid, 77);
    CHECK_EQ(f.fence, 0u);
    CHECK(f.submitNs > 0);
    CHECK(f.nowNs >= f.submitNs);
    CHECK_EQ(f.head, 0u);
    CHECK_EQ(f.tail, 1u);
    CHECK(f.wptr > 0);
    CHECK_EQ(f.resets, 0u);
    CHECK_EQ(f.laterEvents, 0u);
    CHECK_EQ(f.vmCtx, 1u);                      // the context the VMID was bound to
    CHECK_EQ(f.vmLastSeq, t.seq);
    checkName(f, "vkprobe");

    // The queue stays stuck: stage 1 (kill), stage 2 (kill all) and stage 3 (reset) must not overwrite the cause.
    fx.s.tick(1000000000ull);                   // establishes lastProgress
    fx.s.tick(4000000000ull);                   // stage 1
    CHECK_EQ(fx.h.kills.size(), 1u);
    fx.s.tick(7000000000ull);                   // stage 2
    CHECK_EQ(fx.h.kills.size(), 2u);
    fx.s.tick(10000000000ull);                  // stage 3: soft reset
    CHECK_EQ(fx.h.resets, 1u);
    const sched::Fault again = snapshotOrDie(fx.s);
    CHECK_EQ(again.reason, static_cast<uint32_t>(sched::FaultReason::WaitTimeout));
    CHECK_EQ(again.seq, t.seq);
    CHECK_EQ(again.pid, 77);
    CHECK_EQ(again.queue, 0u);
    CHECK_EQ(again.generation, 0u);             // the generation the lost ticket carries
    CHECK(again.laterEvents >= 2u);             // stage 2 and stage 3, at least
    checkName(again, "vkprobe");
    // The retained generation is what result() reports Faulted for; the live generation has moved on.
    CHECK_EQ(fx.s.result(t), Status::Faulted);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// Stage 1 captures BEFORE the kill, from the queue that is actually stuck (gfx here), with the submitting pid.
static void testWatchdogStage1CapturesBeforeKill() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 3000;
    const sched::Ticket t = fx.submit(1, true, 1, 3);
    CHECK_EQ(t.seq, 1u);
    fx.s.tick(1000000000ull);
    fx.s.tick(4000000000ull);
    CHECK_EQ(fx.h.kills.size(), 1u);
    CHECK_EQ(fx.h.kills[0].vmid, vm::kFirstHwVmid);
    const sched::Fault f = snapshotOrDie(fx.s);
    CHECK_EQ(f.reason, static_cast<uint32_t>(sched::FaultReason::HangStage1));
    CHECK_EQ(f.queue, 1u);
    CHECK_EQ(f.stage, 1u);
    CHECK_EQ(f.seq, t.seq);
    CHECK_EQ(f.pid, 3);
    CHECK_EQ(f.vmid, vm::kFirstHwVmid);
    CHECK_EQ(f.fence, 0u);
    CHECK_EQ(f.head, 0u);
    CHECK_EQ(f.tail, 1u);
    CHECK_EQ(f.resets, 0u);                     // before any reset
    CHECK_EQ(f.laterEvents, 0u);
    // A later stage is a later event, not a new snapshot: the first submission stays the named cause.
    fx.s.tick(8000000000ull);                   // stage 2 (kill all)
    CHECK_EQ(fx.h.kills.size(), 2u);
    const sched::Fault again = snapshotOrDie(fx.s);
    CHECK_EQ(again.seq, t.seq);
    CHECK_EQ(again.reason, static_cast<uint32_t>(sched::FaultReason::HangStage1));
    CHECK_EQ(again.stage, 1u);
    CHECK_EQ(again.laterEvents, 1u);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// A reset with no earlier observation records the work it is about to erase, under the pre-reset generation.
static void testSoftResetCapturesBeforeErasing() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    const sched::Ticket t = fx.submit(1, false, 1, 9);
    CHECK_EQ(t.seq, 1u);
    CHECK_EQ(fx.s.softReset(), Status::Ok);
    const sched::Fault f = snapshotOrDie(fx.s);
    CHECK_EQ(f.reason, static_cast<uint32_t>(sched::FaultReason::SoftReset));
    CHECK_EQ(f.queue, 0u);
    CHECK_EQ(f.stage, 0u);
    CHECK_EQ(f.seq, t.seq);
    CHECK_EQ(f.pid, 9);
    CHECK_EQ(f.generation, 0u);                 // captured before the bump
    CHECK_EQ(f.head, 0u);
    CHECK_EQ(f.tail, 1u);                       // the history as it was, not the cleared one
    CHECK_EQ(fx.s.result(t), Status::Faulted);
    CHECK_EQ(fx.s.softResets, 1);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// Once per boot, not once per call: same geometry is already done, a different geometry never reinitializes.
static void testAdoptIsIdempotentPerGeometry() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    const sched::Ticket t = fx.submit(1, false, 1, 1);
    CHECK_EQ(fx.s.adopt(0, kSfGeo[0][0], kSfRingDw, kSfGeo[0][1], kSfDb[0], 123, kSfGeo[0][2]), Status::Ok);
    fx.retire();
    // The history survived the retry: the first submission is still known and can retire.
    fx.finish(0, t.seq);
    fx.retire();
    CHECK_EQ(fx.s.retired(), t.seq);
    // A different ring/writeback/fence/doorbell on the adopted queue is refused, and changes nothing.
    CHECK_EQ(fx.s.adopt(0, kSfGeo[0][0] + 0x100, kSfRingDw, kSfGeo[0][1], kSfDb[0], 0, kSfGeo[0][2]), Status::Busy);
    CHECK_EQ(fx.s.adopt(0, kSfGeo[0][0], kSfRingDw, kSfGeo[0][1], kSfDb[1], 0, kSfGeo[0][2]), Status::Busy);
    CHECK_EQ(fx.s.adopt(0, kSfGeo[0][0], kSfRingDw, kSfGeo[0][1], kSfDb[0], 0, kSfGeo[0][2] + 8), Status::Busy);
    CHECK_EQ(fx.s.retired(), t.seq);
    // The other queue is independent.
    CHECK_EQ(fx.s.adopt(1, kSfGeo[1][0], kSfRingDw, kSfGeo[1][1], kSfDb[1], 0, kSfGeo[1][2]), Status::Ok);
    CHECK_EQ(fx.s.adopt(1, kSfGeo[1][0], kSfRingDw, kSfGeo[1][1], kSfDb[1], 0, kSfGeo[1][2]), Status::Ok);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

int main() {
    testHealthySubmitLeavesNoSnapshot();
    testWaitTimeoutCapturesAndRetains();
    testWatchdogStage1CapturesBeforeKill();
    testSoftResetCapturesBeforeErasing();
    testAdoptIsIdempotentPerGeometry();
    fprintf(stderr, "test_fault_capture: OK\n");
    return 0;
}
