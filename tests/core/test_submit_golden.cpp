// SPDX-License-Identifier: MIT
// test_submit_golden.cpp — gate G6 for the scheduler. The pinned live driver's own queue code (adoptQueue /
// ringPut / queueFence / gpuRetired / retireQueueLocked / gpuSubmit / hangCheck / killWaves, sliced VERBATIM from
// the UMA-staged PhxBringup.cpp at build time into build/core/pinned_sched_body.inc by tools/check_core_arch.py
// --write-pinned-slice --slice sched) is compiled here under IOKit doubles and driven beside phx::sched::Scheduler
// with the same operations on the same fake device. What is compared, after EVERY operation:
//
//   the ring        every dword of both rings, the writeback (wptr shadow), the timestamp slots, the fences
//   the doorbells   the value of each queue's doorbell
//   the history     for every queue: head, tail, wptr, doneEnd, and each slot's seq / end / vmid / pid / hasTs
//   the status      the pinned IOReturn against the core's Status, and the sequence handed out
//   the reader      gpuRetired() against retired()
//   the watchdog    hangCheck() against tick(): which kills happen, in order, for which VMID
//
// The core is allowed to be a reimplementation only of what the pinned code DOES. The two intended differences
// are each pinned down by their own check at the end rather than hidden: the watchdog's third stage, and what a
// soft reset does to tickets taken before it.
//
// How the two sides see one device: each side owns a whole fake device (BAR0 + BAR2) and a lender of its own, and
// the test runs the same operation on each. The VMID a bind chooses can differ only through gpuRetired(), which
// the golden comparison covers, so a different VMID shows up as a different ring dword.
#include <string.h>
#include <vector>

#include "os_sim_harness.h"
#include "phx_sched.h"
#include "phx_ip.h"

using namespace phx;

// ---- the IOKit doubles: only what the eight functions name -----------------------------------------------------
typedef int IOReturn;
typedef int32_t SInt32;
static const IOReturn kIOReturnSuccess = 0, kIOReturnNotReady = 1, kIOReturnBadArgument = 2, kIOReturnBusy = 3;
static phx_os_ctx *g_os;
static void IOLockLock(void *) {}
static void IOLockUnlock(void *) {}
static void IOSleep(int us) { phx_os_sleep_us(g_os, static_cast<uint32_t>(us) * 1000u); }
static void IODelay(int us) { phx_os_delay_us(g_os, static_cast<uint32_t>(us)); }
static void IOLog(const char *, ...) {}
static SInt32 OSIncrementAtomic(volatile SInt32 *p) { return __atomic_add_fetch(p, 1, __ATOMIC_ACQ_REL); }
static uint64_t mach_absolute_time() { return phx_os_time_ns(g_os); }
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *ns) { *ns = a; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *a) { *a = ns; }

// ---- a fake device: BAR0 (ring / writeback / fence / timestamps) and BAR2 (the doorbells) ------------------------
static const uint64_t kFbBytes   = 1ull << 20;
static const uint64_t kDbBytes   = 4096;
static const uint64_t kMcBase    = 0x8000000000ull;
static const uint32_t kRingDw    = 1024;                // 4 KiB rings
// queue geometry, BAR0 byte offsets: ring (kRingDw dwords from ringOff), writeback (+32), fence (+8). Each fence is
// 4 KiB aligned and its timestamp window (fence + 0x100 .. +0x500) overlaps nothing, as on the live queues.
static const uint64_t kGeo[2][3] = {{0x1000, 0x2100, 0x4000}, {0x3000, 0x2140, 0x5000}};
static const uint64_t kDb[2] = {0x0, 0x8};

struct FakeMap {
    uint8_t *p; uint64_t len;
    // uintptr_t, as IOMemoryDescriptor::getVirtualAddress() returns it (the slice assigns one to a uintptr_t)
    uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(p); }
    uint64_t getLength() const { return len; }
};

struct Device {
    uint8_t *fb;                 // kFbBytes
    uint8_t *db;                 // kDbBytes
    uint64_t bell[2]{};          // the last value written to each doorbell
    uint64_t bells = 0;          // how many doorbell writes in all
    explicit Device(uint8_t *fb_, uint8_t *db_) : fb(fb_), db(db_) {
        memset(fb, 0, kFbBytes);
        memset(db, 0, kDbBytes);
    }
    uint64_t fence(int qi) const {
        const volatile uint32_t *f = reinterpret_cast<const volatile uint32_t *>(fb + kGeo[qi][2]);
        return static_cast<uint64_t>(f[0]) | (static_cast<uint64_t>(f[1]) << 32);
    }
};

// ---- the pinned side: the live kext's state, field for field -----------------------------------------------------
struct GpuQueue {
    bool ready, gfx;
    uint32_t ringOff, ringDw, wbOff, fenceOff, tsOff;
    uint64_t dbByte, wptr, doneEnd;
    uint64_t fseq[64], fend[64];
    uint32_t fvmid[64];
    int32_t fpid[64];
    uint64_t fSubmitNs[64];
    bool fHasTs[64];
    volatile uint32_t head, tail;
    uint64_t lastDone, lastProgress;
    uint64_t killedSeq; bool killedAll;
};
static const uint32_t kRegSqCmd = 0x1260 + 0x111b, kRegRlcSafeMode = 0xa000 + 0x0980;
static const uint32_t kFirstUserVmid = 8, kNumUserVmids = 8;
static volatile SInt32 gHangKills;
// what the pinned killWaves did, read off the device: every kill is one gHangKills increment and one SQ_CMD
// value. SQ_CMD = 0x13 | (all ? 0 : 0x80 | vmid << 28).
static uint32_t gSqCmd = 0;

struct Kill { uint32_t vmid; bool all; };

