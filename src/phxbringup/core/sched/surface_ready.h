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
//     Ready/Presented frame;
//   * a timeout/cancel fails the version (never reports it ready) and the previous Ready/Presented version is
//     still readable/presentable; only the version's own producer may cancel it;
//   * composited/present are ordered per key. Presented requires the display path's latch evidence (a nonzero
//     VBL/latch token and the head that latched); a VBL arrival or a submitted counter alone is not accepted;
//   * a successful present recycles every older version for the key (and any failed one), so a steady stream of
//     completed frames cannot exhaust the 64 slots even though only the newest Presented frame has to stay;
//   * GPU reset / sleep transition (generation change) fails Producing/Ready/Composited but keeps Presented as
//     the last valid on-screen frame;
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

static constexpr uint32_t kSrSlots = 64;                 // version records (the global capacity)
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
    uint32_t recycled = 0;      // superseded/failed records freed by a successful present
    uint32_t refusedTicket = 0; // arm with a generation mismatch or a ticket the scheduler did not accept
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
    // seq older than one already armed for this key is StaleHandle; a bounded full table is Busy.
    Status arm(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t producerId, uint32_t backingRef,
               uint32_t ticketGeneration, uint64_t nowNs);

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
        uint32_t  presentHead = 0;    // the display head whose latch confirmed Presented
        uint64_t  latchToken = 0;     // the framebuffer's latch/VBL token at that confirmation
        SurfState state = SurfState::None;
        uint64_t  armNs = 0;
        uint64_t  deadlineNs = 0;
        uint64_t  serial = 0;
    };

    Version     *findLocked(uint32_t surfaceID, uint32_t plane, uint64_t seq);
    const Version *findLocked(uint32_t surfaceID, uint32_t plane, uint64_t seq) const;
    uint64_t     maxSeqLocked(uint32_t surfaceID, uint32_t plane) const;
    uint64_t     maxStateSeqLocked(uint32_t surfaceID, uint32_t plane, SurfState atLeast) const;
    uint32_t     pendingLocked(uint32_t surfaceID, uint32_t plane) const;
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
    mutable SrStats st_{};
};

} // namespace sched
} // namespace phx
