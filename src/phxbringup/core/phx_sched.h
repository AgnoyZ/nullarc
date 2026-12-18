// SPDX-License-Identifier: MIT
// phx_sched.h — the ring scheduler of phx_core (blueprint §2.3). OS-agnostic: no IOKit, no STL, fixed capacity,
// talking to the OS only through os_iface.h. Everything here compiles as a user-space test under
// ASan/UBSan/TSan and as a kernel object under -mkernel -fapple-kext -nostdinc.
//
// What moves here from the live PhxBringup.cpp:
//   adoptQueue / GpuQueue / ringPut / queueFence                  -> Scheduler::adopt / Queue (sched/ring.cpp)
//   gpuSubmit (the PM4 packets)                                   -> Scheduler::submit   (sched/submit.cpp)
//   gpuRetired / retireQueueLocked                                -> Scheduler::retired / retireLocked
//   hangCheck / hangTick (the 500 ms timer)                       -> Scheduler::tick     (sched/watchdog.cpp)
//   (nothing: the pinned driver has no reset path)                -> Scheduler::softReset (sched/softreset.cpp)
//
// The packets are the live ones, dword for dword: the compute prefix, RELEASE_MEM (timestamp), INDIRECT_BUFFER
// (with the canonical sign-extension an upper-half IB needs) and RELEASE_MEM (fence). test_submit_golden runs
// the pinned gpuSubmit, sliced verbatim out of the UMA-STAGED source, beside this code over the same fake
// device and compares the ring, the writeback, the doorbell and the history after every operation.
//
// Two things are deliberately NOT what the pinned code does:
//   1. The watchdog has a third stage. hangCheck kills the waves of one VMID, then every wave, and then -- if
//      the queue is STILL stuck -- nothing more, forever. tick() goes on to softReset().
//   2. A queue can be reset without reloading the driver. softReset() drops the work that will never finish,
//      restarts the ring, and bumps `generation`: a ticket from before the reset reports Faulted (its submission
//      was lost), never Busy-forever. Every waiter that polls gpuRetired() is released by the same reset, since
//      the fence is set to the newest sequence.
//
// Lock rule: the queue state, the VMID binding and the packets are written under gpuLock (rank Gpu). Three
// things run with NO lock held: retireLocked's caller is tick() which takes gpuLock itself; the retry sleep in
// submit() (phx_os_sleep_us may block: illegal under a mutex); and Ops::softReset, which the IP layer runs
// under its own leaf lock (Rlc), so gpuLock must be released first -- exactly as the pinned hangCheck releases
// gpuLock before killWaves.
//
// The lock-free reader (retired) is the pinned gpuRetired()'s idiom: the entry is written, a compiler barrier
// follows, then `tail` moves past it; the reader loads `tail`, then `head`, then the entries. It is written
// with the __atomic builtins on the same volatile fields, which cost nothing on x86 (plain mov) and let
// ThreadSanitizer check the pattern instead of reporting the idiom itself.
#pragma once

#include "os_iface.h"
#include "phx_err.h"
#include "phx_atomic.h"
#include "phx_vm.h"
#include "../../common/phx_ctx_recovery.h"

