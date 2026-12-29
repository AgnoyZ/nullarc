// SPDX-License-Identifier: MIT
// surface_ready.cpp — the state machine of surface_ready.h. Pure C++17 over os_iface.h (time + sleep + one
// RANK_NONE mutex). Fixed capacity, no heap, no STL, no logging.
#include "sched/surface_ready.h"

namespace phx {
namespace sched {

namespace {
inline bool consumable(SurfState s) {
    return s == SurfState::Ready || s == SurfState::Composited || s == SurfState::Presented;
}
inline bool atLeast(SurfState s, SurfState want) {
    // Ready < Composited < Presented; Failed and the pre-ready states are never "at least Ready".
    if (!consumable(s)) return false;
    if (want == SurfState::Ready) return true;
    if (want == SurfState::Composited) return s == SurfState::Composited || s == SurfState::Presented;
    return s == SurfState::Presented;
}
inline uint64_t addSat(uint64_t a, uint64_t b) {
    const uint64_t s = a + b;
    return s < a ? ~0ull : s;
}
} // namespace

Status SurfaceReady::init(phx_os_ctx *os, phx_os_mutex *lock, SurfaceRetire *retire, uint64_t deadlineNs) {
    if (!os || !retire) return Status::BadArgument;
    os_ = os;
    retire_ = retire;
    deadlineNs_ = deadlineNs ? deadlineNs : 100000000ull;   // 100 ms default
    lock_ = lock;
    ownsLock_ = false;
    if (!lock_) {
        lock_ = phx_os_mutex_alloc(os, "phx_surface_ready", PHX_OS_RANK_NONE);
        if (!lock_) return Status::NoMemory;
        ownsLock_ = true;
    }
    generation_ = retire->generation();
    __atomic_store_n(&asleep_, 0u, __ATOMIC_RELEASE);
    return Status::Ok;
}

void SurfaceReady::destroy() {
    if (lock_ && ownsLock_) phx_os_mutex_free(lock_);
    lock_ = nullptr;
    ownsLock_ = false;
    retire_ = nullptr;
    for (uint32_t i = 0; i < kSrSlots; i++) v_[i] = Version{};
    st_ = SrStats{};
    __atomic_store_n(&asleep_, 0u, __ATOMIC_RELEASE);
}

// ---- liveness boundary ---------------------------------------------------------------------------------------
// Read under this module's own lock, then released before the caller samples the registry (the two RANK_NONE
// locks never nest). Any record armed after this returns carries Version::serial > the value, so a sample the
// caller takes afterwards can never judge — and free — it.
uint64_t SurfaceReady::livenessBoundary() const {
    if (!lock_) return 0;
    phx_os_mutex_lock(lock_);
    const uint64_t s = serial_;
    phx_os_mutex_unlock(lock_);
    return s;
}

// ---- lookup helpers ------------------------------------------------------------------------------------------
SurfaceReady::Version *SurfaceReady::findLocked(uint32_t surfaceID, uint32_t plane, uint64_t seq) {
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &v = v_[i];
        if (v.used && v.surfaceID == surfaceID && v.plane == plane && v.seq == seq) return &v;
    }
    return nullptr;
}
const SurfaceReady::Version *SurfaceReady::findLocked(uint32_t surfaceID, uint32_t plane, uint64_t seq) const {
    for (uint32_t i = 0; i < kSrSlots; i++) {
        const Version &v = v_[i];
        if (v.used && v.surfaceID == surfaceID && v.plane == plane && v.seq == seq) return &v;
    }
    return nullptr;
}
uint64_t SurfaceReady::maxSeqLocked(uint32_t surfaceID, uint32_t plane) const {
    uint64_t m = 0;
    for (uint32_t i = 0; i < kSrSlots; i++) {
        const Version &v = v_[i];
        if (v.used && v.surfaceID == surfaceID && v.plane == plane && v.seq > m) m = v.seq;
    }
    return m;
}
uint64_t SurfaceReady::maxStateSeqLocked(uint32_t surfaceID, uint32_t plane, SurfState atLeast_) const {
    uint64_t m = 0;
    for (uint32_t i = 0; i < kSrSlots; i++) {
        const Version &v = v_[i];
        if (v.used && v.surfaceID == surfaceID && v.plane == plane && atLeast(v.state, atLeast_) && v.seq > m) m = v.seq;
    }
    return m;
}
uint32_t SurfaceReady::pendingLocked(uint32_t surfaceID, uint32_t plane) const {
    uint32_t n = 0;
    for (uint32_t i = 0; i < kSrSlots; i++) {
        const Version &v = v_[i];
        if (v.used && v.surfaceID == surfaceID && v.plane == plane && v.state == SurfState::Producing) n++;
    }
    return n;
}
SurfaceReady::Version *SurfaceReady::slotLocked(uint64_t nowNs) {
    (void)nowNs;
    for (uint32_t i = 0; i < kSrSlots; i++)
        if (!v_[i].used) return &v_[i];
    uint32_t best = kSrSlots;
    uint64_t bestSerial = ~0ull;
    for (uint32_t i = 0; i < kSrSlots; i++) {
        const Version &v = v_[i];
        if (v.used && v.state == SurfState::Failed && v.serial < bestSerial) { best = i; bestSerial = v.serial; }
    }
    if (best >= kSrSlots) return nullptr;
    v_[best] = Version{};
    st_.evicted++;
    return &v_[best];
}

// Capacity-pressure reclaim, run by arm() ONLY when no slot can otherwise be had (the table is full and holds no
// Failed record to evict). It frees exactly those records that are PROVABLY dead under this module's own ordering
// and lifetime rules, never a record merely because a newer one exists:
//   * Failed is terminal (cancel/advance/reset never revive it);
//   * a Ready/Composited record whose registry PER-LIFE backing identity (bound at arm as backingLife) is absent
//     from a COMPLETE live sample, AND whose serial is at or below the sample's boundary, can never be composited
//     or presented again. The per-life identity is used instead of the 12-bit SharedRef generation because a raw
//     can be reissued after wrap; a life (registry Entry::serial) is unique across the registry's lifetime and is
//     never resurrected, so its absence is a real proof.
// A newer Ready does NOT supersede an older Ready: composited() orders only on maxStateSeqLocked(Composited), so
// the older one is still compositable until the newer one crosses that barrier, and the newer READY can be
// cancelled/faulted. A newer Composited does not supersede an older one either, for the same reason: cancelling
// the newer record drops the presentLatched barrier back to the older one. Producing is left to advance()/timeout
// (its submit is still in flight and the producer may still cancel it); Presented is the frame on the display.
// The pass is a bounded kSrSlots scan, so it cannot be used to grow the table: a genuinely full table of live
// frames still answers Busy, and the 512-record bound is explicit.
uint32_t SurfaceReady::reclaimProvablyDeadLocked(const BackingLiveness &live) {
    // Absence-based reclaim needs a COMPLETE sample carrying per-life identities and a real boundary. A failed or
    // truncated sample (or lives == nullptr, or a zero boundary) leaves only terminal Failed reclaimable — the
    // conservative answer when the caller cannot prove liveness. Note a complete sample may legitimately be empty:
    // zero live entries then proves every Ready/Composited record's backing is gone.
    const bool absence = live.complete && live.lives && live.serialBoundary;
    uint32_t freed = 0;
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &v = v_[i];
        if (!v.used) continue;
        bool dead;
        if (v.state == SurfState::Failed) {
            dead = true;
        } else if ((v.state == SurfState::Ready || v.state == SurfState::Composited) && absence && v.backingLife &&
                   v.serial <= live.serialBoundary) {
            // Only records already armed at the boundary may be judged by this sample; a record inserted after it
            // (serial > boundary) is never taken, so a stale sample cannot free a newer legal record.
            bool alive = false;
            for (uint32_t k = 0; k < live.count; k++) {
                if (live.lives[k] == v.backingLife) { alive = true; break; }
            }
            dead = !alive;
        } else {
            // Producing/Presented, an unknown backing life, a record armed after the boundary, or no complete
            // liveness evidence: never taken.
            dead = false;
        }
        if (dead) {
            v = Version{};
            st_.recycled++;
            freed++;
        }
    }
    if (freed) recomputeLocked();
    return freed;
}