// phx::telemetry: the live conversions (PhxTelemetry.h), as the slice calls them
namespace phx { namespace telemetry {
static constexpr uint64_t kGoldenTscNsPerTick = 10ull, kMaxSingleSubmitNs = 10000000000ull, kFallbackSubmitMaxNs = 50000000ull;
static inline uint64_t ticksToNs(uint64_t s, uint64_t e) {
    if (s == 0 || e <= s) return 0;
    const uint64_t d = e - s;
    return d > (kMaxSingleSubmitNs / kGoldenTscNsPerTick) ? 0 : d * kGoldenTscNsPerTick;
}
static inline uint64_t clampFallbackNs(uint64_t a, uint64_t b) {
    if (b <= a) return 0;
    const uint64_t d = b - a;
    return d > kFallbackSubmitMaxNs ? kFallbackSubmitMaxNs : d;
}
} }

struct PinnedDev {
    Device *dev = nullptr;
    FakeMap fbStorage, dbStorage;
    FakeMap *fbAper = nullptr, *doorbellMap = nullptr;   // as the live kext's members: pointers, testable
    uint64_t fbAperLen = 0;
    GpuQueue gq[2]{};
    uint64_t gSeq = 0;
    int gHangMs = 3000, gGpuTsEnable = 1;
    uint64_t fbMcBase = kMcBase;
    void *gpuLock = nullptr, *telemetryLock = nullptr;
    bool mmio = true;
    struct HwVmid { uint32_t ctx; uint64_t lastSeq, lastUse; };
    HwVmid hwv[kNumUserVmids]{};
    vm::Space *vm = nullptr;                 // the kMaxCtx contexts (its own)
    uint64_t telemetryCalls = 0, noteSubmits = 0, tick = 0;
    struct Tele { PinnedDev *o; void addGpuTime(int32_t pid, uint64_t, bool) { if (pid > 0) o->telemetryCalls++; } } telemetry{this};
    std::vector<Kill> kills;

    void attach(Device *d) {
        dev = d;
        fbStorage = FakeMap{d->fb, kFbBytes}; dbStorage = FakeMap{d->db, kDbBytes};
        fbAper = &fbStorage; doorbellMap = &dbStorage; fbAperLen = kFbBytes;
    }
    uint64_t queueFence(const GpuQueue &q) const;
    void ringPut(GpuQueue &q, uint32_t idx, uint32_t value);
    uint64_t gpuRetired() const;
    void retireQueueLocked(GpuQueue &q);
    IOReturn gpuSubmit(uint32_t handle, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seqOut, int32_t pid);
    void hangCheck();
    void killWaves(uint32_t vmid, bool all);
    IOReturn adoptQueue(const uint64_t in[6]);
    // the live hdpFlush: the HDP dword, then the GRBM_STATUS read-back (PHX_OS_CACHE_WC_DRAIN is that sequence)
    void hdpFlush() const { phx_os_cache_maint(g_os, PHX_OS_CACHE_WC_DRAIN, nullptr, 0); }
    bool ctxLent(uint32_t handle) const { return handle && handle <= vm::kMaxCtx && vm[handle - 1].busy; }
    void *vmCtx(uint32_t handle) const { return ctxLent(handle) ? const_cast<char *>("x") : nullptr; }
    // The live vmBind, its own rule over its own hwv[]: a context keeps its VMID; a free one is taken first;
    // else the least recently used one whose submissions have retired; else wait (bounded). The register
    // writes are vmBind's, through the core's vmidProgram (which test_gpuvm checks against the live order).
    uint32_t vmBind(uint32_t handle);
    void telemetryNoteSubmit(int32_t pid, uint64_t) { if (pid > 0) noteSubmits++; }
};

// the pinned code, verbatim (tools/check_core_arch.py --write-pinned-slice --slice sched). The one thing the
// test has to add is the MMIO the slice does through wreg / rreg: the live macros, over the contract.
static void wreg(uint32_t r, uint32_t v) { if (r == kRegSqCmd) gSqCmd = v; phx_os_mmio_write(g_os, r, v); }
static uint32_t rreg(uint32_t r) { return phx_os_mmio_read(g_os, r); }

#include "../../build/core/pinned_sched_body.inc"

// vmBind, the live one over this side's hwv[] (not in the slice: it is tested against the core's lender here)
uint32_t PinnedDev::vmBind(uint32_t handle) {
    vm::Space &c = vm[handle - 1];
    const uint64_t now = ++tick;
    if (c.hw) {
        hwv[c.hw - kFirstUserVmid].lastUse = now;
        return c.hw;
    }
    int pick = -1;
    for (int spin = 0; pick < 0; spin++) {
        const uint64_t done = gpuRetired();
        uint64_t oldest = ~0ull;
        for (uint32_t i = 0; i < kNumUserVmids; i++) {
            if (!hwv[i].ctx) {
                pick = static_cast<int>(i);
                break;
            }
            if (hwv[i].lastSeq <= done && hwv[i].lastUse < oldest) {
                oldest = hwv[i].lastUse;
                pick = static_cast<int>(i);
            }
        }
        if (pick >= 0)
            break;
        if (spin > 40000)
            return 0;
        IODelay(50);
    }
    HwVmid &h = hwv[pick];
    if (h.ctx)
        vm[h.ctx - 1].hw = 0;
    h.ctx = handle;
    h.lastSeq = 0;
    h.lastUse = now;
    const uint32_t vmid = kFirstUserVmid + static_cast<uint32_t>(pick);
    c.hw = vmid;
    wreg(0x2953 + 2 * vmid, static_cast<uint32_t>(c.rootPhys | 3));
    wreg(0x2953 + 2 * vmid + 1, static_cast<uint32_t>(c.rootPhys >> 32));
    wreg(0x28E8 + vmid, 0x01fffe07);
    wreg(0x2973 + 2 * vmid, 0);
    wreg(0x2973 + 2 * vmid + 1, 0);
    wreg(0x2993 + 2 * vmid, 0xffffffff);
    wreg(0x2993 + 2 * vmid + 1, 0xf);
    vm::tlbFlush(g_os, vmid);
    return vmid;
}