namespace phx {
namespace sched {

// ---- geometry: the live kext's ---------------------------------------------------------------------------------------
static constexpr uint32_t kQueues        = 2;      // 0 = compute, 1 = gfx
static constexpr uint32_t kDepth         = 64;     // history slots per queue (fseq / fend / ...)
static constexpr uint32_t kMaxOutstanding = 63;    // at most 63 in flight, so one slot is always spare
static constexpr uint64_t kRetryBudgetNs = 2000000000ull;   // submit waits this long for ring space, then Busy
static constexpr uint64_t kRingKeepDw    = 16;     // the ring's last 16 dwords are never used (the CP needs them)
static constexpr uint32_t kWbWptrOff     = 16;     // the CP reads its wptr writeback at wbOff + 16

// GPU timestamps (the live PhxTelemetry.h constants): the counter is a 100 MHz clock, one submission is at
// most 10 s, and the fallback (submit .. retire, no hardware timestamp) is capped at 50 ms.
static constexpr uint64_t kNsPerTick           = 10ull;
static constexpr uint64_t kMaxSingleSubmitNs   = 10000000000ull;
static constexpr uint64_t kFallbackSubmitMaxNs = 50000000ull;

// ---- the two BAR apertures, mapped by the backend ---------------------------------------------------------------------
// Ring, fence, writeback and timestamps live in VRAM reached through BAR0; the doorbells through BAR2. This is
// memory, not a service, so it is data handed over at init (the backend maps both; the pure layer only loads and
// stores through them) and the os_iface contract stays closed.
struct Aperture {
    uint8_t *fb       = nullptr;   // BAR0: the framebuffer aperture (write-combined), kva
    uint64_t fbBytes  = 0;
    uint8_t *doorbell = nullptr;   // BAR2: the doorbell aperture, kva
    uint64_t doorbellBytes = 0;
};

// ---- a queue (= GpuQueue) -------------------------------------------------------------------------------------------
// Sequence numbers are global across the queues; each queue's fence holds the last sequence it finished, and
// fseq / fend keep its outstanding submissions in order (sequence, ring position after it).
struct Queue {
    volatile uint32_t ready;              // bool, as a word: read without the lock
    bool     gfx;
    uint32_t ringOff, ringDw, wbOff, fenceOff, tsOff;
    uint64_t dbByte, wptr, doneEnd;
    volatile uint64_t fseq[kDepth], fend[kDepth];
    volatile uint32_t fvmid[kDepth];      // the hardware VMID each outstanding submission runs under
    volatile uint32_t fctx[kDepth];       // the GPUVM context handle each outstanding submission belongs to
    volatile uint32_t fgen[kDepth];       // the scheduler generation its Ticket carries (exact-attribution check)
    volatile int32_t  fpid[kDepth];
    volatile uint64_t fSubmitNs[kDepth];
    volatile uint32_t fHasTs[kDepth];     // bool, as a word
    volatile uint32_t head, tail;
    uint64_t lastDone, lastProgress;      // the watchdog's view: the fence seen last, and when it last moved
    uint64_t killedSeq;
    uint32_t killedCtx;                   // context handle targeted by stage-1 kill (for recovery attribution)
    bool     killedAll;
    uint32_t generation;                  // +1 at every soft reset
    uint32_t resets;                      // how many soft resets this queue went through
};

// hdpFlush(): drains the host data path before a doorbell (PHX_OS_CACHE_WC_DRAIN is the backend's, the exact
// live sequence: sfence, read-back, HDP flush, GRBM_STATUS read, mfence).
// The history's sequence numbers are written under gpuLock and ALSO read without it (retired(), the live
// gpuRetired's lock-free reader): both sides go through the atomic helpers, so the race-free proof of the
// writer / reader pair is the compiler's, not a comment's. The readers' acquire on head / tail orders them.
static inline uint64_t histLoad(const volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static inline void histStore(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELAXED); }
static inline void hdpFlush(phx_os_ctx *os) { phx_os_cache_maint(os, PHX_OS_CACHE_WC_DRAIN, nullptr, 0); }
// Whether a queue is adopted; the reader loads it without the lock.
static inline bool isReady(const Queue &c) { return __atomic_load_n(&c.ready, __ATOMIC_ACQUIRE) != 0; }

// ---- what a submission gets back ------------------------------------------------------------------------------------
struct Ticket {
    uint64_t seq = 0;        // 0 = nothing was submitted
    uint32_t generation = 0; // the scheduler's generation at submission
};

// ---- what the scheduler needs from the rest of the driver -----------------------------------------------------------
struct Ops {
    void *ctx = nullptr;
    // gfx_v11_0_ring_soft_recovery: SQ_CMD kill of one VMID's waves, or of every wave. Called with gpuLock NOT
    // held (it takes the RLC lock, a leaf). Required.
    void (*killWaves)(void *ctx, uint32_t vmid, bool all) = nullptr;
    // The IP layer's reset (ip::Device::softReset). Called with gpuLock NOT held: the IP blocks take their own
    // leaf locks. Required.
    void (*softReset)(void *ctx) = nullptr;
    // Telemetry, the live retireQueueLocked's calls (optional). gpuTime runs under gpuLock.
    void (*gpuTime)(void *ctx, int32_t pid, uint64_t gpuNs, bool fromHw) = nullptr;
    void (*noteSubmit)(void *ctx, int32_t pid, uint64_t submitNs) = nullptr;
    // A submission dropped by a soft reset (it will never finish). Runs under gpuLock, before the queue is
    // restarted, so the shell can account for it and tell the client (optional).
    void (*lost)(void *ctx, uint64_t seq, int32_t pid) = nullptr;
    // The process name for the first-fault snapshot, resolved ONCE at capture time (optional). Runs under gpuLock;
    // the shell's implementation takes its telemetry lock, which is rank Telemetry (3) -- Gpu (2) -> Telemetry (3)
    // is the documented ascending order. Returns the length copied (0 when unknown). No allocation, no blocking.
    uint32_t (*procName)(void *ctx, int32_t pid, char *out, uint32_t cap) = nullptr;
};

// ---- the first-fault snapshot ---------------------------------------------------------------------------------------
// Captured ONCE, at the first evidence that a submission cannot finish: the watchdog's stage 1 (the earliest point,
// where the queue history and the VMID binding are still intact), a client wait that timed out, or a reset that
// finds no earlier capture. Written under gpuLock with no allocation and no logging, and retained across every
// later kill/reset (laterEvents counts them), so the consequence never overwrites the cause.
enum class FaultReason : uint32_t {
    None = 0, HangStage1 = 1, HangStage2 = 2, HangStage3 = 3,
    WaitTimeout = 4,   // only when the watchdog is disabled (no confirmation path); otherwise a WaitTimeout record
    SoftReset = 5,
};
// A matched client budget timeout. It is NOT the first-fault snapshot: while the watchdog is armed, only the
// watchdog/soft-reset paths may occupy that snapshot, so a short or even a long client wait cannot mask the first
// confirmed GPU failure. It is recorded (precise queue, generation, pid and fence, re-checked under gpuLock) and
// counted, so a budget timeout is still observable as its own event.
struct WaitTimeout {
    uint64_t seq;          // the exact ticket the client waited on
    uint64_t fence;        // that queue's real fence at the call (always < seq when recorded)
    uint64_t nowNs;        // when the timeout was observed
    uint64_t submitNs;     // when seq was submitted
    uint32_t queue;        // 0 compute, 1 gfx
    uint32_t generation;   // the generation seq's Ticket carries
    int32_t  pid;          // the waiting process (and the submission's pid)
    uint32_t count;        // matched client timeouts so far this boot
};

struct Fault {
    uint32_t valid;        // 1 once captured; the lock-free publication is the separate faultPublished flag
    uint32_t reason;       // FaultReason
    uint32_t queue;        // 0 compute, 1 gfx, 0xFFFFFFFF when no queue can be named
    uint32_t stage;        // watchdog stage (1..3), 0 for a wait timeout / reset
    uint32_t generation;   // the scheduler generation at capture: a ticket carrying it is Faulted, not Busy
    uint32_t vmid;         // the hardware VMID of the oldest unfinished submission (0 unknown)
    uint32_t resets;       // that queue's soft-reset count at capture
    uint32_t laterEvents;  // further fault events after the retained capture; the snapshot itself never changes
    int32_t  pid;          // the submitting process
    char     name[16];     // its proc_name at capture ("" when unavailable)
    uint64_t seq;          // the oldest unfinished sequence (0 when none was in flight)
    uint64_t fence;        // the queue's fence at capture
    uint64_t nowNs;        // capture time (monotonic)
    uint64_t submitNs;     // when seq was submitted (0 when unknown)
    uint32_t head, tail;   // the queue's history window at capture
    uint32_t wptr, doneEnd;
    uint32_t vmCtx;        // the context the VMID was bound to (GPUVM's last transition for it)
    uint64_t vmLastSeq;    // the newest sequence noted on that VMID
};

// ---- the scheduler -------------------------------------------------------------------------------------------------
// The state is one object with no heap and no allocation after init. `gpuLock` is the device's (rank Gpu), owned
// by the shell; the scheduler never frees it.
struct Scheduler {
    // A range of sequence numbers dropped by one soft reset: everything in [lo, hi] was in flight and is lost.
    struct Lost {
        uint64_t lo, hi;
        uint32_t generation;   // the generation BEFORE the reset, i.e. the one the tickets carry
    };
    static constexpr uint32_t kLostHistory = 8;
    // A reset with both queues in flight records TWO ranges (one per queue), so kLostHistory ranges cover fewer
    // than kLostHistory resets: a ticket can be older than what is remembered while its generation distance still
    // looks recent. What was evicted is therefore tracked by generation, not inferred from the count.