void SurfaceReady::recomputeLocked() {
    uint32_t used = 0, producing = 0, ready = 0, comp = 0, pres = 0, fail = 0;
    for (uint32_t i = 0; i < kSrSlots; i++) {
        const Version &v = v_[i];
        if (!v.used) continue;
        used++;
        switch (v.state) {
        case SurfState::Producing:  producing++; break;
        case SurfState::Ready:      ready++; break;
        case SurfState::Composited: comp++; break;
        case SurfState::Presented:  pres++; break;
        case SurfState::Failed:     fail++; break;
        case SurfState::None:       break;
        }
    }
    st_.used = used; st_.producing = producing; st_.ready = ready;
    st_.composited = comp; st_.presented = pres; st_.failed = fail;
}

void SurfaceReady::applyResetLocked(uint32_t newGeneration) {
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &v = v_[i];
        if (!v.used) continue;
        // A Presented frame is already on the display: it stays the last valid frame. Everything that has not
        // reached the display depends on GPU memory state that a reset just invalidated.
        if (v.state == SurfState::Producing || v.state == SurfState::Ready || v.state == SurfState::Composited)
            v.state = SurfState::Failed;
    }
    generation_ = newGeneration;
    st_.resets++;
}

// ---- producer ------------------------------------------------------------------------------------------------
Status SurfaceReady::arm(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t producerId, uint32_t backingRef,
                         uint32_t ticketGeneration, uint64_t nowNs, ArmBusyDiag *busyOut,
                         const BackingLiveness &live) {
    if (busyOut) *busyOut = ArmBusyDiag{};
    // Generation 0 is a REAL ticket: Scheduler::init() starts at 0 and a boot with no soft reset keeps it there.
    // The ticket is still checked against retire_->generation() below, so a pre-reset generation-0 ticket is
    // refused after the first reset (generation is bumped to 1) exactly like any other stale generation.
    if (!lock_ || !retire_ || surfaceID == 0 || seq == 0 || producerId == 0 || backingRef == 0)
        return Status::BadArgument;
    phx_os_mutex_lock(lock_);
    // A new version may not be armed while the device is inside an accepted sleep: its ticket was minted for a
    // GPU that is parked, and admitting it here would resurrect a stale READY after the wake. Checked under the
    // same lock deviceSlept() publishes under, so an arm either creates its record before deviceSlept() (and is
    // failed by it) or observes the sleep here and is refused.
    if (__atomic_load_n(&asleep_, __ATOMIC_ACQUIRE)) {
        st_.refusedAsleep++;
        phx_os_mutex_unlock(lock_);
        return Status::NotReady;
    }
    if (Version *dup = findLocked(surfaceID, plane, seq)) {   // idempotent only for the SAME binding
        const bool same = dup->backingRef == backingRef && dup->generation == ticketGeneration &&
                          dup->producerId == producerId;
        phx_os_mutex_unlock(lock_);
        if (!same) st_.refusedTicket++;
        return same ? Status::Ok : Status::BadArgument;
    }
    if (seq <= maxSeqLocked(surfaceID, plane)) {
        st_.refusedStale++;
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    const uint32_t gen = retire_->generation();
    if (gen != generation_) applyResetLocked(gen);
    // A ticket minted before a reset carries the old generation; arming it after the reset must not make the
    // jumped retirement watermark look like completion.
    if (ticketGeneration != generation_) {
        st_.refusedTicket++;
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    // The scheduler's own result for THIS ticket decides. Ok: already finished (Ready at arm). Busy: in flight.
    // Faulted/unknown: never consumable, and never armed.
    const Status ticket = retire_->result(seq, ticketGeneration);
    if (ticket != Status::Ok && ticket != Status::Busy) {
        st_.refusedTicket++;
        phx_os_mutex_unlock(lock_);
        return ticket == Status::Faulted ? Status::Faulted : Status::StaleHandle;
    }
    if (pendingLocked(surfaceID, plane) >= kSrMaxPendingPerSurface) {
        if (busyOut) *busyOut = ArmBusyDiag{1, st_.used, pendingLocked(surfaceID, plane), kSrSlots};
        st_.refusedBusy++;
        phx_os_mutex_unlock(lock_);
        return Status::Busy;
    }
    Version *v = slotLocked(nowNs);
    if (!v) {
        // The table is full and stores no Failed record to evict. Before refusing, free only records that are
        // provably dead (terminal Failed, or a Ready/Composited frame whose per-life backing identity is absent
        // from a COMPLETE sample taken at or after the boundary). A still-legal older Ready/Composited is never
        // taken because a newer record exists, and a record inserted after the boundary is never taken by a
        // stale sample.
        if (reclaimProvablyDeadLocked(live)) v = slotLocked(nowNs);
    }
    if (!v) {
        if (busyOut) *busyOut = ArmBusyDiag{2, st_.used, pendingLocked(surfaceID, plane), kSrSlots};
        st_.refusedBusy++;
        phx_os_mutex_unlock(lock_);
        return Status::Busy;
    }
    // Bind this record to its backing's PER-LIFE registry identity so a later pressure pass can prove the backing
    // is gone even if the 12-bit SharedRef generation wraps. `live.backingLife` is resolved by the registry in the
    // same lock section as the sample; 0 means the backing is not a current live entry (or there was no sample), and
    // such a record is never absence-reclaimed (conservative).
    v->used = true;
    v->surfaceID = surfaceID;
    v->plane = plane;
    v->seq = seq;
    v->producerId = producerId;
    v->generation = ticketGeneration;
    v->backingRef = backingRef;
    v->backingLife = live.backingLife;
    v->armNs = nowNs;
    v->deadlineNs = addSat(nowNs, deadlineNs_);
    v->serial = ++serial_;
    v->state = ticket == Status::Ok ? SurfState::Ready : SurfState::Producing;
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

// ---- producer lifetime ---------------------------------------------------------------------------------------
Status SurfaceReady::producerClosed(uint32_t producerId) {
    if (!lock_ || producerId == 0) return Status::BadArgument;
    phx_os_mutex_lock(lock_);
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &v = v_[i];
        if (!v.used || v.producerId != producerId) continue;
        // Only the producer may make a version consumable (composited) or abandon it (cancel), and this producer
        // id is monotonic and never reused. A Producing/Ready record therefore can never progress again. A
        // Composited record is kept: the display path can still present it (it does not consult producerId).
        if (v.state == SurfState::Producing || v.state == SurfState::Ready) v.state = SurfState::Failed;
    }
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

void SurfaceReady::advance(uint64_t nowNs) {
    if (!lock_ || !retire_) return;
    phx_os_mutex_lock(lock_);
    const uint32_t gen = retire_->generation();
    if (gen != generation_) applyResetLocked(gen);
    // Capacity TTLs (see kSrSupersededCompositedTtlNs / kSrUnconsumedReadyTtlNs): when the display path never
    // presents, an ARM-only stream would otherwise pin every record forever. Only records the module's own
    // ordering has already made un-presentable are taken: a Ready version nobody composites within its TTL, and
    // a Composited version strictly OLDER than a newer Composited/Presented one of the same key. The newest
    // Composited and every Presented frame are NEVER taken, and the nowNs > timestamp guards mean advance(0)
    // (the deterministic test clock) expires nothing.
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &v = v_[i];
        if (!v.used) continue;
        if (v.state == SurfState::Ready) {
            if (nowNs > v.armNs && nowNs - v.armNs >= kSrUnconsumedReadyTtlNs) v.state = SurfState::Failed;
        } else if (v.state == SurfState::Composited) {
            // Superseded only: a newer Composited/Presented version of this key exists (presentLatched would
            // refuse this one). v.seq < max leaves the newest Composited untouched; marking an older one Failed
            // cannot move the max, so computing it inline is stable across the pass.
            if (v.seq < maxStateSeqLocked(v.surfaceID, v.plane, SurfState::Composited) && nowNs > v.compNs &&
                nowNs - v.compNs >= kSrSupersededCompositedTtlNs)
                v.state = SurfState::Failed;
        }
    }
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &v = v_[i];
        if (!v.used || v.state != SurfState::Producing) continue;
        if (v.generation != generation_) { v.state = SurfState::Failed; continue; }
        const Status ticket = retire_->result(v.seq, v.generation);
        if (ticket == Status::Ok) { v.state = SurfState::Ready; continue; }
        if (ticket != Status::Busy) {   // Faulted or unknown: never promote a lost version
            v.state = SurfState::Failed;
            continue;
        }
        if (nowNs >= v.deadlineNs) { v.state = SurfState::Failed; st_.timeouts++; }
    }
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
}

// ---- consumer ------------------------------------------------------------------------------------------------
Status SurfaceReady::stateOf(uint32_t surfaceID, uint32_t plane, uint64_t seq, SurfState *out) const {
    if (!lock_ || !out) return Status::BadArgument;
    phx_os_mutex_lock(lock_);
    const Version *v = findLocked(surfaceID, plane, seq);
    if (!v) {
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    *out = v->state;
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

Status SurfaceReady::stateChecked(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t heldBackingRef,
                                  SurfState *out) const {
    if (!lock_ || !out || !heldBackingRef) return Status::BadArgument;
    phx_os_mutex_lock(lock_);
    const Version *v = findLocked(surfaceID, plane, seq);
    if (!v || v->backingRef != heldBackingRef) {
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    *out = v->state;
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

bool SurfaceReady::newest(uint32_t surfaceID, uint32_t plane, SurfState want, uint64_t *seqOut,
                          SurfState *stateOut) const {
    if (!lock_) return false;
    phx_os_mutex_lock(lock_);
    uint64_t best = 0;
    SurfState bestState = SurfState::None;
    for (uint32_t i = 0; i < kSrSlots; i++) {
        const Version &v = v_[i];
        if (!v.used || v.surfaceID != surfaceID || v.plane != plane) continue;
        if (!atLeast(v.state, want)) continue;
        if (v.seq > best) { best = v.seq; bestState = v.state; }
    }
    phx_os_mutex_unlock(lock_);
    if (!best) return false;
    if (seqOut) *seqOut = best;
    if (stateOut) *stateOut = bestState;
    return true;
}

Status SurfaceReady::composited(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t actorId,
                                uint64_t nowNs) {
    if (!lock_ || actorId == 0) return Status::BadArgument;
    phx_os_mutex_lock(lock_);
    Version *v = findLocked(surfaceID, plane, seq);
    if (!v) {
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    if (v->producerId != actorId) {   // only the connection that produced this version may consume it
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    if (v->state != SurfState::Ready) {
        phx_os_mutex_unlock(lock_);
        return v->state == SurfState::Failed ? Status::Faulted : Status::NotReady;
    }
    // Ordered: a composite for an older version may not follow a newer one already composited/presented.
    if (seq <= maxStateSeqLocked(surfaceID, plane, SurfState::Composited)) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    v->state = SurfState::Composited;
    v->compNs = nowNs;
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

Status SurfaceReady::presentLatched(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t head,
                                    uint64_t latchToken, uint64_t nowNs) {
    (void)nowNs;
    if (!lock_ || seq == 0 || latchToken == 0) return Status::BadArgument;   // a VBL arrival is not latch evidence
    phx_os_mutex_lock(lock_);
    Version *v = findLocked(surfaceID, plane, seq);
    if (!v) {
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    if (v->state != SurfState::Composited) {
        phx_os_mutex_unlock(lock_);
        return v->state == SurfState::Failed ? Status::Faulted : Status::NotReady;
    }
    // The latched version must be the NEWEST composited/presented one for the key: a late latch of an older
    // frame must not overwrite the record of a newer frame that already reached the display. Strictly-less
    // excludes v itself (already Composited) while still catching any newer Composited/Presented record.
    if (seq < maxStateSeqLocked(surfaceID, plane, SurfState::Composited)) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    v->state = SurfState::Presented;
    v->presentHead = head;
    v->latchToken = latchToken;
    // Recycle everything for this key that can never be consumed or presented again: an older frame (the display
    // is past it) and any failed one. A newer in-flight/composited version is kept. This is what lets a steady
    // stream of completed frames reuse the records instead of exhausting them.
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &u = v_[i];
        if (!u.used || &u == v || u.surfaceID != surfaceID || u.plane != plane) continue;
        if (u.state == SurfState::Failed || u.seq < v->seq) {
            u = Version{};
            st_.recycled++;
        }
    }
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

Status SurfaceReady::cancel(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t actorId) {
    if (!lock_ || actorId == 0) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    Version *v = findLocked(surfaceID, plane, seq);
    if (!v) {
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    if (v->producerId != actorId) {   // only the connection that produced this version may cancel it
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    if (v->state == SurfState::Presented) {   // already on the display: nothing to cancel
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    if (v->state != SurfState::Failed) {
        v->state = SurfState::Failed;
        st_.cancels++;
    }
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

bool SurfaceReady::backingOf(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *refOut) const {
    if (!lock_ || !refOut) return false;
    phx_os_mutex_lock(lock_);
    const Version *v = findLocked(surfaceID, plane, seq);
    if (!v) {
        phx_os_mutex_unlock(lock_);
        return false;
    }
    *refOut = v->backingRef;
    phx_os_mutex_unlock(lock_);
    return true;
}

Status SurfaceReady::retire(uint32_t surfaceID, uint32_t plane, uint64_t seq) {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    Version *v = findLocked(surfaceID, plane, seq);
    if (!v) {
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    if (v->state != SurfState::Presented && v->state != SurfState::Failed) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;   // a live version is still owned by the pipeline
    }
    *v = Version{};
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

Status SurfaceReady::reset(uint32_t newGeneration) {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    if (newGeneration != generation_) applyResetLocked(newGeneration);
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

// ---- system power lifecycle ------------------------------------------------------------------------------------
// An ACCEPTED system sleep invalidates the frames that have not reached the display, and only those. The
// scheduler generation is deliberately NOT moved: sleep and soft reset are different events, the driver keeps
// issuing tickets under the same generation, and a refused sleep and a local drain timeout must leave every record untouched (it
// never reaches this call). Counted once per transition, so a duplicate will-sleep is not a second invalidation.
Status SurfaceReady::deviceSlept(uint32_t *failedOut) {
    if (failedOut) *failedOut = 0;
    if (!lock_) return Status::NotReady;
    uint32_t failed = 0;
    phx_os_mutex_lock(lock_);
    if (__atomic_load_n(&asleep_, __ATOMIC_ACQUIRE) == 0) {
        __atomic_store_n(&asleep_, 1u, __ATOMIC_RELEASE);
        st_.sleepTransitions++;
    }
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &v = v_[i];
        if (!v.used) continue;
        if (v.state == SurfState::Producing || v.state == SurfState::Ready || v.state == SurfState::Composited) {
            v.state = SurfState::Failed;
            failed++;
        }
        // Presented is the frame on the display: it stays. Failed is terminal: it stays and is not recounted.
    }
    if (failed) recomputeLocked();
    phx_os_mutex_unlock(lock_);
    if (failedOut) *failedOut = failed;
    return Status::Ok;
}

Status SurfaceReady::deviceWoke() {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    if (__atomic_load_n(&asleep_, __ATOMIC_ACQUIRE) != 0) {
        __atomic_store_n(&asleep_, 0u, __ATOMIC_RELEASE);
        st_.wakeTransitions++;
    }
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

// ---- bounded wait --------------------------------------------------------------------------------------------
Status SurfaceReady::wait(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t timeoutNs) {
    if (!lock_ || !os_) return Status::NotReady;
    const uint64_t cap = timeoutNs > kSrMaxWaitNs ? kSrMaxWaitNs : timeoutNs;
    const uint64_t start = phx_os_time_ns(os_);
    for (;;) {
        const uint64_t ep = retire_ && retire_->supportsEventWait() ? retire_->progressEpoch() : 0;
        const uint64_t now = phx_os_time_ns(os_);
        advance(now);
        SurfState st = SurfState::None;
        const Status r = stateOf(surfaceID, plane, seq, &st);
        if (r == Status::Ok) {
            if (consumable(st)) return Status::Ok;
            if (st == SurfState::Failed) return Status::Faulted;
        } else if (r == Status::StaleHandle) {
            return Status::StaleHandle;
        }
        const uint64_t elapsed = now - start;
        if (elapsed >= cap) return Status::Timeout;   // cap 0 is a poll: not ready means Timeout now
        if (retire_ && retire_->supportsEventWait()) {
            const uint64_t beforeNs = phx_os_time_ns(os_);
            const Status wr = retire_->waitProgress(ep, cap - elapsed);
            if (wr == Status::Busy && phx_os_time_ns(os_) == beforeNs)
                phx_os_sleep_us(os_, elapsed < 1000000ull ? 50 : 1000);
        } else {
            phx_os_sleep_us(os_, elapsed < 1000000ull ? 50 : 1000);
        }
    }
}

SrStats SurfaceReady::stats() const {
    if (!lock_) return SrStats{};
    phx_os_mutex_lock(lock_);
    const SrStats s = st_;
    phx_os_mutex_unlock(lock_);
    return s;
}

} // namespace sched
} // namespace phx