// ---- the core side ---------------------------------------------------------------------------------------------
struct Hooks;
static void coreKill(void *c, uint32_t vmid, bool all);
static Status coreReset(void *c, sched::ResetPlan *plan);
static void coreGpuTime(void *c, int32_t pid, uint64_t ns, bool hw);
static void coreNoteSubmit(void *c, int32_t pid, uint64_t ns);
static void coreLost(void *c, uint64_t seq, int32_t pid);
static void coreProbeArm(void *c, uint32_t qi, uint32_t fenceOff);
struct Hooks {
    phx_os_mutex *rlcLock = nullptr;
    uint8_t *fb = nullptr;   // Item 265: the probe emulation writes kProbeMagic into the queue's fence
    std::vector<Kill> kills;
    uint64_t resets = 0, gpuTime = 0, noteSubmits = 0;
    std::vector<uint64_t> lost;
};
struct CoreDev {
    Device *dev = nullptr;
    sched::Aperture aper;
    vm::Space spaces[vm::kMaxCtx];
    vm::VmidLender lender;
    sched::Scheduler s;
    phx_os_mutex *lock = nullptr;
    phx_os_mutex *rlcLock = nullptr;   // the Gfx11 block's leaf lock (rank Rlc)
    Hooks h;
    struct R : vm::VmidLender::Retire {
        CoreDev *o;
        explicit R(CoreDev *o_) : o(o_) {}
        uint64_t gpuRetired() const override { return o->s.retired(); }
    } r{this};
    void attach(Device *d) {
        dev = d;
        aper = sched::Aperture{d->fb, kFbBytes, d->db, kDbBytes};
        lock = phx_os_mutex_alloc(g_os, "gpu", PHX_OS_RANK_GPU);
        rlcLock = phx_os_mutex_alloc(g_os, "rlc", PHX_OS_RANK_RLC);
        for (uint32_t i = 0; i < vm::kMaxCtx; i++) CHECK_EQ(spaces[i].acquire(g_os, 1), Status::Ok);
        lender.init(g_os, spaces, &r);
        sched::Ops ops{};
        h.rlcLock = rlcLock;
        h.fb = d->fb;
        ops.ctx = &h;
        ops.killWaves = coreKill; ops.softReset = coreReset; ops.gpuTime = coreGpuTime; ops.noteSubmit = coreNoteSubmit; ops.lost = coreLost;
        ops.probeArm = coreProbeArm;
        CHECK_EQ(s.init(g_os, &aper, kMcBase, lock, &lender, ops), Status::Ok);
    }
    void detach() {
        // every lent context back to the hardware first (the lender refuses to free under a busy one), then the tables
        for (uint32_t i = 1; i <= vm::kMaxCtx; i++) if (lender.lent(i)) lender.release(i);
        for (uint32_t i = 0; i < vm::kMaxCtx; i++) spaces[i].releaseChunks();
        phx_os_mutex_free(lock);
        phx_os_mutex_free(rlcLock);
    }
};
// The core's kill hook is the real one: the Gfx11 block's killWaves under its RLC leaf lock, i.e. the SAME register
// sequence -- and the same ~1 ms of RLC safe-mode polling -- as the pinned killWaves. (Only its kills are counted
// into the hooks, as the pinned side's are read off gHangKills.)
static void coreKill(void *c, uint32_t vmid, bool all) {
    Hooks *h = static_cast<Hooks *>(c);
    h->kills.push_back(Kill{vmid, all});
    // gfxKillWavesLocked takes the leaf lock itself; the scheduler hands it the Gfx ctx, so go through the
    // unlocked form under the same leaf lock here (the hook runs with gpuLock released, as the block requires).
    phx_os_mutex_lock(h->rlcLock);
    phx::ip::gfxKillWaves(g_os, vmid, all);
    phx_os_mutex_unlock(h->rlcLock);
}
static Status coreReset(void *c, sched::ResetPlan *plan) { (void)plan; static_cast<Hooks *>(c)->resets++; return Status::Ok; }
// The restarted CP retires the liveness probe: the fixture writes the probe magic into the queue's fence.
static void coreProbeArm(void *c, uint32_t, uint32_t fenceOff) {
    Hooks *h = static_cast<Hooks *>(c);
    if (!h || !h->fb) return;
    volatile uint32_t *f = reinterpret_cast<volatile uint32_t *>(h->fb + fenceOff);
    __atomic_store_n(&f[0], static_cast<uint32_t>(sched::kProbeMagic), __ATOMIC_RELEASE);
    __atomic_store_n(&f[1], static_cast<uint32_t>(sched::kProbeMagic >> 32), __ATOMIC_RELEASE);
}
static void coreGpuTime(void *c, int32_t pid, uint64_t, bool) { if (pid > 0) static_cast<Hooks *>(c)->gpuTime++; }
static void coreNoteSubmit(void *c, int32_t pid, uint64_t) { if (pid > 0) static_cast<Hooks *>(c)->noteSubmits++; }
static void coreLost(void *c, uint64_t seq, int32_t) { static_cast<Hooks *>(c)->lost.push_back(seq); }