    phx_os_ctx    *os     = nullptr;
    const Aperture *aper  = nullptr;
    phx_os_mutex  *gpuLock = nullptr;
    vm::VmidLender *lender = nullptr;   // the VMID lender (vm/gpuvm.cpp): submit binds under gpuLock
    Ops            ops{};
    uint64_t       mcBase = 0;          // = fbMcBase: a BAR0 offset X is the GPU address mcBase + X in a packet

    Queue    q[kQueues]{};
    volatile uint64_t gSeq;             // the newest sequence PUBLISHED (its queue history holds it); monotonic
    volatile uint64_t gNext;            // the sequence allocator (the next ticket's number): >= gSeq while a
                                        // submit is between the allocation and the tail++ that publishes it
    mutable volatile uint64_t lastRetired;   // retired() is monotonic: "<= r finished" is permanent, so the
                                        // reader never answers lower than an answer it already gave
    int      tsEnable = 1;              // = debug.phx_gpu_ts
    int      hangMs   = 3000;           // = debug.phx_hang_ms; <= 0 disables the watchdog
    volatile int32_t softResets;        // = debug.phx_soft_resets
    volatile int32_t lostSubmits;       // submissions dropped by soft resets

    Lost     lost[kLostHistory]{};      // the last kLostHistory RANGES (a dual-queue reset records two), oldest first
    uint32_t lostCount = 0;            // how many of them are valid
    bool     lostEvicted = false;      // has any range been forgotten yet
    uint32_t lostEvictedGen = 0;       // the newest generation whose range was forgotten: a ticket at or below
                                       // it is unknown (StaleHandle), never Ok
    volatile uint32_t generation;      // +1 at every soft reset (what a Ticket carries); atomic: result() reads it unlocked
    Fault    fault{};                  // the retained first-fault snapshot (see captureFaultLocked)
    // The lock-free publication of `fault`. `fault` itself is written plainly under gpuLock and is only copied under
    // gpuLock; the separate release-published flag is the only field a lock-free reader touches.
    mutable volatile uint32_t faultPublished;
    // Matched client budget timeouts (not first faults while the watchdog is armed).
    volatile int32_t clientWaitTimeouts;
    WaitTimeout lastWaitTimeout{};     // the last matched one, written/read under gpuLock

