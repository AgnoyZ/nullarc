// SPDX-License-Identifier: MIT
// sched_fixture.h — one Scheduler over the fake BAR0 / BAR2 for test_watchdog, test_softreset and the TSan churn.
//
// The apertures are plain memory the test owns (what the shell maps); the fixture is a GPU that finishes exactly
// the submissions it is told to (fences written by finish()), and a watchdog thread is NOT started -- the tests
// call tick() with a clock of their own.
#ifndef PHX_TEST_SCHED_FIXTURE_H
#define PHX_TEST_SCHED_FIXTURE_H

#include "os_sim_harness.h"
#include "phx_sched.h"
#include "phx_ip.h"

namespace phx {
namespace test {

inline constexpr uint64_t kSfFbBytes = 1u << 20, kSfDbBytes = 4096, kSfMcBase = 0x8000000000ull;
inline constexpr uint32_t kSfRingDw = 1024;
// ring, writeback, fence offsets per queue (gfx = 0, compute = 1); doorbell bytes
inline constexpr uint64_t kSfGeo[2][3] = {{0x1000, 0x2100, 0x4000}, {0x3000, 0x2140, 0x5000}};
inline constexpr uint64_t kSfDb[2] = {0, 8};

struct SchedHooks {
    struct Kill { uint32_t vmid; bool all; uint64_t at; };
    std::vector<Kill> kills;
    uint64_t resets = 0, gpuTimeNs = 0, hwTime = 0, submits = 0;
    std::vector<uint64_t> lost;
    std::atomic<uint32_t> lockViolations{0};
    int32_t namePid = 0;                 // the pid the fake telemetry knows...
    char name[16] = {};                  // ... and the proc_name it returns for it
    // The reset-ordering probe: what the snapshot looked like when Ops::softReset (the hardware callback) ran.
    uint32_t faultValidAtReset = 0;      // faultValid() from inside the callback
    uint32_t faultReasonAtReset = 0;     // the retained reason, 0 when none
    // Ordering probes for the reset state machine: the generation observed inside Ops::softReset (before the bump)
    // and inside Ops::lost (which must run after generation was bumped, so the lost tickets' range is tagged with
    // the old generation without exposing a mid-reset generation).
    uint32_t genAtReset = 0;
    uint32_t genAtLost = 0;
    bool sawLost = false;
    // Item 265: the reset plan the fixture's Ops::softReset returns, the status it returns, and the liveness probe
    // emulation: `probeSilent` makes the fake CP never retire the probe (a dead ring); otherwise probeArm stores
    // kProbeMagic into the queue's fence synchronously (the CP retiring the probe packet).
    sched::ResetPlan resetPlan{};
    bool            resetPlanSet = false;
    Status          resetStatus = Status::Ok;
    bool            probeSilent = false;
    uint32_t        probeCompletions = 0;
};

struct SchedFixture {
    struct Ctx {
        phx_os_ctx *os;
        SchedHooks *h;
        phx_os_mutex *rlc;
        sched::Scheduler *s;
        uint8_t *fb;
    } c;
    std::vector<uint8_t> fb, db;
    sched::Aperture aper;
    vm::Space spaces[vm::kMaxCtx];
    vm::VmidLender lender;
    sched::Scheduler s;
    phx_os_mutex *gpuLock = nullptr, *rlcLock = nullptr;
    SchedHooks h;
    struct R : vm::VmidLender::Retire {
        SchedFixture *o;
        explicit R(SchedFixture *o_) : o(o_) {}
        uint64_t gpuRetired() const override { return o->s.retired(); }
    } r{this};
    uint32_t ibDw[64] = {};      // each submission's IB length in dwords
    uint64_t ibVa[64] = {};      // ... and its GPU-visible address (upper half: sign-extended in the packet)

