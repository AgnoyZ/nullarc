// SPDX-License-Identifier: MIT
// surface_share.cpp — the registry of surface_share.h. Pure C++17 over os_iface.h: no OS service besides the
// contract's mutex and phx_os_mem_free, no libc, no STL, fixed capacity.
//
// The authorization split is the important one to keep in mind while reading:
//   * the SHELL decides whether a calling task may name a surface at all (IOSurfaceRoot::lookupSurface under
//     that task). Nothing here can grant that, and nothing here accepts a raw id as proof.
//   * this registry decides whether a *cookie* is intact, current, names the same plane, and is not revoked,
//     and it owns the one backing all holders share. The cookie is bound to the device epoch and to the slot
//     generation, so a reset (invalidate) or a slot reuse makes every old cookie stale rather than aliasing a
//     new occupant.
#include "mm/surface_share.h"
#include "../PhxSecureToken.h"

namespace phx {
namespace mm {

namespace {
inline uint32_t genMask() { return (1u << kShareGenBits) - 1u; }
inline uint32_t slotMask() { return (1u << kShareSlotBits) - 1u; }
} // namespace

// ---- the pure layout contract ---------------------------------------------------------------------------------
LayoutError validateLayout(const SurfaceLayout &l) {
    if (l.plane >= kSharePlaneMax) return LayoutError::BadPlane;
    const uint32_t bpp = bytesPerPixel(static_cast<PixelFormat>(l.format));
    if (!bpp) return LayoutError::BadFormat;
    if (l.width == 0 || l.height == 0 || l.width > 16384 || l.height > 16384) return LayoutError::BadDims;
    const uint64_t minPitch = static_cast<uint64_t>(l.width) * bpp;
    if (l.pitch == 0 || (l.pitch % kSharePitchAlign) != 0 || static_cast<uint64_t>(l.pitch) < minPitch ||
        l.pitch > (1u << 20))
        return LayoutError::BadPitch;
    if ((l.offset % kSharePageAlign) != 0) return LayoutError::BadOffset;
    if (l.length == 0 || (l.length % kSharePageAlign) != 0) return LayoutError::BadLength;
    // offset + length must stay inside one bounded plane window and must not wrap.
    if (l.offset > kShareMaxBytes || l.length > kShareMaxBytes || l.offset + l.length < l.offset ||
        l.offset + l.length > kShareMaxBytes)
        return LayoutError::Overflow;
    const uint64_t rows = static_cast<uint64_t>(l.pitch) * l.height;
    if (l.length < rows) return LayoutError::BadLength;
    return LayoutError::None;
}

bool layoutEqual(const SurfaceLayout &a, const SurfaceLayout &b) {
    return a.offset == b.offset && a.length == b.length && a.pitch == b.pitch && a.width == b.width &&
           a.height == b.height && a.format == b.format && a.plane == b.plane;
}

// ---- lifecycle ------------------------------------------------------------------------------------------------
Status SurfaceShare::init(phx_os_ctx *os, phx_os_mutex *lock, uint64_t deviceId,
                          IdentityReleaseFn releaseIdentity, void *identityUser,
                          phx_random_bytes_fn randomBytes, void *randomUser) {
    (void)deviceId;   // kept for the shell's identity only; the cookie key must not be geometry-derived
    if (!os) return Status::BadArgument;
    if (lock_) { os_ = os; return Status::Ok; }   // already initialised
    // Draw the cookie key BEFORE taking any resource, and fail closed: a null/failing/zero source means the
    // registry cannot mint tokens that are unpredictable, so it does not come up at all.
    uint64_t secret = 0;
    if (!phx::secureU64(randomBytes, randomUser, &secret)) return Status::NotReady;
    os_ = os;
    lock_ = lock;
    ownsLock_ = false;
    identRelease_ = releaseIdentity;
    identUser_ = identityUser;
    if (!lock_) {
        lock_ = phx_os_mutex_alloc(os, "phx_surface_share", PHX_OS_RANK_NONE);
        if (!lock_) return Status::NoMemory;
        ownsLock_ = true;
    }
    secret64_ = secret;
    epoch_ = 1;
    return Status::Ok;
}

// Service stop with holders that did not drain: free every backing and give every identity back. One entry at a
// time, because phx_os_mem_free (unprepare) and the identity release may block and must run with no lock held.
void SurfaceShare::destroy() {
    for (;;) {
        phx_os_mem *mem = nullptr;
        void *identity = nullptr;
        bool found = false;
        if (lock_) {
            phx_os_mutex_lock(lock_);
            for (uint32_t i = 0; i < kShareMaxEntries; i++) {
                Entry &e = e_[i];
                if (!e.used) continue;
                mem = e.mem;
                identity = e.identity;
                e = Entry{};
                gen_[i] = (gen_[i] + 1) & genMask();
                if (!gen_[i]) gen_[i] = 1;
                found = true;
                break;
            }
            if (usedCount_ && found) usedCount_--;
            phx_os_mutex_unlock(lock_);
        }
        if (!found) break;
        if (mem && os_) phx_os_mem_free(os_, mem);
        if (identity && identRelease_) identRelease_(identUser_, identity);
    }
    if (lock_ && ownsLock_) phx_os_mutex_free(lock_);
    lock_ = nullptr;
    ownsLock_ = false;
    usedCount_ = 0;
    for (uint32_t i = 0; i < kShareMaxEntries; i++) e_[i] = Entry{};
    st_ = ShareStats{};
}

// ---- slot / cookie helpers ------------------------------------------------------------------------------------
SurfaceShare::Entry *SurfaceShare::findLiveLocked(uint32_t surfaceID, uint32_t plane) {
    for (uint32_t i = 0; i < kShareMaxEntries; i++) {
        Entry &e = e_[i];
        if (e.used && !e.revoked && e.surfaceID == surfaceID && e.layout.plane == plane) return &e;
    }
    return nullptr;
}
const SurfaceShare::Entry *SurfaceShare::findLiveLocked(uint32_t surfaceID, uint32_t plane) const {
    for (uint32_t i = 0; i < kShareMaxEntries; i++) {
        const Entry &e = e_[i];
        if (e.used && !e.revoked && e.surfaceID == surfaceID && e.layout.plane == plane) return &e;
    }
    return nullptr;
}

SurfaceShare::Entry *SurfaceShare::entryOfLocked(SharedRef ref) {
    if (!ref.valid()) return nullptr;
    const uint32_t slot = ref.slot();
    if (slot >= kShareMaxEntries) return nullptr;
    Entry &e = e_[slot];
    if (!e.used || e.gen != ref.gen()) return nullptr;
    return &e;
}

uint32_t SurfaceShare::takeSlotLocked() {
    for (uint32_t i = 0; i < kShareMaxEntries; i++) {
        if (e_[i].used) continue;
        gen_[i] = (gen_[i] + 1) & genMask();
        if (!gen_[i]) gen_[i] = 1;
        return i;
    }
    return kShareMaxEntries;
}

uint64_t SurfaceShare::cookieForLocked(uint32_t slot, uint32_t gen) const {
    // Wire compatibility: the high half stays the historical (generation << 8 | slot) so every existing
    // cookieForLocked/parseCookieLocked consumer keeps the same slot/gen lookup. The low half is now a keyed
    // tag over a 64-bit CSPRNG secret (SplitMix64), not a 32-bit unkeyed mix of public geometry.
    const uint32_t hi = ((gen & genMask()) << kShareSlotBits) | (slot & slotMask());
    const uint32_t tag = static_cast<uint32_t>(phx::mix64(secret64_ ^ epoch_ ^ static_cast<uint64_t>(hi)));
    return (static_cast<uint64_t>(hi) << 32) | tag;
}

bool SurfaceShare::parseCookieLocked(uint64_t cookie, uint32_t *slot, uint32_t *gen) const {
    const uint32_t hi = static_cast<uint32_t>(cookie >> 32);
    const uint32_t chk = static_cast<uint32_t>(cookie);
    const uint32_t s = hi & slotMask();
    const uint32_t g = (hi >> kShareSlotBits) & genMask();
    if (s >= kShareMaxEntries || g == 0) return false;
    const uint32_t expected = static_cast<uint32_t>(phx::mix64(secret64_ ^ epoch_ ^ static_cast<uint64_t>(hi)));
    // Constant-time: a forged cookie's tag is compared without an early exit on the first different byte.
    if (!phx::ctEqualU64(chk, expected)) return false;
    if (slot) *slot = s;
    if (gen) *gen = g;
    return true;
}

bool SurfaceShare::cookieValid(uint64_t cookie, uint32_t *slot, uint32_t *gen) const {
    if (!lock_) return false;
    phx_os_mutex_lock(lock_);
    const bool ok = parseCookieLocked(cookie, slot, gen);
    phx_os_mutex_unlock(lock_);
    return ok;
}

// ---- export --------------------------------------------------------------------------------------------------
Status SurfaceShare::exportBacking(uint32_t surfaceID, const SurfaceLayout &layout, phx_os_mem *mem, uint32_t perm,
                                   int32_t exporterPid, void *identity, SharedRef *out, uint64_t *cookieOut,
                                   phx_os_mem **canonicalOut, uint32_t *limitOut, uint32_t *limitUsedOut,
                                   uint32_t *liveOut) {
    if (canonicalOut) *canonicalOut = nullptr;
    if (limitOut) *limitOut = 0;
    if (limitUsedOut) *limitUsedOut = 0;
    if (liveOut) *liveOut = 0;
    if (!lock_ || !mem || !identity || !out || !cookieOut || !canonicalOut) return Status::NotReady;
    if (surfaceID == 0) return Status::BadArgument;
    if (perm == 0 || (perm & ~static_cast<uint32_t>(ShareRead | ShareWrite)) != 0) return Status::BadArgument;
    if (validateLayout(layout) != LayoutError::None) {
        phx_os_mutex_lock(lock_);
        st_.refusedLayout++;
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }

    phx_os_mem *doomedMem = nullptr;   // a redundant object the join made unnecessary
    void *doomedIdent = nullptr;       // its matching retained surface reference
    SharedRef ref{};
    uint64_t cookie = 0;
    phx_os_mem *canonical = nullptr;
    phx_os_mutex_lock(lock_);
    Entry *e = findLiveLocked(surfaceID, layout.plane);
    if (e) {
        if (!layoutEqual(e->layout, layout)) {
            st_.refusedLayout++;
            phx_os_mutex_unlock(lock_);
            return Status::BadArgument;
        }
        if (e->identity != identity) {
            // The id now resolves to a different IOSurface object (the old one died and its id was reissued, or
            // this exporter resolved a different object): never attach a new object's authority to the old
            // backing. The caller keeps its own mem/identity and must release them.
            st_.refusedIdentity++;
            phx_os_mutex_unlock(lock_);
            return Status::BadArgument;
        }
        if (e->refs >= kShareMaxRefs) {
            st_.refusedFull++;
            if (limitOut) *limitOut = 2;   // the target backing already holds kShareMaxRefs
            if (limitUsedOut) *limitUsedOut = e->refs;
            phx_os_mutex_unlock(lock_);
            return Status::NoResources;
        }
        if (mem != e->mem) doomedMem = mem;
        doomedIdent = identity;   // the entry already holds its own reference to this same object
        e->refs++;
        const uint32_t slot = static_cast<uint32_t>(e - e_);
        ref = makeSharedRef(slot, e->gen);
        cookie = cookieForLocked(slot, e->gen);
        canonical = e->mem;
        st_.exported++;
        st_.refs++;
    } else {
        const uint32_t slot = takeSlotLocked();
        if (slot >= kShareMaxEntries) {
            st_.refusedFull++;
            if (limitOut) *limitOut = 1;   // no free entry (kShareMaxEntries)
            if (limitUsedOut) *limitUsedOut = usedCount_;   // live + revoked-but-unreleased
            if (liveOut) *liveOut = st_.live;               // usable entries; the rest are revoked and still held
            phx_os_mutex_unlock(lock_);
            return Status::NoResources;
        }
        Entry &n = e_[slot];
        n = Entry{};
        n.used = true;
        n.gen = gen_[slot];
        n.surfaceID = surfaceID;
        n.layout = layout;
        n.mem = mem;
        n.identity = identity;
        n.perm = perm;
        n.exporterPid = exporterPid;
        n.refs = 1;
        n.serial = ++serial_;
        usedCount_++;
        ref = makeSharedRef(slot, n.gen);
        cookie = cookieForLocked(slot, n.gen);
        canonical = mem;
        st_.live++;
        st_.refs++;
        st_.exported++;
    }
    phx_os_mutex_unlock(lock_);

    if (doomedMem) phx_os_mem_free(os_, doomedMem);                       // outside the lock: may block
    if (doomedIdent && identRelease_) identRelease_(identUser_, doomedIdent);
    *out = ref;
    *cookieOut = cookie;
    *canonicalOut = canonical;
    return Status::Ok;
}

// ---- import --------------------------------------------------------------------------------------------------
Status SurfaceShare::importBacking(uint64_t cookie, uint32_t surfaceID, uint32_t plane, uint32_t wantPerm,
                                   int32_t importerPid, void *identity, SharedRef *out, phx_os_mem **memOut,
                                   SurfaceLayout *layoutOut) {
    (void)importerPid;
    if (!lock_ || !identity || !out || !memOut || !layoutOut) return Status::NotReady;
    if (wantPerm == 0 || (wantPerm & ~static_cast<uint32_t>(ShareRead | ShareWrite)) != 0) return Status::BadArgument;

    phx_os_mutex_lock(lock_);
    uint32_t slot = 0, gen = 0;
    if (!parseCookieLocked(cookie, &slot, &gen)) {
        st_.refusedStale++;
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    Entry &e = e_[slot];
    if (!e.used || e.gen != gen || e.revoked) {
        st_.refusedStale++;
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    if (e.surfaceID != surfaceID || e.layout.plane != plane) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    if (e.identity != identity) {
        // The caller's id resolves to a different IOSurface object than the exported one: possession of the
        // cookie does not carry the old object's authority onto the new one.
        st_.refusedIdentity++;
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    if ((wantPerm & ~e.perm) != 0) {
        st_.refusedPerm++;
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    if (e.refs >= kShareMaxRefs) {
        st_.refusedFull++;
        phx_os_mutex_unlock(lock_);
        return Status::NoResources;
    }
    e.refs++;
    e.importers++;
    st_.refs++;
    st_.imported++;
    st_.importers++;
    *out = makeSharedRef(slot, gen);
    *memOut = e.mem;
    *layoutOut = e.layout;
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

// ---- release -------------------------------------------------------------------------------------------------
Status SurfaceShare::release(SharedRef ref, int32_t pid) {
    (void)pid;
    if (!lock_) return Status::NotReady;
    phx_os_mem *doomed = nullptr;
    void *doomedIdent = nullptr;
    phx_os_mutex_lock(lock_);
    Entry *e = entryOfLocked(ref);
    if (!e || e->refs == 0) {
        st_.refusedStale++;
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    e->refs--;
    st_.refs--;
    st_.released++;
    if (e->refs == 0) {
        doomed = e->mem;
        doomedIdent = e->identity;
        const uint32_t slot = static_cast<uint32_t>(e - e_);
        if (!e->revoked) st_.live--;
        else st_.revoked--;
        *e = Entry{};
        gen_[slot] = (gen_[slot] + 1) & genMask();
        if (!gen_[slot]) gen_[slot] = 1;
        if (usedCount_) usedCount_--;
        st_.freed++;
    }
    phx_os_mutex_unlock(lock_);
    if (doomed) phx_os_mem_free(os_, doomed);   // outside the lock: may block (unprepare)
    if (doomedIdent && identRelease_) identRelease_(identUser_, doomedIdent);
    return Status::Ok;
}

// ---- kernel display pin --------------------------------------------------------------------------------------
Status SurfaceShare::pinBacking(uint32_t surfaceID, uint32_t plane, void *identity, SharedRef *out,
                                SurfaceLayout *layoutOut) {
    if (!lock_ || !surfaceID || !identity || !out) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    Entry *e = findLiveLocked(surfaceID, plane);
    if (!e || e->identity != identity) {
        st_.refusedIdentity++;
        phx_os_mutex_unlock(lock_);
        return Status::StaleHandle;
    }
    if (e->refs >= kShareMaxRefs) {
        st_.refusedFull++;
        phx_os_mutex_unlock(lock_);
        return Status::NoResources;
    }
    e->refs++;
    st_.refs++;
    *out = makeSharedRef(static_cast<uint32_t>(e - e_), e->gen);
    if (layoutOut) *layoutOut = e->layout;
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

phx_os_mem *SurfaceShare::backingMem(SharedRef ref) const {
    if (!lock_) return nullptr;
    phx_os_mutex_lock(lock_);
    Entry *e = const_cast<SurfaceShare *>(this)->entryOfLocked(ref);
    phx_os_mem *mem = e ? e->mem : nullptr;
    phx_os_mutex_unlock(lock_);
    return mem;
}

// ---- generation change ---------------------------------------------------------------------------------------
Status SurfaceShare::invalidate(uint64_t newEpoch) {
    if (!lock_) return Status::NotReady;
    // epoch_ is written under lock_: the monotonic check must happen under the same lock, or two concurrent
    // invalidations can both observe the old epoch and regress/lose one generation transition.
    phx_os_mutex_lock(lock_);
    if (newEpoch <= epoch_) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    epoch_ = newEpoch;
    uint32_t revoked = 0;
    for (uint32_t i = 0; i < kShareMaxEntries; i++) {
        Entry &e = e_[i];
        if (!e.used) continue;
        e.revoked = true;
        revoked++;
    }
    st_.live = 0;
    st_.revoked = revoked;
    // Cookies minted under the old epoch no longer parse, so every issuer must re-export after this point.
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

// ---- lookup / stats ------------------------------------------------------------------------------------------
bool SurfaceShare::lookup(uint32_t surfaceID, uint32_t plane, void *identity, SharedRef *out,
                          SurfaceLayout *layoutOut, uint32_t *permOut, ShareState *stateOut) const {
    if (!lock_) return false;
    phx_os_mutex_lock(lock_);
    const Entry *live = findLiveLocked(surfaceID, plane);
    const Entry *anyRevoked = nullptr;
    if (live && identity && live->identity != identity) live = nullptr;
    if (!live) {
        for (uint32_t i = 0; i < kShareMaxEntries; i++) {
            const Entry &e = e_[i];
            if (!e.used || !e.revoked || e.surfaceID != surfaceID || e.layout.plane != plane) continue;
            if (identity && e.identity != identity) continue;
            anyRevoked = &e;
            break;
        }
    }
    bool ok = false;
    if (live) {
        if (out) *out = makeSharedRef(static_cast<uint32_t>(live - e_), live->gen);
        if (layoutOut) *layoutOut = live->layout;
        if (permOut) *permOut = live->perm;
        if (stateOut) *stateOut = ShareState::Live;
        ok = true;
    } else if (anyRevoked) {
        if (stateOut) *stateOut = ShareState::Revoked;
    } else if (stateOut) {
        *stateOut = ShareState::Empty;
    }
    phx_os_mutex_unlock(lock_);
    return ok;
}

uint32_t SurfaceShare::liveSnapshot(uint32_t queryRaw, uint64_t *livesOut, uint32_t max, bool *completeOut,
                                    uint64_t *queryLifeOut) const {
    if (completeOut) *completeOut = false;
    if (queryLifeOut) *queryLifeOut = 0;
    if (!lock_ || !livesOut || !max) return 0;
    uint32_t n = 0;
    bool truncated = false;
    phx_os_mutex_lock(lock_);
    for (uint32_t i = 0; i < kShareMaxEntries; i++) {
        const Entry &e = e_[i];
        if (!e.used || e.revoked) continue;
        const uint32_t raw = makeSharedRef(i, e.gen).raw;
        // Keep scanning after the output array is full: the queried entry may lie beyond max, and queryLifeOut
        // must still be resolved even when the snapshot is truncated (completeness is reported separately).
        if (queryRaw && raw == queryRaw && queryLifeOut) *queryLifeOut = e.serial;
        if (n < max) livesOut[n++] = e.serial;
        else truncated = true;
    }
    phx_os_mutex_unlock(lock_);
    if (completeOut) *completeOut = !truncated;
    return n;
}

ShareStats SurfaceShare::stats() const {
    if (!lock_) return ShareStats{};
    phx_os_mutex_lock(lock_);
    const ShareStats s = st_;
    phx_os_mutex_unlock(lock_);
    return s;
}

} // namespace mm
} // namespace phx