    // Per-context GPU hang isolation & self-healing state (Item 127 / Phase 2). Static/bounded storage inside
    // Scheduler (zero heap allocation, zero large stack frames on watchdog/submit/reset paths); serialized by gpuLock.
    phx_ctx_recovery_t         recovery{};
    phx_batch_submission_t     recoveryBatch[kDepth]{};
    phx_batch_classification_t recoveryClass{};
    mutable volatile uint32_t  recoveryFailClosed;

    Status init(phx_os_ctx *ctx, const Aperture *aperture, uint64_t mcBase, phx_os_mutex *gpuLock,
                vm::VmidLender *lender, const Ops &ops);

    // ---- rings -----------------------------------------------------------------------------------------------------
    // The live adoptQueue: queue qi (0 compute, 1 gfx) on a ring the caller already owns. ringDw a power of two in
    // [256, 65536]; every offset 8-byte aligned (the ring: 256), inside its aperture. The fence is set to the
    // current sequence and the timestamp window (fence + 0x100, 1 KiB) is taken when it overlaps nothing. The
    // queue starts empty. Ok / NotReady / BadArgument. Takes gpuLock.
    Status adopt(uint32_t qi, uint64_t ringOff, uint64_t ringDw, uint64_t wbOff, uint64_t dbByte, uint64_t wptr, uint64_t fenceOff);
    uint64_t queueFence(const Queue &c) const;   // the 64-bit fence (two volatile dwords), lock-free