    static void kill(void *cv, uint32_t vmid, bool all) {
        Ctx *c = static_cast<Ctx *>(cv);
        c->h->kills.push_back(SchedHooks::Kill{vmid, all, phx_os_time_ns(c->os)});
        // the real register sequence (the Gfx11 block's), so a kill costs the same simulated polling as live
        phx_os_mutex_lock(c->rlc);
        (void)ip::gfxKillWaves(c->os, vmid, all);
        phx_os_mutex_unlock(c->rlc);
    }
    static Status reset(void *cv, sched::ResetPlan *plan) {
        Ctx *c = static_cast<Ctx *>(cv);
        c->h->resets++;
        // The ordering probe: softReset() must have published the snapshot BEFORE it calls the hardware, so the
        // callback sees the evidence it is about to erase. (Runs with gpuLock NOT held, as the IP layer's does.)
        c->h->faultValidAtReset = c->s->faultValid() ? 1u : 0u;
        sched::Fault f{};
        c->h->faultReasonAtReset = c->s->faultSnapshot(&f) ? f.reason : 0u;
        c->h->genAtReset = __atomic_load_n(&c->s->generation, __ATOMIC_ACQUIRE);
        if (plan && c->h->resetPlanSet) *plan = c->h->resetPlan;
        return c->h->resetStatus;
    }
    // The liveness-probe emulation: the restarted CP retires the NOP+RELEASE_MEM probe by writing kProbeMagic to
    // the queue's fence. Synchronous and single-threaded, so TSan sees no helper-thread race.
    static void probeArm(void *cv, uint32_t qi, uint32_t fenceOff) {
        Ctx *c = static_cast<Ctx *>(cv);
        if (!c || !c->h || c->h->probeSilent || qi > 1 || !c->fb) return;
        volatile uint32_t *f = reinterpret_cast<volatile uint32_t *>(c->fb + fenceOff);
        __atomic_store_n(&f[0], static_cast<uint32_t>(sched::kProbeMagic), __ATOMIC_RELEASE);
        __atomic_store_n(&f[1], static_cast<uint32_t>(sched::kProbeMagic >> 32), __ATOMIC_RELEASE);
        c->h->probeCompletions++;
    }
    static void gpuTime(void *cv, int32_t pid, uint64_t ns, bool hw) {
        SchedHooks *h = static_cast<Ctx *>(cv)->h;
        if (pid > 0) { h->gpuTimeNs += ns; if (hw) h->hwTime++; }
    }
    static void noteSubmit(void *cv, int32_t pid, uint64_t) { if (pid > 0) static_cast<Ctx *>(cv)->h->submits++; }
    static void lost(void *cv, uint64_t seq, int32_t) {
        Ctx *c = static_cast<Ctx *>(cv);
        c->h->lost.push_back(seq);
        c->h->sawLost = true;
        c->h->genAtLost = __atomic_load_n(&c->s->generation, __ATOMIC_ACQUIRE);
    }
    // The first-fault capture's phone-a-friend: a bounded copy under gpuLock, as the shell's does.
    static uint32_t procName(void *cv, int32_t pid, char *out, uint32_t cap) {
        SchedHooks *h = static_cast<Ctx *>(cv)->h;
        if (!out || !cap || pid <= 0 || pid != h->namePid) return 0;
        uint32_t n = 0;
        while (n + 1 < cap && h->name[n]) { out[n] = h->name[n]; n++; }
        out[n] = '\0';
        return n;
    }

    void init(phx_os_ctx *os) {
        c = Ctx{os, &h, nullptr, &s, nullptr};
        fb.assign(kSfFbBytes, 0); db.assign(kSfDbBytes, 0);
        c.fb = fb.data();
        aper = sched::Aperture{fb.data(), kSfFbBytes, db.data(), kSfDbBytes};
        gpuLock = phx_os_mutex_alloc(os, "gpu", PHX_OS_RANK_GPU);
        rlcLock = phx_os_mutex_alloc(os, "rlc", PHX_OS_RANK_RLC);
        c.rlc = rlcLock;
        lender.init(os, spaces, &r);
        phx_os_mutex_lock(gpuLock);   // the live init: everything but the publish under the lock
        CHECK_EQ(s.init(os, &aper, kSfMcBase, gpuLock, &lender, makeOps()), Status::Ok);
        phx_os_mutex_unlock(gpuLock);
        for (uint32_t qi = 0; qi < 2; qi++)
            CHECK_EQ(s.adopt(qi, kSfGeo[qi][0], kSfRingDw, kSfGeo[qi][1], kSfDb[qi], 0, kSfGeo[qi][2]), Status::Ok);
    }
    sched::Ops makeOps() {
        sched::Ops ops{};
        ops.ctx = &c;
        ops.killWaves = kill; ops.softReset = reset; ops.gpuTime = gpuTime; ops.noteSubmit = noteSubmit; ops.lost = lost;
        ops.procName = procName;
        ops.probeArm = probeArm;
        return ops;
    }
    // context `ctx` gets a VM space (tables) and may submit
    void giveSpace(uint32_t ctx) { CHECK_EQ(spaces[ctx - 1].acquire(c.os, 4), Status::Ok); }
    // The GPU finishes every submission up to (and including) sequence `seq` on queue qi: the fence is the
    // RELEASE_MEM the CP executes, written lo then hi as the hardware does. Caller retires.
    void finish(uint32_t qi, uint64_t seq) {
        volatile uint32_t *f = reinterpret_cast<volatile uint32_t *>(fb.data() + kSfGeo[qi][2]);
        __atomic_store_n(&f[0], static_cast<uint32_t>(seq), __ATOMIC_RELEASE);
        __atomic_store_n(&f[1], static_cast<uint32_t>(seq >> 32), __ATOMIC_RELEASE);
    }
    void retire() {
        phx_os_mutex_lock(gpuLock);
        s.retireLocked(s.q[0]); s.retireLocked(s.q[1]);
        phx_os_mutex_unlock(gpuLock);
    }
    // a submission's ticket: what the tests hand around
    sched::Ticket submit(uint32_t ctx, bool gfx, uint32_t n, int32_t pid = 1) {
        sched::Ticket t{};
        CHECK_EQ(s.submit(ctx, gfx, ibVa, ibDw, n, &t, pid), Status::Ok);
        return t;
    }
    void teardown() {
        for (uint32_t i = 1; i <= vm::kMaxCtx; i++) if (lender.lent(i)) lender.release(i);
        for (uint32_t i = 0; i < vm::kMaxCtx; i++) spaces[i].releaseChunks();
        phx_os_mutex_free(gpuLock);
        phx_os_mutex_free(rlcLock);
    }
    // the fake CP never reads the IBs: only the packets' pointers and lengths matter to the ring
    SchedFixture() {
        for (uint32_t i = 0; i < 64; i++) { ibVa[i] = 0xffffffff00000000ull + i * 0x1000ull; ibDw[i] = 4 + i; }
    }
};

} // namespace phx::test
} // namespace phx

#endif
