// SPDX-License-Identifier: MIT
// surface_ready.h — the per-surface version fence of the async presentation path (blueprint §3.4, second half).
//
// The chain this module makes provable:
//
//     submit (producer, seq) -> GPU retires seq (scheduler generation G) -> surface version Ready
//       -> WindowServer composite (Composited) -> ordered present / VBL (Presented) -> record retired
//
// It is the XNU-shaped counterpart of two things NullMoth/NVIDIA already do, but it does NOT copy either:
//   * NullMoth's WindowServer completion mark (kexts/NVRM/accel/nvrm-accel.cpp nvSurfGpuEscape / nvSurfMark /
//     nvAccelSurfVram, NVRM_SS_PLANE_GPU_MARK) says "pending/ready" per surface with no sequence and no
//     generation; the accelerator's pending table evicts its oldest live entry when full and drops a late mark
//     (nvSVPend / gNVSVPendResource). Those are fine for a mark but not for a fence: an evicted pending entry
//     and a late mark on a newer writer are exactly the failure modes this module refuses.
//   * NVIDIA's nvidia-drm-fence.c / nvidia-drm-modeset.c use a reservation per buffer with a submission fence
//     and a flip event; the retirement is ordered by the fence sequence. We keep the ORDER (per-buffer sequence,
//     newest-writer-wins, present only after the composite fence) and drop the Linux dma-resv/ww-mutex machinery:
//     XNU has no dma_resv, and PhxBringup already owns the scheduler fence and the BoTable generation.
//
// Guarantees the tests pin:
//   * a version is Ready only when the SCHEDULER'S OWN RESULT for that exact ticket (seq + the generation the
//     ticket carries) is Ok. A retirement watermark alone is not enough: a ticket lost to a reset can sit below
//     retired() and still never have executed, and an older writer's late completion must never touch a newer
//     writer's version. Faulted/unknown tickets are never Ready;
//   * arm binds the version to the producer's submit ticket AND to the registry backing generation (the
//     SharedRef) the frame was produced into; a ticket from another generation, a ticket minted before a reset,
//     or a backing that changed is refused. Generation 0 is not special: Scheduler::init() starts there and a
//     boot with no soft reset hands out real generation-0 tickets, so arm accepts it while the live generation
//     is still 0 and refuses it (StaleHandle) once a reset has moved the live generation;
//   * a queue-full arm is refused (Busy) rather than evicting a live version; the consumer keeps the last
//     Ready/Presented frame. Before that refusal the arm makes ONE bounded pass over the table and frees ONLY
//     records that are provably dead by the module's own ordering and lifetime, never because a newer record
//     happens to exist: an older Ready is still compositable while the newer one has not crossed the composite
//     barrier (and the newer one may be cancelled/faulted), so state-based supersession is NOT a permanent
//     invalidation. The provable set is: an already-Failed record (terminal), and a Ready/Composited record whose
//     registry PER-LIFE backing identity is absent from a COMPLETE live sample AND whose Version::serial is at or
//     below the sample's boundary (so a record inserted after the sample is never freed by it). Producing and
//     Presented are never taken. A genuinely full table of live frames therefore still answers Busy: the
//     64/512-record bound is explicit, and the real reclaim point is a display present (which recycles) or a
//     backing/connection lifetime end. The 12-bit SharedRef generation is never used as absence evidence (it can
//     wrap); the per-life Entry::serial is, because a life is never resurrected;
//   * a timeout/cancel fails the version (never reports it ready) and the previous Ready/Presented version is
//     still readable/presentable; only the version's own producer may cancel it;
//   * composited/present are ordered per key. Presented requires the display path's latch evidence (a nonzero
//     VBL/latch token and the head that latched); a VBL arrival or a submitted counter alone is not accepted;
//   * a successful present recycles every older version for the key (and any failed one), so a steady stream of
//     completed frames cannot exhaust the slots even though only the newest Presented frame has to stay; when the
//     display path never presents (ARM-only streams, non-scanout surfaces), advance() expires a SUPERSEDED-older
//     Composited version after kSrSupersededCompositedTtlNs and an un-consumed Ready version after
//     kSrUnconsumedReadyTtlNs — never the newest Composited, never a Presented frame, never at nowNs == 0;
//   * a GPU reset (scheduler generation change) fails Producing/Ready/Composited but keeps Presented as the last
//     valid on-screen frame; an ACCEPTED system sleep does the same through deviceSlept(), and it deliberately
//     does NOT move the scheduler generation (a sleep is not a reset, a refused sleep changes nothing);
//   * no busy polling: wait() sleeps between checks (no lock held across the sleep) and is capped.
//
// Locking: lock_ is RANK_NONE (like the shell's prepare lock). Never entered with another phx_os_mutex held;
// wait() drops the lock before sleeping. Pure layer: no OS service, no libc, no STL, fixed capacity.
#pragma once