    // ---- submission -----------------------------------------------------------------------------------------------
    // The live gpuSubmit. Submits n indirect buffers (ibVa[i], ibDw[i] dwords) under the context's hardware VMID,
    // on the gfx queue when `gfx`, the compute queue otherwise (each falls back to the other when not adopted).
    // Waits up to ~2 s for ring space. Ok / NotReady (no queue, or the context is not lent) / BadArgument (n and
    // its arrays disagree, or the submission cannot fit the ring) / Busy (no ring space or no VMID in time).
    Status submit(uint32_t ctx, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, Ticket *out, int32_t pid);
    // How a submission ended. Ok: finished. Busy: still running. Faulted: dropped by a soft reset, it never
    // finished. StaleHandle: the ticket is older than the remembered ranges (kLostHistory ago, or its range was
    // evicted): unknown, and reported as such rather than guessed. Takes gpuLock on that cold path only; a caller
    // holding gpuLock must not call it.
    Status result(const Ticket &t) const;
    // The same answer, but NEVER takes gpuLock: the caller may hold a RANK_NONE lock (the presentation fence
    // does), and Gpu (2) under NONE would invert the lock order. Only the hot case -- a ticket whose generation
    // is the live one -- is answered; a ticket from any other generation is StaleHandle without consulting the
    // lost history (a reset bumps `generation` before it publishes the restarted rings, so a ticket that could
    // have been lost can never read Ok here). Ok comes from the lock-free retired() watermark, which is exact
    // for a ticket of the live generation that was actually submitted and is monotonic.
    Status resultLockFree(const Ticket &t) const;
    // Polls result() until it is not Busy or `timeoutNs` passes (0: forever). Never under a mutex: it sleeps.
    Status wait(const Ticket &t, uint64_t timeoutNs);

    // ---- retirement -----------------------------------------------------------------------------------------------
    // Everything up to the returned sequence has finished: the oldest submission still running on any queue,
    // minus one. Lock-free. After a soft reset this is the newest sequence (nothing older is running).
    uint64_t retired() const;
    // The live retireQueueLocked: pops what the fence passed, with the telemetry. gpuLock held.
    void retireLocked(Queue &c);

    // ---- the watchdog ---------------------------------------------------------------------------------------------
    // The live hangCheck's two stages, then one more. Call about every 500 ms with a monotonic nanosecond time.
    // A queue whose fence has not moved for hangMs has the waves of its oldest submission's VMID killed; a full
    // hangMs later, still stuck, every wave; a full hangMs after THAT, still stuck, the queues are soft-reset
    // (stage 3 is what the pinned driver lacks: there, a queue the kills do not free stays wedged).
    void tick(uint64_t nowNs);

    // ---- the first-fault snapshot (read-only diagnostics) ---------------------------------------------------------
    // A client wait for `seq` timed out. The exact history entry is located under gpuLock and its queue, pid,
    // generation and REAL fence are re-checked; without that exact evidence the call records nothing. A completed
    // fence is a healthy short wait, not a fault. While the watchdog is armed the matched timeout is recorded as a
    // WaitTimeout observation only -- the watchdog's stage 1 remains the first confirmed GPU failure. With the
    // watchdog disabled there is no confirmation path, so the matched timeout is the retained first fault.
    // Called only on the failure path, never per submit; no allocation, no logging.
    void noteWaitTimeout(uint64_t seq, int32_t pid);
    // Copies the retained snapshot under gpuLock. False when nothing has been captured (a healthy device).
    bool faultSnapshot(Fault *out);
    // Copies the last matched client budget timeout under gpuLock (diagnostics/tests).
    bool waitTimeoutSnapshot(WaitTimeout *out);
    // Lock-free "has anything been captured": the shell's PM tick uses it to avoid taking gpuLock every tick.
    bool faultValid() const { return __atomic_load_n(&faultPublished, __ATOMIC_ACQUIRE) != 0; }

    // ---- reset -----------------------------------------------------------------------------------------------------
    // Drops the work that will never finish and restarts the rings. Ops::softReset first (no lock held: the IP
    // layer's own reset, under its leaf lock), then under gpuLock: every submission still in flight is reported
    // lost (Ops::lost, the lost[] ranges), each queue restarts empty from wptr 0 with its fence at the newest
    // sequence, and `generation` is bumped -- so a ticket from before the reset reports Faulted, and every
    // waiter on gpuRetired() is released. Ok / NotReady. Never under a mutex: Ops::softReset may block.
    Status softReset();

