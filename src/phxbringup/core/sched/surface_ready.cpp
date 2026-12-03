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
    return Status::Ok;
}

void SurfaceReady::destroy() {
    if (lock_ && ownsLock_) phx_os_mutex_free(lock_);
    lock_ = nullptr;
    ownsLock_ = false;
    retire_ = nullptr;
    for (uint32_t i = 0; i < kSrSlots; i++) v_[i] = Version{};
    st_ = SrStats{};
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
Status SurfaceReady::arm(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t producerId, uint64_t nowNs) {
    if (!lock_ || !retire_ || surfaceID == 0 || seq == 0) return Status::BadArgument;
    phx_os_mutex_lock(lock_);
    if (findLocked(surfaceID, plane, seq)) {   // idempotent re-arm of the same ticket
        phx_os_mutex_unlock(lock_);
        return Status::Ok;
    }
    if (seq <= maxSeqLocked(surfaceID, plane)) {
        st_.refusedStale++;
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    if (pendingLocked(surfaceID, plane) >= kSrMaxPendingPerSurface) {
        st_.refusedBusy++;
        phx_os_mutex_unlock(lock_);
        return Status::Busy;
    }
    Version *v = slotLocked(nowNs);
    if (!v) {
        st_.refusedBusy++;
        phx_os_mutex_unlock(lock_);
        return Status::Busy;
    }
    const uint32_t gen = retire_->generation();
    if (gen != generation_) applyResetLocked(gen);
    v->used = true;
    v->surfaceID = surfaceID;
    v->plane = plane;
    v->seq = seq;
    v->producerId = producerId;
    v->generation = generation_;
    v->armNs = nowNs;
    v->deadlineNs = addSat(nowNs, deadlineNs_);
    v->serial = ++serial_;
    // The producer may arm after its submission already retired: it is consumable immediately, but only under
    // the generation it was armed in (a reset in between makes it Failed above).
    v->state = (retire_->retired() >= seq) ? SurfState::Ready : SurfState::Producing;
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

void SurfaceReady::advance(uint64_t nowNs) {
    if (!lock_ || !retire_) return;
    phx_os_mutex_lock(lock_);
    const uint32_t gen = retire_->generation();
    if (gen != generation_) applyResetLocked(gen);
    const uint64_t retired = retire_->retired();
    for (uint32_t i = 0; i < kSrSlots; i++) {
        Version &v = v_[i];
        if (!v.used || v.state != SurfState::Producing) continue;
        if (v.generation != generation_) { v.state = SurfState::Failed; continue; }
        if (retired >= v.seq) { v.state = SurfState::Ready; continue; }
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

Status SurfaceReady::composited(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t nowNs) {
    (void)nowNs;
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    Version *v = findLocked(surfaceID, plane, seq);
    if (!v) {
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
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
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

Status SurfaceReady::present(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t nowNs) {
    (void)nowNs;
    if (!lock_) return Status::NotReady;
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
    if (seq <= maxStateSeqLocked(surfaceID, plane, SurfState::Presented)) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    v->state = SurfState::Presented;
    recomputeLocked();
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

Status SurfaceReady::cancel(uint32_t surfaceID, uint32_t plane, uint64_t seq) {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    Version *v = findLocked(surfaceID, plane, seq);
    if (!v) {
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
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

// ---- bounded wait --------------------------------------------------------------------------------------------
Status SurfaceReady::wait(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t timeoutNs) {
    if (!lock_ || !os_) return Status::NotReady;
    const uint64_t cap = timeoutNs > kSrMaxWaitNs ? kSrMaxWaitNs : timeoutNs;
    const uint64_t start = phx_os_time_ns(os_);
    for (;;) {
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
        phx_os_sleep_us(os_, elapsed < 1000000ull ? 50 : 1000);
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