#include "os_iface.h"
#include "phx_err.h"
#include "phx_atomic.h"

namespace phx {
namespace sched {

static constexpr uint32_t kSrSlots = 512;                // version records (the global capacity)
// Bounded TTLs so superseded records cannot pin capacity forever when the display path never presents them (the
// live p0 stage-A/B failure: ARM-only streams and non-scanout surfaces saturated the table):
//   * a Composited version strictly OLDER than a newer Composited/Presented version of the same key can never be
//     presented again (presentLatched orders on the newest composite), so after this TTL it is Failed;
//   * a Ready version nobody ever composites is Failed after this TTL (an orphaned READY never progresses).
// Both are guarded by nowNs > timestamp, so advance(0) (the tests' deterministic clock) never expires anything.
static constexpr uint64_t kSrSupersededCompositedTtlNs = 500000000ull;  // 500 ms
static constexpr uint64_t kSrUnconsumedReadyTtlNs = 1000000000ull;      // 1000 ms
static constexpr uint32_t kSrMaxPendingPerSurface = 4;   // in-flight producer versions for one (surface, plane)
static constexpr uint64_t kSrMaxWaitNs = 2000000000ull;  // the ABI's wait cap (PHXN_WAIT_CAP_NS)

enum class SurfState : uint8_t {
    None = 0,        // no such version
    Producing = 1,   // armed; the producer's GPU work has not retired
    Ready = 2,       // retired, same generation: the surface version is consumable
    Composited = 3,  // WindowServer consumed it into the composite
    Presented = 4,   // the composite reached the display (VBL/flip complete)
    Failed = 5,      // timed out, cancelled, or lost to a generation change; NEVER consumable
};

inline const char *surfStateName(SurfState s) {
    switch (s) {
    case SurfState::None:       return "none";
    case SurfState::Producing:  return "producing";
    case SurfState::Ready:      return "ready";
    case SurfState::Composited: return "composited";
    case SurfState::Presented:  return "presented";
    case SurfState::Failed:     return "failed";
    }
    return "?";
}

struct SrStats {
    uint32_t used = 0;
    uint32_t producing = 0;
    uint32_t ready = 0;
    uint32_t composited = 0;
    uint32_t presented = 0;
    uint32_t failed = 0;
    uint32_t timeouts = 0;
    uint32_t cancels = 0;
    uint32_t refusedBusy = 0;
    uint32_t refusedStale = 0;
    uint32_t resets = 0;
    uint32_t evicted = 0;
    uint32_t recycled = 0;      // dead records freed by a successful present or by arm's provable-dead pass
    uint32_t refusedTicket = 0; // arm with a generation mismatch or a ticket the scheduler did not accept
    // Power lifecycle, counted separately from `resets` on purpose: an ACCEPTED system sleep is not a scheduler
    // generation change. `sleepTransitions` moves once per accepted sleep (never for a refused/aborted one and
    // never twice for a duplicate will-sleep notification); `wakeTransitions` moves once per matching wake.
    uint32_t sleepTransitions = 0;
    uint32_t wakeTransitions = 0;
    uint32_t refusedAsleep = 0; // arm refused because the device is inside an accepted sleep
};

// The scheduler view SurfaceReady needs. The shell adapts phx::sched::Scheduler; tests use a fake. Both calls
// are LOCK-FREE readers: SurfaceReady invokes them with its own (RANK_NONE) lock held, and the scheduler's
// generation changes only inside a soft reset, so `result` must never take gpuLock (see Scheduler::resultLockFree).
class SurfaceRetire {
public:
    virtual ~SurfaceRetire() {}
    virtual uint32_t generation() const = 0;
    // Ok: this exact ticket finished successfully under `generation`. Busy: still in flight. Faulted: known lost.
    // StaleHandle: unknown/older generation. NEVER Ok from a watermark alone.
    virtual Status result(uint64_t seq, uint32_t generation) const = 0;
    virtual bool supportsEventWait() const { return false; }
    virtual uint64_t progressEpoch() const { return 0; }
    // May take gpuLock and sleep. SurfaceReady calls this only with lock_ NOT held.
    virtual Status waitProgress(uint64_t sinceEpoch, uint64_t timeoutNs) {
        (void)sinceEpoch; (void)timeoutNs; return Status::NotReady;
    }
};

// Counts-only diagnostic for an ARM the core refused Busy. Filled ONLY when the caller asks (the selector-23 ARM
// path does, into the reply's reserved words); it carries no handle, address or content, and nothing in the
// decision depends on it. `reason` says which capacity refused: the per-(surface, plane) in-flight quota or the
// global record table. `used`/`pending` are the live occupancy counts at that instant.
struct ArmBusyDiag {
    uint32_t reason = 0;   // 0 none, 1 per-surface pending quota, 2 global record capacity
    uint32_t used = 0;     // live version records when the arm was refused
    uint32_t pending = 0;  // in-flight (Producing) versions for this (surface, plane)
    uint32_t slots = 0;    // kSrSlots (the table the caller is being refused against)
};

// One complete registry-liveness sample, taken by the SHELL. It is the ONLY evidence the capacity pass may use to
// free a Ready/Composited record whose backing died, and it is deliberately built so a stale sample cannot free a
// record inserted after it:
//   * `serialBoundary` MUST be read from livenessBoundary() BEFORE the registry snapshot is taken. Only records
//     whose Version::serial is <= the boundary (i.e. already armed when it was read) are judged by this sample.
//     A record armed after the boundary is never freed by it, so connection B creating a backing and arming it
//     after connection A's snapshot can never have its record taken by A's later pressure arm.
//   * `lives` is the registry's PER-LIFE identity (SurfaceShare Entry::serial), unique across the registry's whole
//     lifetime and never resurrected. A record is dead only when its bound life is absent from the live lives. The
//     12-bit SharedRef generation alone is NOT sufficient: a bare raw can be reissued after wrap, so an absent raw
//     proves nothing on its own.
//   * `backingLife` is the REQUESTER's own life, resolved by the registry in the same lock section as the sample
//     (0 when the requester's backing is not a live entry, e.g. revoked). arm() stores it on the new record.
//   * `complete` is true only when the registry confirmed the sample lists EVERY live entry. A failed or truncated
//     sample (`complete == false`, or a null `lives`) disables the absence-based part; only terminal Failed
//     records are then reclaimed. A complete sample of zero live entries IS valid evidence and frees every
//     Ready/Composited record within the boundary.
struct BackingLiveness {
    const uint64_t *lives = nullptr;   // per-life identity of each live registry entry; null disables absence reclaim
    uint32_t count = 0;
    uint64_t serialBoundary = 0;       // livenessBoundary() read BEFORE the snapshot (0 => nothing judged)
    uint64_t backingLife = 0;          // this record's own backing life; 0 => unknown, never absence-reclaimed
    bool complete = false;             // the registry confirmed the list is complete
};

class SurfaceReady {
public:
    Status init(phx_os_ctx *os, phx_os_mutex *lock, SurfaceRetire *retire, uint64_t deadlineNs);
    void   destroy();   // frees the owned lock and every record; the caller has already drained the pipeline