// ---- the fake CP: follows the doorbell and writes the fence on each fence RELEASE_MEM --------------------------------
// Reads packets from rptr up to the doorbell. A hung queue (hang = true) executes nothing: rptr does not move.
struct FakeCp {
    uint64_t rptr = 0;           // absolute, like the driver's wptr: the ring position is rptr % ringDw
    bool hang = false;
    uint64_t upto = ~0ull;       // run at most to this absolute position (~0: the writeback's wptr)
    // Runs everything up to the writeback wptr (wbOff + 16: the full 64-bit value the driver stores before the
    // doorbell -- what the CP is told to read up to; the doorbell itself is only the kick). A submission may wrap
    // around the end of the ring; packets are read modulo the ring, so a wrap changes nothing here.
    void run(Device &d, int qi) {
        const uint64_t ringDw = kRingDw;
        const uint32_t *ring = reinterpret_cast<const uint32_t *>(d.fb + kGeo[qi][0]);
        const volatile uint32_t *wb = reinterpret_cast<const volatile uint32_t *>(d.fb + kGeo[qi][1] + 16);
        uint64_t wptr = static_cast<uint64_t>(wb[0]) | (static_cast<uint64_t>(wb[1]) << 32);
        if (wptr > upto) wptr = upto;
        // `upto` is one submission's end, in the ring it was submitted to: on the OTHER queue it is just a number,
        // possibly behind this CP. There is never anything to run before rptr.
        if (wptr < rptr) wptr = rptr;
        // And the run is bounded by what there is to read: a packet is never longer than its own dwords, so a
        // parser that oversteps its target is a harness bug and stops here instead of looping forever.
        for (uint64_t steps = 0; !hang && rptr < wptr; steps++) {
            CHECK(steps < 4 * kRingDw);
            const auto rd = [&](uint32_t i) { return ring[(rptr + i) % ringDw]; };
            const uint32_t dw = rd(0);
            if (dw == 0xC0064900 && rd(2) == 0x40000000) {
                // RELEASE_MEM, the fence: header, control, DATA_SEL 2 (a 64-bit value), the address lo/hi at 3/4,
                // and the value lo/hi at 5/6 -- the sequence. Dword 7 is padding.
                volatile uint32_t *f = reinterpret_cast<volatile uint32_t *>(d.fb + kGeo[qi][2]);
                f[0] = rd(5);
                f[1] = rd(6);
            }
            if (dw == 0xC0064900) rptr += 8;
            else if (dw == 0xC0023F00) rptr += 4;
            else if (dw == 0xc0065800u) rptr += 8;
            else rptr += 1;       // padding
        }
        // A packet boundary is where every submission starts and ends, so a run that was not stopped by a hang
        // lands exactly on its target.
        CHECK(hang || rptr == wptr);
    }
};

// ---- comparison ------------------------------------------------------------------------------------------------
static const char *statusOf(IOReturn r) {
    switch (r) {
    case kIOReturnSuccess: return "Ok";
    case kIOReturnNotReady: return "NotReady";
    case kIOReturnBadArgument: return "BadArgument";
    case kIOReturnBusy: return "Busy";
    }
    return "?";
}
static const char *statusOf(Status s) {
    switch (s) {
    case Status::Ok: return "Ok";
    case Status::NotReady: return "NotReady";
    case Status::BadArgument: return "BadArgument";
    case Status::Busy: return "Busy";
    default: return "other";
    }
}

