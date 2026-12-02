// SPDX-License-Identifier: MIT
// test_fault_capture.cpp — the first-fault snapshot, the client budget-timeout record, and the once-per-boot
// adoption guard (CPU + FakeMMIO).
//
// What the gates ask a healthy device and a broken one to be able to tell apart:
//   * a healthy submit that retires leaves NO snapshot, and a late wait on it records no timeout;
//   * a wait whose target fence already passed (a healthy short wait, retirement not yet popped) records NOTHING;
//   * a matched client timeout is EXACT evidence: same submission, same pid, same generation, real fence still
//     below the sequence. Another queue's / process's unfinished work is never borrowed as attribution;
//   * while the watchdog is armed the matched timeout is a WaitTimeout observation only (count + exact ticket),
//     so it cannot mask the watchdog's stage 1 first confirmed failure;
//   * with the watchdog disabled there is no confirmation path, and the matched timeout is the retained fault;
//   * the FIRST snapshot is retained: later kills/resets only bump laterEvents, never rewrite the cause;
//   * softReset() captures BEFORE the hardware callback (probed from inside Ops::softReset) and never fabricates a
//     fault for an idle reset;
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

static sched::WaitTimeout waitRecordOrDie(sched::Scheduler &s) {
    sched::WaitTimeout w{};
    CHECK(s.waitTimeoutSnapshot(&w));
    return w;
}

static void checkName(const sched::Fault &f, const char *want) {
    char got[sizeof f.name + 1] = {};
    std::memcpy(got, f.name, sizeof f.name);
    CHECK(std::strcmp(got, want) == 0);
}

// Nothing has happened: neither snapshot exists, and reading either is a clean "no".
static void testFreshSchedulerHasNoEvidence() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    CHECK(!fx.s.faultValid());
    sched::Fault f{};
    CHECK(!fx.s.faultSnapshot(&f));
    sched::WaitTimeout w{};
    CHECK(!fx.s.waitTimeoutSnapshot(&w));
    CHECK_EQ(fx.s.clientWaitTimeouts, 0);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// A submission that finishes is not a fault: no snapshot is taken by a watchdog pass, and a late wait on the
// retired sequence records no timeout either (it is no longer in any history).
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
    sched::WaitTimeout w{};
    CHECK(!fx.s.waitTimeoutSnapshot(&w));   // and not even a timeout observation: there is no exact ticket
    CHECK_EQ(fx.s.clientWaitTimeouts, 0);
    CHECK_EQ(fx.h.kills.size(), 0u);
    CHECK_EQ(fx.h.resets, 0u);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// The healthy short wait: the fence already passed the target, but retirement has not popped the entry yet, so
// the sequence is still in the history. The real fence, re-checked under gpuLock, says "finished": record nothing.
static void testHealthyShortTimeoutRecordsNothing() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 3000;
    const sched::Ticket t = fx.submit(1, false, 2, 21);
    fx.finish(0, t.seq);               // the GPU finished it; the retire thread has not run yet
    CHECK_EQ(fx.s.q[0].head, 0u);
    CHECK_EQ(fx.s.q[0].tail, 1u);      // still in the history
    fx.s.noteWaitTimeout(t.seq, 21);
    CHECK(!fx.s.faultValid());
    sched::WaitTimeout w{};
    CHECK(!fx.s.waitTimeoutSnapshot(&w));
    CHECK_EQ(fx.s.clientWaitTimeouts, 0);
    fx.retire();
    fx.s.noteWaitTimeout(t.seq, 21);   // now retired away entirely
    CHECK(!fx.s.faultValid());
    CHECK_EQ(fx.s.clientWaitTimeouts, 0);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// Exact attribution or nothing: the waiting pid must own the submission, the sequence must be in that queue's
// history, and its generation must still match. Unfinished work on another queue is never borrowed.
static void testWrongAttributionRecordsNothing() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 3000;
    const sched::Ticket c = fx.submit(1, false, 2, 5);    // compute, pid 5
    const sched::Ticket g = fx.submit(1, true, 1, 6);     // gfx, pid 6
    CHECK_EQ(c.seq, 1u);
    CHECK_EQ(g.seq, 2u);

    // The waiting process is not the submitter of that sequence.
    fx.s.noteWaitTimeout(g.seq, 5);
    fx.s.noteWaitTimeout(c.seq, 6);
    // No history entry at all: must not fall back to either queue's unfinished head.
    fx.s.noteWaitTimeout(9999, 6);
    // A zero sequence is not a ticket.
    fx.s.noteWaitTimeout(0, 6);
    CHECK(!fx.s.faultValid());
    sched::WaitTimeout w{};
    CHECK(!fx.s.waitTimeoutSnapshot(&w));
    CHECK_EQ(fx.s.clientWaitTimeouts, 0);

    // The exact owner, on the queue that really holds it: now it is a matched observation.
    fx.s.noteWaitTimeout(g.seq, 6);
    w = waitRecordOrDie(fx.s);
    CHECK_EQ(w.seq, g.seq);
    CHECK_EQ(w.queue, 1u);                       // gfx: not the compute queue's older submission
    CHECK_EQ(w.pid, 6);
    CHECK_EQ(w.generation, 0u);
    CHECK_EQ(w.fence, 0u);
    CHECK_EQ(w.count, 1u);
    CHECK(!fx.s.faultValid());                   // the watchdog is armed: observation, not first fault
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// A generation mismatch is stale evidence: the history slot does not carry the generation the caller's Ticket
// was issued in, so the record is dropped rather than attributed.
static void testStaleGenerationRecordsNothing() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 3000;
    const sched::Ticket t = fx.submit(1, false, 1, 9);
    fx.s.q[0].generation = 1;          // white box: a bump that would have cleared/reused the history
    fx.s.noteWaitTimeout(t.seq, 9);
    sched::WaitTimeout w{};
    CHECK(!fx.s.waitTimeoutSnapshot(&w));
    CHECK_EQ(fx.s.clientWaitTimeouts, 0);
    fx.s.q[0].generation = 0;          // the matching generation: the same call now records
    fx.s.noteWaitTimeout(t.seq, 9);
    w = waitRecordOrDie(fx.s);
    CHECK_EQ(w.seq, t.seq);
    CHECK_EQ(w.generation, 0u);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// The watchdog is armed: a matched client timeout is its own observable event and must NOT occupy the first