    // Arm a produced version. `seq`/`ticketGeneration` are the producer's REAL scheduler ticket (the shell has
    // already proved the ticket belongs to the calling connection); `backingRef` is the SurfaceShare entry
    // generation (SharedRef.raw) the frame was written into. The ticket generation must equal the live scheduler
    // generation, so generation 0 arms while the scheduler is in its startup generation and a pre-reset ticket is
    // refused after the first soft reset. A ticket the scheduler reports Faulted/unknown, or backingRef == 0, is
    // refused; a version the scheduler already reports Ok starts Ready. An exact duplicate arm is idempotent; a
    // seq older than one already armed for this key is StaleHandle; a bounded full table is Busy. `busyOut`, when
    // non-null, is written only on that Busy with the counts that explain which capacity refused.
    // `live` is the shell's ONE complete registry-liveness sample (read livenessBoundary() first, then the
    // snapshot). It is used ONLY by the capacity-pressure pass: to bind this record to its backing's per-life
    // identity, and to free an already-armed record whose bound life is demonstrably gone. Omitting it (the
    // default) is the conservative answer — only terminal Failed records are reclaimable.
    Status arm(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t producerId, uint32_t backingRef,
               uint32_t ticketGeneration, uint64_t nowNs, ArmBusyDiag *busyOut = nullptr,
               const BackingLiveness &live = {});