struct Both {
    uint8_t fbP[kFbBytes], dbP[kDbBytes], fbC[kFbBytes], dbC[kDbBytes];
    Device dp, dc;
    CoreDev core;
    PinnedDev pinned;
    FakeCp cpP[2], cpC[2];
    uint32_t ops = 0, submissions = 0, comparedDwords = 0;
    bool parity = true;      // false once the core does what the pinned driver has no counterpart for (stage 3)
    Both() : dp(fbP, dbP), dc(fbC, dbC) {
        struct phx_os_pci_info info{};
        info.vendor = 0x1002; info.device = 0x1900;
        g_os = phx_os_ctx_create(&info);
        CHECK(g_os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 22;
        phx_os_sim_configure(g_os, &cfg);
        // the invalidation engine acks at once (test_gpuvm covers the no-ack case: there the pinned vmFlushTlb
        // gives up silently and returns a VMID anyway, the core answers Timeout)
        phx_os_sim_mmio_hook(g_os, vm::kRegInvEng17Ack, [](void *) -> uint32_t { return 0xFFFFu; }, nullptr, nullptr);
        // BAR0's doorbell model is the test's own (the doorbells are in BAR2, written as 64-bit stores)
        phx_os_sim_set_ring(g_os, reinterpret_cast<volatile uint32_t *>(dc.fb));
        core.attach(&dc);
        pinned.attach(&dp);
        pinned.vm = new vm::Space[vm::kMaxCtx];
        for (uint32_t i = 0; i < vm::kMaxCtx; i++) CHECK_EQ(pinned.vm[i].acquire(g_os, 1), Status::Ok);
        // the live kext allocates gpuLock / telemetryLock at start; the doubles only test them for null
        pinned.gpuLock = const_cast<char *>("");
        pinned.telemetryLock = const_cast<char *>("");
    }
    ~Both() {
        for (uint32_t i = 0; i < vm::kMaxCtx; i++) pinned.vm[i].releaseChunks();
        delete[] pinned.vm;
        core.detach();
        uint32_t o = 0; uint64_t by = 0;
        phx_os_sim_leaks(g_os, &o, &by);
        CHECK_EQ(o, 0u); CHECK_EQ(by, 0ull);
        phx_os_ctx_destroy(g_os);
    }
    static void readDoorbell(Device &d, int qi) {   // the doorbells, as the CP sees them
        d.bell[qi] = *reinterpret_cast<volatile uint64_t *>(d.db + kDb[qi]);
    }
    // Everything the two devices must agree on, after an operation.
    void compare(const char *what) {
        if (!parity) return;
        for (int qi = 0; qi < 2; qi++) { readDoorbell(dp, qi); readDoorbell(dc, qi); }
        // every dword of BAR0: both rings, the writebacks, the fences, the timestamp windows
        for (uint64_t o = 0; o < kFbBytes; o += 4) {
            const uint32_t a = *reinterpret_cast<const uint32_t *>(dp.fb + o), b = *reinterpret_cast<const uint32_t *>(dc.fb + o);
            if (a != b) {
                fprintf(stderr, "%s (op %u): BAR0 differs at +0x%llx: pinned %08x, core %08x\n", what, ops,
                        (unsigned long long)o, a, b);
                std::exit(1);
            }
            comparedDwords++;
        }
        for (int qi = 0; qi < 2; qi++) CHECK_EQ(dp.bell[qi], dc.bell[qi]);
        CHECK_EQ(pinned.gSeq, core.s.gSeq);
        CHECK_EQ(pinned.gpuRetired(), core.s.retired());
        CHECK_EQ(pinned.telemetryCalls, core.h.gpuTime);
        CHECK_EQ(pinned.noteSubmits, core.h.noteSubmits);
        // the watchdog: every kill on either side is recorded, with the SQ_CMD it wrote
        CHECK_EQ(pinned.kills.size(), core.h.kills.size());
        for (size_t i = 0; i < pinned.kills.size(); i++) {
            CHECK_EQ(pinned.kills[i].all ? 1 : 0, core.h.kills[i].all ? 1 : 0);
            CHECK_EQ(pinned.kills[i].vmid, core.h.kills[i].vmid);
        }
        for (int qi = 0; qi < 2; qi++) {
            const GpuQueue &p = pinned.gq[qi];
            const sched::Queue &c = core.s.q[qi];
            CHECK_EQ(p.ready ? 1 : 0, sched::isReady(c) ? 1 : 0);
            if (!p.ready) continue;
            CHECK_EQ(p.gfx ? 1 : 0, c.gfx ? 1 : 0);
            CHECK_EQ(p.wptr, c.wptr);
            CHECK_EQ(p.doneEnd, c.doneEnd);
            CHECK_EQ(p.head, c.head);
            CHECK_EQ(p.tail, c.tail);
            CHECK_EQ(p.tsOff, c.tsOff);
            for (uint32_t i = 0; i < 64; i++) {
                CHECK_EQ(p.fseq[i], c.fseq[i]);
                CHECK_EQ(p.fend[i], c.fend[i]);
                CHECK_EQ(p.fvmid[i], c.fvmid[i]);
                CHECK_EQ(p.fpid[i], c.fpid[i]);
                CHECK_EQ(p.fHasTs[i] ? 1 : 0, static_cast<int>(c.fHasTs[i]));
            }
        }
    }
};

// ---- the operations, run on both sides --------------------------------------------------------------------------
static void adopt(Both &b, int qi, const char *expect) {
    // the live adoptQueue's argument: {ringOff, ringDw, wbOff, dbByte, wptr, fenceOff | queue index}
    const uint64_t in[6] = {kGeo[qi][0], kRingDw, kGeo[qi][1], kDb[qi], 0, kGeo[qi][2] | static_cast<uint64_t>(qi)};
    const Status s = b.core.s.adopt(static_cast<uint32_t>(qi), in[0], in[1], in[2], in[3], in[4], in[5] & ~1ull);
    const IOReturn r = b.pinned.adoptQueue(in);
    b.ops++;
    if (strcmp(statusOf(s), expect) != 0 || strcmp(statusOf(r), expect) != 0) {
        fprintf(stderr, "op %u: adopt(%d) status pinned %s, core %s, expected %s\n", b.ops, qi, statusOf(r), statusOf(s), expect);
        std::exit(1);
    }
    b.compare("adopt");
}

static uint64_t submit(Both &b, uint32_t ctx, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, int32_t pid,
                       const char *expect) {
    sched::Ticket t;
    const Status s = b.core.s.submit(ctx, gfx, ibVa, ibDw, n, &t, pid);
    uint64_t pseq = 0;
    const IOReturn r = b.pinned.gpuSubmit(ctx, gfx, ibVa, ibDw, n, &pseq, pid);
    b.ops++;
    // expect = nullptr: the answer is whatever the pinned code says; the core must say the same
    if (!expect) expect = statusOf(r);
    if (strcmp(statusOf(s), expect) != 0 || strcmp(statusOf(r), expect) != 0) {
        fprintf(stderr, "op %u: submit(ctx %u, %s, n %u) status pinned %s, core %s, expected %s\n", b.ops, ctx, gfx ? "gfx" : "compute",
                n, statusOf(r), statusOf(s), expect);
        std::exit(1);
    }
    if (s == Status::Ok) { CHECK_EQ(pseq, t.seq); b.submissions++; }
    b.compare("submit");
    return s == Status::Ok ? t.seq : 0;
}

// the CP of both devices runs: executes what was submitted, writes the fences
// The GPU executes what was submitted (to the writeback's wptr, or no further than `upto`), writing the fences
// itself: the CP is the only thing that ever moves a fence.
// limitQ: the one queue that runs no further than `upto` (the submission that ends there); the other runs free.
static void gpu(Both &b, uint64_t upto = ~0ull, bool advanceNs = true, int limitQ = -1) {
    for (int qi = 0; qi < 2; qi++) {
        b.readDoorbell(b.dp, qi); b.readDoorbell(b.dc, qi);
        b.cpP[qi].upto = qi == limitQ ? upto : ~0ull; b.cpC[qi].upto = qi == limitQ ? upto : ~0ull;
        b.cpP[qi].run(b.dp, qi); b.cpC[qi].run(b.dc, qi);
        b.cpP[qi].upto = ~0ull; b.cpC[qi].upto = ~0ull;
    }
    if (advanceNs) phx_os_sim_advance(g_os, 1000000);   // the GPU takes 1 ms
    b.compare("gpu");
}

// The live kext pops a queue's history from its callers (gpuSubmit, hangCheck, snapshotTelemetry): here that is
// a step of its own, run on both sides, for the checks that look at head / doneEnd / the telemetry.
static void retire(Both &b) {
    phx_os_mutex_lock(b.core.lock);
    b.core.s.retireLocked(b.core.s.q[0]); b.core.s.retireLocked(b.core.s.q[1]);
    phx_os_mutex_unlock(b.core.lock);
    b.pinned.retireQueueLocked(b.pinned.gq[0]); b.pinned.retireQueueLocked(b.pinned.gq[1]);
    b.compare("retire");
}

static void tick(Both &b) {
    // the pinned killWaves is the slice's own body (wreg + OSIncrementAtomic): its kills are read back off the
    // device rather than recorded, from the count and the last SQ_CMD
    const SInt32 kills0 = gHangKills;
    const uint32_t sq0 = gSqCmd;
    // One "now" for both sides: the pinned hangCheck reads the clock itself (mach_absolute_time) at entry; the
    // kill it may then issue costs 1 ms of simulated polling. Take the timestamp here, run the pinned check, and
    // hand the core the SAME timestamp so both measure the hang from the same instant.
    const uint64_t now = phx_os_time_ns(g_os);
    b.pinned.hangCheck();
    if (gHangKills != kills0) {
        // the slice writes one SQ_CMD per kill; with two kills in one tick the second is the kill-all
        CHECK(gHangKills - kills0 <= 2);
        if (gHangKills - kills0 == 2) {
            b.pinned.kills.push_back(Kill{0, true}); b.pinned.kills.push_back(Kill{0, true});
        } else {
            const bool all = (gSqCmd & 0x80) == 0;
            b.pinned.kills.push_back(Kill{all ? 0u : (gSqCmd >> 28) & 0xfu, all});
        }
    }
    (void)sq0;
    b.core.s.tick(now);
    b.ops++;
    b.compare("tick");
}

int main() {
    Both b;
    // ---- 1. adoption -------------------------------------------------------------------------------------------
    adopt(b, 1, "Ok");                    // the gfx queue first: the compute one then falls back to it
    CHECK(b.pinned.gq[1].tsOff != 0);
    uint64_t va[4] = {0x1000, 0x2000, 0x800012340000ull, 0x7fff80000000ull};   // the last two: bit 47 set
    uint32_t dw[4] = {8, 64, 1, 0x3ff};
    // compute queue not adopted: compute work goes to the gfx queue, as gfx packets (no compute prefix, no VALID)
    submit(b, 1, false, va, dw, 2, 100, "Ok");
    gpu(b);
    adopt(b, 0, "Ok");
    CHECK_EQ(b.pinned.gq[0].tsOff != 0, b.core.s.q[0].tsOff != 0);   // both took it, or neither did

    // ---- 2. the packets: every shape, on both queues, with and without retirement between them ----------------
    static const uint32_t kNs[] = {0, 1, 2, 3, 7, 16};
    uint32_t seed = 0x0780;
    for (uint32_t round = 0; round < 400; round++) {
        const uint32_t ctx = 1 + seed % 12;             // 12 clients over 8 VMIDs: the lender is exercised too
        seed = seed * 1664525u + 1013904223u;
        const bool gfx = (seed >> 13) & 1;
        const uint32_t n = kNs[(seed >> 7) % 6];
        uint64_t ibVa[16];
        uint32_t ibDw[16];
        for (uint32_t i = 0; i < n; i++) {
            seed = seed * 1664525u + 1013904223u;
            // lower half, and upper half with bits 48..63 clear (RADV's placement) or set: the sign-extension
            ibVa[i] = (seed & 1) ? ((seed & 0x7ffff000ull) | 0x800000000000ull) : ((seed & 0x7ffffff000ull) | ((seed >> 31) & 1 ? 0xffff000000000000ull : 0));
            if (ibVa[i] & 0x800000000000ull) ibVa[i] |= (seed & 2) ? 0xffff000000000000ull : 0;
            seed = seed * 1664525u + 1013904223u;
            ibDw[i] = (seed % 3 == 0) ? 0 : (seed % 2000) + 1;
            ibVa[i] &= ~3ull;
        }
        const int32_t pid = (seed >> 3) % 4 == 0 ? 0 : static_cast<int32_t>(100 + (seed >> 5) % 50);
        // What the GPU does before the next submit, the same on both devices; the answer is the oracle's business
        // (the pinned code's), not the test's guess. The GPU never stalls here: a stalled GPU turns every later
        // submit into a 2 s Busy on BOTH sides (section 4 covers that path, once, on purpose), and the sim's sleep
        // yields in real time, so the stall would be paid for in wall-clock seconds, not in coverage.
        //   0..6  finishes everything submitted so far
        //   7..9  finishes exactly this submission (the CP runs up to where it ends), the rest waits one round
        const uint32_t pace = (seed >> 9) % 10;
        uint64_t seq = submit(b, ctx, gfx, ibVa, ibDw, n, pid, nullptr);
        if (seq && pace >= 7) {
            uint64_t end = 0; int q = -1;
            for (int qi = 0; qi < 2; qi++)
                for (uint32_t i = b.core.s.q[qi].head; i != b.core.s.q[qi].tail; i++)
                    if (b.core.s.q[qi].fseq[i & 63] == seq) { end = b.core.s.q[qi].fend[i & 63]; q = qi; }
            CHECK(end != 0);
            gpu(b, end, false, q);          // this queue stops where the submission ends; the other runs on
        } else {
            gpu(b, ~0ull, false);
        }
    }
    printf("  packets: %u operations, %u submissions, %u ring dwords compared after each\n", b.ops, b.submissions, b.comparedDwords);

    // ---- 3. the reader and the bad arguments --------------------------------------------------------------------
    // the history drains: the CP runs, the fences move, both sides pop their queues
    for (int i = 0; i < 8 && b.core.s.retired() != b.core.s.gSeq; i++) { gpu(b); retire(b); }
    retire(b);
    CHECK_EQ(b.core.s.retired(), b.core.s.gSeq);
    CHECK_EQ(b.core.s.q[0].head, b.core.s.q[0].tail);
    CHECK_EQ(b.core.s.q[1].head, b.core.s.q[1].tail);
    submit(b, 0, true, va, dw, 1, 1, "NotReady");                         // no such context
    submit(b, 200, true, va, dw, 1, 1, "NotReady");
    // (A null ibDw with n > 0 is NOT probed here: the pinned gpuSubmit has no argument check and would read
    // through the null pointer -- undefined in the kernel too. The core answers BadArgument; that is a defence the
    // pinned code lacks, so there is no pinned answer to be identical to.)
    {
        // n IBs that cannot fit the ring: the pinned kIOReturnBadArgument
        static uint64_t big[1024];
        static uint32_t bigDw[1024];
        for (uint32_t i = 0; i < 1024; i++) { big[i] = 0x1000; bigDw[i] = 4; }
        submit(b, 1, false, big, bigDw, 300, 1, "BadArgument");
        submit(b, 1, true, big, bigDw, 300, 1, "BadArgument");
        submit(b, 1, false, big, bigDw, 200, 1, "Ok");                    // the compute prefix + 200 IBs: fits
        gpu(b);
    }
    // timestamps off: the packets lose both RELEASE_MEMs, the ring the 16 dwords
    b.core.s.tsEnable = 0;
    b.pinned.gGpuTsEnable = 0;
    submit(b, 2, false, va, dw, 2, 7, "Ok");
    submit(b, 2, true, va, dw, 2, 7, "Ok");
    gpu(b);
    b.core.s.tsEnable = 1;
    b.pinned.gGpuTsEnable = 1;

    // ---- 4. the history fills against a hung GPU: Busy after the 2 s budget; then the ring wraps --------------------
    {
        // start from queues the GPU has fully drained, so the history's limit is measured, not assumed
        for (int i = 0; i < 4 && (b.core.s.retired() != b.core.s.gSeq || b.core.s.q[1].head != b.core.s.q[1].tail); i++) { gpu(b); retire(b); }
        CHECK_EQ(b.core.s.retired(), b.core.s.gSeq);
        CHECK_EQ(b.core.s.q[1].head, b.core.s.q[1].tail);
        // The GPU hangs, so nothing retires and the gfx ring is all there is: each submission is 2 IBs + 2
        // timestamps + the fence = 32 dwords, and the ring keeps its last 16 dwords free. With a 1024-dword ring
        // that is 31 submissions before hasSpace fails -- long before the history's 63 slots. Which limit binds is
        // geometry, and both codes apply the same one: the count is MEASURED here, then checked against it.
        b.cpC[1].hang = b.cpP[1].hang = true;
        const uint64_t needDw = 2 * 4 + 8 + 16;   // n IBs x 4, the fence, two timestamps (gfx: no compute prefix)
        const uint32_t expectFit = static_cast<uint32_t>((kRingDw - 16) / needDw);
        uint32_t inFlight = 0;
        while (true) {
            const sched::Queue &q = b.core.s.q[1];
            if (q.wptr + needDw - q.doneEnd > kRingDw - 16) break;
            submit(b, 3, true, va, dw, 2, 5, "Ok");
            inFlight++;
        }
        CHECK_EQ(inFlight, expectFit);
        CHECK(inFlight < 63);                                           // the ring, not the history, is the limit
        const uint64_t t0 = phx_os_time_ns(g_os);
        // no ring space while the GPU hangs: both sides sleep towards the 2 s budget, then answer Busy
        submit(b, 3, true, va, dw, 2, 5, "Busy");
        CHECK(phx_os_time_ns(g_os) - t0 >= 1900000000ull);
        b.compare("ring full");
        // the GPU comes back: everything finishes, the history drains, and the same submission goes through
        b.cpC[1].hang = b.cpP[1].hang = false;
        for (int i = 0; i < 8 && b.core.s.q[1].head != b.core.s.q[1].tail; i++) { gpu(b); retire(b); }
        CHECK_EQ(b.core.s.q[1].head, b.core.s.q[1].tail);
        submit(b, 3, true, va, dw, 2, 5, "Ok");
        gpu(b); retire(b);
        // enough small submissions to wrap the 1024-dword gfx ring several times (the GPU keeps up)
        const uint64_t wptr0 = b.core.s.q[1].wptr;
        for (uint32_t i = 0; i < 900; i++) {
            submit(b, 1 + i % 3, (i % 2) != 0, va, dw, i % 3, i % 7 == 0 ? 0 : 9, "Ok");
            if (i % 40 == 39) { gpu(b); retire(b); }
        }
        gpu(b); retire(b);
        CHECK(b.core.s.q[1].wptr - wptr0 > 4 * kRingDw);
        printf("  ring wrap: gfx wptr advanced %llu dwords (%u wraps)\n", (unsigned long long)(b.core.s.q[1].wptr - wptr0),
               static_cast<uint32_t>((b.core.s.q[1].wptr - wptr0) / kRingDw));
    }

    // ---- 5. the watchdog: hangCheck against tick, stage for stage -------------------------------------------------
    // The clock is per queue and restarts on every tick that sees the fence move (or the queue idle). So the hang
    // is measured from the FIRST tick that finds the queue busy with a still fence: 100 ms after that, the waves
    // of the oldest unfinished submission's VMID are killed; a full limit after THAT (stage 1 restarts the clock,
    // and the outer gate runs first), every wave.
    {
        b.pinned.gHangMs = b.core.s.hangMs = 100;
        for (int i = 0; i < 8 && (b.core.s.retired() != b.core.s.gSeq || b.core.s.q[1].head != b.core.s.q[1].tail); i++) { gpu(b); retire(b); }
        b.cpC[1].hang = b.cpP[1].hang = true;                             // the gfx queue hangs
        const uint64_t s1 = submit(b, 4, true, va, dw, 1, 11, "Ok");
        const uint64_t s2 = submit(b, 5, true, va, dw, 1, 12, "Ok");      // two in flight: the oldest is the victim
        const uint64_t t0 = phx_os_time_ns(g_os);
        tick(b);                                                           // finds it busy: the clock starts here
        CHECK(b.pinned.kills.empty());
        phx_os_sim_advance(g_os, 60000000);
        tick(b);                                                           // 60 ms: under the limit
        CHECK(b.pinned.kills.empty());
        phx_os_sim_advance(g_os, 40000000);                               // 100 ms: stage 1, the oldest's VMID
        tick(b);
        CHECK_EQ(b.pinned.kills.size(), 1u);
        CHECK(!b.pinned.kills[0].all);
        CHECK_EQ(b.pinned.kills[0].vmid, b.core.s.lender->vmidOf(4));
        const uint64_t tKill = phx_os_time_ns(g_os);
        tick(b);                                                           // no time passed: nothing more
        CHECK_EQ(b.pinned.kills.size(), 1u);
        // The outer gate is checked BEFORE any stage (now - lastProgress < limit -> continue), and stage 1 moved
        // lastProgress: so the kill-all comes a FULL limit after the kill, not limit / 2. (limit / 2 is only the
        // "still the same oldest seq" branch's extra condition, which a fresh lastProgress already satisfies.)
        // (each kill costs 1 ms of simulated polling on each side, so measure from the absolute lastProgress)
        const uint64_t prog = b.core.s.q[1].lastProgress;
        CHECK_EQ(prog, b.pinned.gq[1].lastProgress);
        while (phx_os_time_ns(g_os) - prog < 100000000ull) { tick(b); CHECK_EQ(b.pinned.kills.size(), 1u); phx_os_sim_advance(g_os, 1000000); }
        tick(b);                                                           // a full limit after the kill: stage 2, every wave
        CHECK_EQ(b.pinned.kills.size(), 2u);
        CHECK(b.pinned.kills[1].all);
        CHECK(!b.core.h.resets);                                          // not yet: stage 3 is the core's own
        (void)t0; (void)tKill;
        // the hang is over: the CP runs both submissions, and the next tick restarts the clock
        b.cpC[1].hang = b.cpP[1].hang = false;
        gpu(b); gpu(b); retire(b);
        CHECK_EQ(b.core.s.result(sched::Ticket{s1, b.core.s.generation}), Status::Ok);
        CHECK_EQ(b.core.s.result(sched::Ticket{s2, b.core.s.generation}), Status::Ok);
        phx_os_sim_advance(g_os, 50000000);
        tick(b);
        CHECK_EQ(b.pinned.kills.size(), 2u);
        b.pinned.gHangMs = b.core.s.hangMs = 3000;
    }

    // ---- 6. what the core adds: the third stage, and the tickets across a soft reset -------------------------------
    // (the pinned side has neither; it is not run here, and the kills it WOULD make are not compared)
    {
        b.core.s.hangMs = 100;
        b.cpC[1].hang = true;
        const uint64_t t0 = phx_os_time_ns(g_os);
        sched::Ticket a{}, c{};
        CHECK_EQ(b.core.s.submit(6, true, va, dw, 2, &a, 21), Status::Ok);
        CHECK_EQ(b.core.s.submit(7, true, va, dw, 1, &c, 22), Status::Ok);
        const size_t kills0 = b.core.h.kills.size();
        b.parity = false;                        // from here the core acts where the pinned driver only waits
        phx_os_sim_advance(g_os, 100000000);
        b.core.s.tick(phx_os_time_ns(g_os));                              // stage 1
        CHECK_EQ(b.core.h.kills.size(), kills0 + 1);
        // as on the pinned side: the outer gate first, so the kill-all is a full limit after the first kill
        phx_os_sim_advance(g_os, 100000000);
        b.core.s.tick(phx_os_time_ns(g_os));                              // stage 2
        CHECK_EQ(b.core.h.kills.size(), kills0 + 2);
        CHECK_EQ(b.core.h.resets, 0u);
        // Stage 2 DOES restart the clock (unlike the pinned slice, which has no third stage to reach): stage 3
        // comes a full limit after the kill-all, so the kill gets a real recovery window instead of the reset
        // firing on the very next tick with dt == 0. (The kills cost simulated time, so measure from the clock
        // stage 2 itself recorded, as section 5 does.)
        b.core.s.tick(phx_os_time_ns(g_os));
        CHECK_EQ(b.core.h.resets, 0u);                                    // dt == 0 after the kill-all: nothing
        const uint64_t prog2 = b.core.s.q[1].lastProgress;
        while (phx_os_time_ns(g_os) + 1000000ull - prog2 < 100000000ull) {  // 1 ms short of the limit
            phx_os_sim_advance(g_os, 1000000);
            b.core.s.tick(phx_os_time_ns(g_os));
            CHECK_EQ(b.core.h.resets, 0u);                                // still nothing: the window is real
        }
        phx_os_sim_advance(g_os, 2000000);
        b.core.s.tick(phx_os_time_ns(g_os));
        CHECK_EQ(b.core.h.resets, 1u);
        CHECK_EQ(b.core.h.lost.size(), 2u);
        CHECK_EQ(b.core.h.lost[0], a.seq);
        CHECK_EQ(b.core.h.lost[1], c.seq);
        CHECK_EQ(b.core.s.result(a), Status::Faulted);                    // lost: never finished, and said so
        CHECK_EQ(b.core.s.result(c), Status::Faulted);
        CHECK_EQ(b.core.s.wait(a, 1000000), Status::Faulted);             // a waiter is released at once
        CHECK_EQ(b.core.s.retired(), b.core.s.gSeq);
        // the queue is usable again, and a new ticket is Busy then Ok
        sched::Ticket d{};
        CHECK_EQ(b.core.s.submit(8, true, va, dw, 1, &d, 23), Status::Ok);
        CHECK_EQ(b.core.s.result(d), Status::Busy);
        b.cpC[1].hang = false;
        b.cpC[1].rptr = 0;                     // the reset restarted the CP too: it reads the ring from 0 again
        gpu(b);
        CHECK_EQ(b.core.s.result(d), Status::Ok);
        CHECK_EQ(b.core.s.q[1].resets, 1u);
        CHECK_EQ(b.core.s.generation, 1u);
        b.core.s.hangMs = 3000;
        (void)t0;
    }

    // (the leak check and the ctx destroy are in Both's destructor: it owns the devices)
    printf("test_submit_golden: OK (%u operations, %u submissions, %u dword comparisons, %u ring dwords each)\n",
           b.ops, b.submissions, b.comparedDwords / 4u, kRingDw);
    return 0;
}