// fault. The watchdog's stage 1 remains the first confirmed GPU failure, and retains it through stages 2 and 3.
static void testMatchedTimeoutIsObservationWhileWatchdogArmed() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 3000;
    fx.h.namePid = 77;
    std::memcpy(fx.h.name, "vkprobe", 8);
    const sched::Ticket t = fx.submit(1, false, 2, 77);
    CHECK_EQ(t.seq, 1u);

    fx.s.noteWaitTimeout(t.seq, 77);
    CHECK(!fx.s.faultValid());                   // the client budget alone is not a confirmed GPU fault
    sched::Fault f{};
    CHECK(!fx.s.faultSnapshot(&f));
    const sched::WaitTimeout w = waitRecordOrDie(fx.s);
    CHECK_EQ(w.seq, t.seq);
    CHECK_EQ(w.fence, 0u);
    CHECK_EQ(w.queue, 0u);
    CHECK_EQ(w.generation, 0u);
    CHECK_EQ(w.pid, 77);
    CHECK_EQ(w.count, 1u);
    CHECK(w.submitNs > 0);
    CHECK(w.nowNs >= w.submitNs);
    CHECK_EQ(fx.s.clientWaitTimeouts, 1);

    // The queue stays stuck: stage 1 is the first confirmed failure and names the exact submission.
    fx.s.tick(1000000000ull);                    // establishes lastProgress
    fx.s.tick(4000000000ull);                    // stage 1
    CHECK_EQ(fx.h.kills.size(), 1u);
    const sched::Fault s1 = snapshotOrDie(fx.s);
    CHECK_EQ(s1.reason, static_cast<uint32_t>(sched::FaultReason::HangStage1));
    CHECK_EQ(s1.stage, 1u);
    CHECK_EQ(s1.seq, t.seq);
    CHECK_EQ(s1.pid, 77);
    CHECK_EQ(s1.queue, 0u);
    CHECK_EQ(s1.generation, 0u);
    CHECK_EQ(s1.laterEvents, 0u);
    checkName(s1, "vkprobe");

    // A second matched timeout while the watchdog is armed: counted, and the retained cause is untouched.
    fx.s.noteWaitTimeout(t.seq, 77);
    CHECK_EQ(fx.s.clientWaitTimeouts, 2);
    const sched::WaitTimeout w2 = waitRecordOrDie(fx.s);
    CHECK_EQ(w2.count, 2u);
    CHECK_EQ(fx.s.faultSnapshot(&f) ? f.reason : 0u, static_cast<uint32_t>(sched::FaultReason::HangStage1));
    CHECK_EQ(f.laterEvents, 0u);

    fx.s.tick(7000000000ull);                    // stage 2 (kill all)
    CHECK_EQ(fx.h.kills.size(), 2u);
    fx.s.tick(10000000000ull);                   // stage 3: soft reset
    CHECK_EQ(fx.h.resets, 1u);
    const sched::Fault again = snapshotOrDie(fx.s);
    CHECK_EQ(again.reason, static_cast<uint32_t>(sched::FaultReason::HangStage1));
    CHECK_EQ(again.seq, t.seq);
    CHECK(again.laterEvents >= 2u);              // stage 2 and stage 3, at least
    // After the reset the history is gone: the same late call cannot add a timeout record either.
    const int32_t before = fx.s.clientWaitTimeouts;
    fx.s.noteWaitTimeout(t.seq, 77);
    CHECK_EQ(fx.s.clientWaitTimeouts, before);
    // The retained generation is what result() reports Faulted for; the live generation has moved on.
    CHECK_EQ(fx.s.result(t), Status::Faulted);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// The watchdog disabled: there is no confirmation path, so the matched timeout IS the retained first fault, with
