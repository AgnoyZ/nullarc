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
//   * a version is Ready only when the GPU has retired ITS seq AND the scheduler generation still matches the
//     one captured at arm; a late retirement of an older writer never touches a newer writer's version;
//   * a queue-full arm is refused (Busy) rather than evicting a live version; the consumer keeps the last
//     Ready/Presented frame;
//   * a timeout/cancel fails the version (never reports it ready) and the previous Ready/Presented version is
//     still readable/presentable;
//   * composited/present are ordered per key: present(seq) needs seq > every earlier Presented seq;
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
};

// The scheduler view SurfaceReady needs. The shell adapts phx::sched::Scheduler; tests use a fake. Both
// accessors are lock-free readers (the live gpuRetired() idiom and the volatile generation).
class SurfaceRetire {
public:
    virtual ~SurfaceRetire() {}
    virtual uint64_t retired() const = 0;
    virtual uint32_t generation() const = 0;
};

class SurfaceReady {
public:
    Status init(phx_os_ctx *os, phx_os_mutex *lock, SurfaceRetire *retire, uint64_t deadlineNs);
    void   destroy();   // frees the owned lock and every record; the caller has already drained the pipeline

    // Arm a produced version. seq is the producer's submission sequence (> 0). The arm captures the scheduler
    // generation. An exact duplicate arm is idempotent; a seq older than one already armed for this key is
    // StaleHandle; a bounded full table is Busy.
    Status arm(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t producerId, uint64_t nowNs);

    // Promote/expire every record. Called from the shell's periodic tick (and by wait()).
    void advance(uint64_t nowNs);

    Status stateOf(uint32_t surfaceID, uint32_t plane, uint64_t seq, SurfState *out) const;
    // The newest version at/above `atLeast` for the key (Ready, Composited or Presented). False when none.
    bool newest(uint32_t surfaceID, uint32_t plane, SurfState atLeast, uint64_t *seqOut, SurfState *stateOut) const;

    // Consumer transitions, in order. Composited needs Ready; Present needs Composited and a newer seq than
    // every earlier Presented version for the same key.
    Status composited(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t nowNs);
    Status present(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t nowNs);

    // Cancel an unconsumed version (Producing/Ready/Composited -> Failed). Presented is not cancellable.
    Status cancel(uint32_t surfaceID, uint32_t plane, uint64_t seq);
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
        uint32_t  generation = 0;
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