    // The current insertion high-water mark (Version::serial of the newest armed record). Read this BEFORE sampling
    // SurfaceShare: a record armed after this call carries a serial above the returned value, so a stale sample
    // taken afterwards can never free it. Takes only SurfaceReady's own lock; it does not read the registry.
    uint64_t livenessBoundary() const;

    // A producing connection has closed permanently. Its connection id is monotonic and never reused, so no
    // COMPOSITE/CANCEL can arrive for the versions it produced after this point: its Producing and Ready records
    // are failed (the producer can never make them consumable). A Composited record is KEPT because the display
    // path can still present it, and Presented is kept as the on-screen frame. Idempotent; unknown ids are Ok.
    Status producerClosed(uint32_t producerId);

    // Promote/expire every record. Called from the shell's periodic tick (and by wait()).
    void advance(uint64_t nowNs);

    Status stateOf(uint32_t surfaceID, uint32_t plane, uint64_t seq, SurfState *out) const;
    // READY as a holder asks it: the version must be bound to the SAME registry backing generation the caller
    // currently holds (its own SharedRef). A client that can name the surface but holds a different/stale backing
    // gets StaleHandle instead of someone else's version state.
    Status stateChecked(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t heldBackingRef,
                        SurfState *out) const;
    // The newest version at/above `atLeast` for the key (Ready, Composited or Presented). False when none.
    bool newest(uint32_t surfaceID, uint32_t plane, SurfState atLeast, uint64_t *seqOut, SurfState *stateOut) const;

    // Consumer transitions, in order. Composited is the producer's version-specific consumption handoff (selector
    // 23 COMPOSITE): it needs Ready, the version's own producer as `actorId` (a different connection cannot
    // consume someone else's frame), and may not follow a newer composite. Presented is the DISPLAY path's
    // transition (kernel platform function, never a user client): it needs the head that latched and a nonzero
    // latch token, the version must be the newest Composited one (so a stale frame cannot be marked presented
    // after a newer composite), and it recycles every older version for the key.
    Status composited(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t actorId, uint64_t nowNs);
    Status presentLatched(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t head, uint64_t latchToken,
                          uint64_t nowNs);

    // Cancel an unconsumed version (Producing/Ready/Composited -> Failed). Only the version's own producer
    // (`actorId` == the arming pid) may cancel it; Presented is not cancellable.
    Status cancel(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t actorId);

    // The registry backing generation the version was armed against (0 when unknown). The shell compares it
    // with the caller's shared Bo before a consumer transition.
    bool backingOf(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *refOut) const;
    // Free a record whose frame is fully consumed (Presented) or dead (Failed). Refuses a live version.
    Status retire(uint32_t surfaceID, uint32_t plane, uint64_t seq);