    // ---- per-context hang isolation & recovery (Phase 2) ----------------------------------------------------------
    bool registerCtx(uint32_t ctx, int32_t pid, phx_ctx_role_t role, uint64_t nowNs);
    void unregisterCtx(uint32_t ctx);
    uint32_t purgePid(int32_t pid);
    bool ctxRecoveryEntry(uint32_t ctx, phx_ctx_entry_t *out) const;
    void ctxRecoveryStats(phx_ctx_recovery_stats_t *out) const;
    // Computes AMDGPU_CTX_QUERY2_FLAGS_* bits for `ctx` under gpuLock (zero heap, minimal stack).
    uint32_t ctxQueryState2Flags(uint32_t ctx) const;
    // Compact per-client + global recovery counters for PHXN_SEL_QUERYINFO (avoids phx_ctx_entry_t on stack).
    void ctxTelemetrySummary(uint32_t ctx, uint32_t *guiltyHangs, uint32_t *innocentDrops,
                             uint32_t *stateRoleFlags, uint32_t *globalBansAndTrips) const;
    bool isCtxBanned(uint32_t ctx) const;
    void notePageFault(uint32_t ctx, uint32_t vmid, uint64_t nowNs);
    bool ctxFailClosed() const { return __atomic_load_n(&recoveryFailClosed, __ATOMIC_ACQUIRE) != 0; }
    void clearCtxFailClosed();

    // ---- helpers (tests, the shell) -------------------------------------------------------------------------------
    // The context `ctx` is lent (the live vmCtx(handle) != NULL).
    bool ctxLent(uint32_t ctx) const { return lender && lender->lent(ctx); }
    uint64_t nowNs() const { return phx_os_time_ns(os); }
    // The ring's kernel address (what the WC drain reads back, as the pinned code reads its ring base).
    volatile uint32_t *ringBase(const Queue &c) const { return reinterpret_cast<volatile uint32_t *>(aper->fb + c.ringOff); }

private:
    void clearQueue(Queue &c);
    void takeTsWindow(Queue &c, uint64_t fenceOff);
    void rememberLost(uint64_t lo, uint64_t hi, uint32_t lostGen);
    void restartQueue(Queue &c, uint32_t lostGen, uint64_t nowNs);
    // Per-context recovery helpers (gpuLock held).
    bool isCtxRegisteredLocked(uint32_t ctx) const;
    void classifyQueueLocked(const Queue &c, uint64_t done, bool creditInnocentDrop);
    // Writes the one retained snapshot if none is valid yet; otherwise only bumps laterEvents. gpuLock held.
    void captureFaultLocked(FaultReason reason, uint32_t qi, uint64_t seq, int32_t pid, uint32_t stage);
    // The queue whose history holds `seq`; 0xFFFFFFFF when no queue does (already retired or reset away). On a
    // match, *slot receives the history slot index.
    uint32_t queueHoldingLocked(uint64_t seq, uint32_t *slot) const;
    // The 64-bit fence as two dwords, low first. gpuLock held (softReset / adopt).
    void writeFence(const Queue &c, uint64_t v);
    // Which of q[] a queue is (0 compute, 1 gfx).
    static uint32_t qiOf(const Queue &c) { return c.gfx ? 1u : 0u; }
};

// ticks -> nanoseconds, the live phx::telemetry::ticksToNs (0 when the pair is unusable)
static inline uint64_t ticksToNs(uint64_t tsStart, uint64_t tsEnd) {
    if (tsStart == 0 || tsEnd <= tsStart) return 0;
    const uint64_t deltaTicks = tsEnd - tsStart;
    if (deltaTicks > (kMaxSingleSubmitNs / kNsPerTick)) return 0;
    return deltaTicks * kNsPerTick;
}
// the fallback duration (submit .. retire) when there is no hardware timestamp: clampFallbackNs
static inline uint64_t clampFallbackNs(uint64_t submitNs, uint64_t retireNs) {
    if (retireNs <= submitNs) return 0;
    const uint64_t deltaNs = retireNs - submitNs;
    return deltaNs > kFallbackSubmitMaxNs ? kFallbackSubmitMaxNs : deltaNs;
}

} // namespace phx::sched
} // namespace phx