// the full evidence the snapshot normally carries.
static void testWaitTimeoutIsFirstFaultOnlyWithoutWatchdog() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 0;
    fx.h.namePid = 77;
    std::memcpy(fx.h.name, "vkprobe", 8);
    const sched::Ticket t = fx.submit(1, false, 2, 77);
    CHECK_EQ(t.seq, 1u);
    CHECK_EQ(t.generation, 0u);

    fx.s.noteWaitTimeout(t.seq, 77);
    const sched::Fault f = snapshotOrDie(fx.s);
    CHECK_EQ(f.reason, static_cast<uint32_t>(sched::FaultReason::WaitTimeout));
    CHECK_EQ(f.queue, 0u);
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
    CHECK_EQ(f.vmCtx, 1u);                       // the context the VMID was bound to
    CHECK_EQ(f.vmLastSeq, t.seq);
    checkName(f, "vkprobe");

    // A second matched timeout counts itself; the retained snapshot never changes.
    fx.s.noteWaitTimeout(t.seq, 77);
    CHECK_EQ(fx.s.clientWaitTimeouts, 2);
    const sched::Fault again = snapshotOrDie(fx.s);
    CHECK_EQ(again.reason, static_cast<uint32_t>(sched::FaultReason::WaitTimeout));
    CHECK_EQ(again.seq, t.seq);
    CHECK_EQ(again.laterEvents, 1u);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// softReset captures BEFORE the hardware callback, from inside Ops::softReset (the ordering probe), and an idle
// reset captures nothing.
static void testSoftResetCapturesBeforeHardwareCallback() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    // Idle: an empty reset is not evidence, and the callback sees no fault.
    CHECK_EQ(fx.s.softReset(), Status::Ok);
    CHECK_EQ(fx.h.resets, 1u);
    CHECK_EQ(fx.h.faultValidAtReset, 0u);
    CHECK(!fx.s.faultValid());

    const sched::Ticket t = fx.submit(1, false, 1, 9);
    CHECK_EQ(t.seq, 1u);
    CHECK_EQ(t.generation, 1u);                  // the idle reset above bumped it
    CHECK_EQ(fx.s.softReset(), Status::Ok);
    CHECK_EQ(fx.h.resets, 2u);
    CHECK_EQ(fx.h.faultValidAtReset, 1u);        // published before the hardware was touched
    CHECK_EQ(fx.h.faultReasonAtReset, static_cast<uint32_t>(sched::FaultReason::SoftReset));
    const sched::Fault f = snapshotOrDie(fx.s);
    CHECK_EQ(f.reason, static_cast<uint32_t>(sched::FaultReason::SoftReset));
    CHECK_EQ(f.queue, 0u);
    CHECK_EQ(f.stage, 0u);
    CHECK_EQ(f.seq, t.seq);
    CHECK_EQ(f.pid, 9);
    CHECK_EQ(f.generation, t.generation);        // captured before this reset's bump: the ticket's generation
    CHECK_EQ(f.head, 0u);
    CHECK_EQ(f.tail, 1u);                        // the history as it was, not the cleared one
    CHECK_EQ(fx.s.result(t), Status::Faulted);
    CHECK_EQ(fx.s.softResets, 2);
    fx.teardown();
    phx_os_ctx_destroy(os);
}

// A reset after the watchdog already named the cause keeps that cause: the callback still sees the first
// snapshot, never a SoftReset overwrite.
static void testSoftResetRetainsEarlierWatchdogCapture() {
    SchedFixture fx;
    phx_os_ctx *os = makeOs();
    fx.init(os);
    fx.giveSpace(1);
    fx.s.hangMs = 3000;
    const sched::Ticket t = fx.submit(1, true, 1, 3);
    fx.s.tick(1000000000ull);
    fx.s.tick(4000000000ull);                    // stage 1 captures
    CHECK_EQ(fx.s.softReset(), Status::Ok);
    CHECK_EQ(fx.h.faultValidAtReset, 1u);
    CHECK_EQ(fx.h.faultReasonAtReset, static_cast<uint32_t>(sched::FaultReason::HangStage1));
    const sched::Fault f = snapshotOrDie(fx.s);
    CHECK_EQ(f.reason, static_cast<uint32_t>(sched::FaultReason::HangStage1));
    CHECK_EQ(f.seq, t.seq);
    CHECK_EQ(f.queue, 1u);
    CHECK_EQ(f.generation, 0u);
    CHECK_EQ(f.laterEvents, 1u);                 // the reset is a later event, not a new cause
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
    testFreshSchedulerHasNoEvidence();
    testHealthySubmitLeavesNoSnapshot();
    testHealthyShortTimeoutRecordsNothing();
    testWrongAttributionRecordsNothing();
    testStaleGenerationRecordsNothing();
    testMatchedTimeoutIsObservationWhileWatchdogArmed();
    testWaitTimeoutIsFirstFaultOnlyWithoutWatchdog();
    testSoftResetCapturesBeforeHardwareCallback();
    testSoftResetRetainsEarlierWatchdogCapture();
    testAdoptIsIdempotentPerGeometry();
    fprintf(stderr, "test_fault_capture: OK\n");
    return 0;
}