    // Bounded, sleeping wait for Ready-or-later. timeoutNs 0 is a poll (immediate Timeout when not ready).
    // Returns Timeout when the budget expired, Faulted when the version is Failed, StaleHandle when unknown.
    Status wait(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t timeoutNs);

    // Explicit device-generation change (the shell calls it when the scheduler's generation moved and it wants
    // the transition to happen without waiting for a tick). advance() also detects it.
    Status reset(uint32_t newGeneration);

    // ---- system power lifecycle (NOT a generation change) ------------------------------------------------------
    // Called by the shell ONLY after a system sleep has actually been ACCEPTED: the PM gate drained every
    // in-flight API caller and the device is being suspended (the shell has already closed admission). It fails
    // Producing/Ready/Composited -- their GPU work may not survive the suspend, so they must never be read as
    // Ready after the wake -- and KEEPS Presented, the last frame that reached the display. A record that is
    // already Failed stays Failed. It deliberately does NOT touch the scheduler generation: a sleep is not a GPU
    // soft reset, and a refused sleep and a local drain timeout must leave every live version and every ticket exactly as it was.
    // Idempotent: a duplicate will-sleep notification is not a second transition and fails nothing new.
    // `failedOut`, when non-null, receives how many live records this transition actually failed (0 for a repeat).
    Status deviceSlept(uint32_t *failedOut = nullptr);
    // The matching wake, after restore/resume. Clears the asleep admission flag so arm() admits again; records are
    // already Failed from deviceSlept() and are not touched again (in particular Presented stays Presented).
    // Idempotent: a duplicate/spurious wake with no accepted sleep is a no-op.
    Status deviceWoke();
    // True between an accepted deviceSlept() and its deviceWoke(). Lock-free reader, like the other state queries.
    bool   asleep() const { return __atomic_load_n(&asleep_, __ATOMIC_ACQUIRE) != 0; }

    SrStats stats() const;

private:
    struct Version {
        bool      used = false;
        uint32_t  surfaceID = 0;
        uint32_t  plane = 0;
        uint64_t  seq = 0;
        uint32_t  producerId = 0;
        uint32_t  generation = 0;     // the scheduler generation the submit ticket carries
        uint32_t  backingRef = 0;     // SurfaceShare SharedRef.raw of the plane the frame was written into
        uint64_t  backingLife = 0;    // the registry per-life identity (Entry::serial) bound at arm; 0 = unknown
        uint32_t  presentHead = 0;    // the display head whose latch confirmed Presented
        uint64_t  latchToken = 0;     // the framebuffer's latch/VBL token at that confirmation
        SurfState state = SurfState::None;
        uint64_t  armNs = 0;
        uint64_t  compNs = 0;      // when this version crossed Ready -> Composited (0 = not composited yet)
        uint64_t  deadlineNs = 0;
        uint64_t  serial = 0;
    };

    Version     *findLocked(uint32_t surfaceID, uint32_t plane, uint64_t seq);
    const Version *findLocked(uint32_t surfaceID, uint32_t plane, uint64_t seq) const;
    uint64_t     maxSeqLocked(uint32_t surfaceID, uint32_t plane) const;
    uint64_t     maxStateSeqLocked(uint32_t surfaceID, uint32_t plane, SurfState atLeast) const;
    uint32_t     pendingLocked(uint32_t surfaceID, uint32_t plane) const;
    uint32_t     reclaimProvablyDeadLocked(const BackingLiveness &live);
    Version     *slotLocked(uint64_t nowNs);
    void         applyResetLocked(uint32_t newGeneration);
    void         recomputeLocked();

    Version      v_[kSrSlots];
    phx_os_ctx  *os_ = nullptr;
    phx_os_mutex *lock_ = nullptr;
    bool         ownsLock_ = false;
    SurfaceRetire *retire_ = nullptr;
    uint64_t     deadlineNs_ = 0;
    uint32_t     generation_ = 0;
    uint64_t     serial_ = 0;
    volatile uint32_t asleep_ = 0;        // 1 between an accepted deviceSlept() and its deviceWoke(); NOT a reset
    mutable SrStats st_{};
};

} // namespace sched
} // namespace phx
