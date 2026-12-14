// SPDX-License-Identifier: MIT
// surface_share.h — the device-wide registry that lets two authorized clients reference ONE IOSurface plane's
// physical backing, each through its own GPUVM context (blueprint §3.4, first half).
//
// What this is, and what it is NOT:
//   * It is the XNU counterpart of what NullMoth gets from the NVIDIA resource server: an object with a
//     generation, an authorization decision made before the object is reachable, and a reference count that the
//     provider honors until the last holder lets go (NullMoth kexts/NVRM/nvrm_surfshare.cpp, NV04_SHARE with
//     RS_SHARE_TYPE_CLIENT + RS_ACCESS_DUP_OBJECT; NVIDIA rs_server.c _serverShareResourceAccessClient,
//     rs_client.c clientShareResource / rsAccessCheckRights). The copy-on-share / ref-on-import / unref-on-free
//     shape follows kernel-open/nvidia-drm/nvidia-drm-gem-dma-buf.c (getSystemMemoryHandleFromDmaBuf on import,
//     freeMemory on free) and rs_resource.c's resource lifetime.
//   * It is NOT an RM, a KAPI, a page-table or a dma-buf. There is no NVIDIA handle, no RS_ACCESS_MASK, no Linux
//     DRM object. The authorization is the XNU task's own IOSurface reference, resolved by the shell through
//     IOSurfaceRoot::lookupSurface(surfaceID, callingTask) BEFORE this registry is called. A bare IOSurface id, a
//     pid, or a user pointer never reaches here as authority, and no physical address is ever returned to a
//     client (only a Bo handle and a size).
//
// Backing ownership: exactly one phx_os_mem object per live entry. The entry owns it; every holder (the exporter
// and each importer/pin) owns exactly one SharedRef. release() of the last SharedRef frees the backing outside
// the registry lock. The exporter's ordinary BoTable free therefore does NOT free a shared surface while another
// client (or DCN scanout) still holds a reference — the early-exit case the task calls out.
//
// Locking: lock_ is RANK_NONE, like the shell's prepare lock: this module is never entered with another
// phx_os_mutex held, and it never calls a blocking primitive under its own lock (phx_os_mem_free runs after the
// unlock). The pure-layer rules (G1 R2/R3/R7) hold: no OS service, no libc, no STL, fixed capacity, no heap
// after init.
#pragma once

#include "os_iface.h"
#include "phx_err.h"
#include "phx_atomic.h"

namespace phx {
namespace mm {

static constexpr uint32_t kShareMaxEntries = 64;    // distinct (surface, plane) backings the device tracks
static constexpr uint32_t kShareMaxRefs    = 32;    // exporter + importers/pins per backing (bounded)
static constexpr uint32_t kShareGenBits    = 12;
static constexpr uint32_t kShareSlotBits   = 8;

static constexpr uint64_t kShareMaxBytes   = 4ull << 30;   // one plane never exceeds the 4 GiB UMA window
static constexpr uint32_t kSharePlaneMax   = 16;           // NVRM_SS plane limit (nvrm-accel: plane > 15 refused)
static constexpr uint32_t kSharePitchAlign = 64;           // DCN row pitch / IOSurface alignment
static constexpr uint32_t kSharePageAlign  = 4096;

// Rights, the analogue of RS_ACCESS_DUP_OBJECT: the exporter grants a subset; an importer may request only a
// subset of what was granted. There is no "admin" or "kernel" escalation: the shell's IOSurface lookup is the
// authority and the grant is explicit.
enum SharePerm : uint32_t {
    ShareRead  = 1u << 0,
    ShareWrite = 1u << 1,
};

// Pixel formats the layout validator understands. Numeric codes cross the ABI (PhxNativeABI.h mirrors them);
// the shell maps IOSurface's fourcc to one of these before calling. Deliberately small: an unknown format is
// refused, never guessed.
enum class PixelFormat : uint32_t {
    Bgra8   = 1,
    Rgba8   = 2,
    Bgr10a2 = 3,
    P010    = 4,
    R8      = 5,
    Rg8     = 6,
};
// Bytes per pixel of the packed formats (P010 is 10-bit in 16-bit words, 2 bytes per component).
static inline uint32_t bytesPerPixel(PixelFormat f) {
    switch (f) {
    case PixelFormat::Bgra8:   return 4;
    case PixelFormat::Rgba8:   return 4;
    case PixelFormat::Bgr10a2: return 4;
    case PixelFormat::P010:    return 2;
    case PixelFormat::R8:      return 1;
    case PixelFormat::Rg8:     return 2;
    }
    return 0;
}

// The plane's geometry, exactly as both clients must present it. `offset`/`length` are within the IOSurface's
// backing; the wire form is PhxNativeABI.h's phxn_surf_share.
struct SurfaceLayout {
    uint64_t offset = 0;
    uint64_t length = 0;
    uint32_t pitch  = 0;
    uint32_t width  = 0;
    uint32_t height = 0;
    uint32_t format = 0;    // PixelFormat
    uint32_t plane  = 0;
};
PHX_STATIC_ASSERT_SIZE(SurfaceLayout, 40);

// Why a layout was refused. Distinct values so a test (and a log line) can name the exact boundary that failed.
enum class LayoutError : uint32_t {
    None = 0,
    BadPlane,
    BadFormat,
    BadDims,
    BadPitch,
    BadOffset,
    BadLength,
    Overflow,
};
inline const char *layoutErrorName(LayoutError e) {
    switch (e) {
    case LayoutError::None:      return "ok";
    case LayoutError::BadPlane:  return "plane";
    case LayoutError::BadFormat: return "format";
    case LayoutError::BadDims:   return "dims";
    case LayoutError::BadPitch:  return "pitch";
    case LayoutError::BadOffset: return "offset";
    case LayoutError::BadLength: return "length";
    case LayoutError::Overflow:  return "overflow";
    }
    return "?";
}

// The pure contract checks. Validates one layout in isolation; equality is checked against the live entry so a
// second client cannot alias a different geometry onto the first client's backing.
LayoutError validateLayout(const SurfaceLayout &l);
bool        layoutEqual(const SurfaceLayout &a, const SurfaceLayout &b);

// A held reference to one backing. raw == 0 is invalid. slot()/gen() mirror BoHandle's split: a slot that was
// released and reused resolves to nothing instead of to the new occupant.
struct SharedRef {
    uint32_t raw = 0;
    bool     valid() const { return raw != 0; }
    uint32_t slot()  const { return raw & ((1u << kShareSlotBits) - 1u); }
    uint32_t gen()   const { return (raw >> kShareSlotBits) & ((1u << kShareGenBits) - 1u); }
};
static inline SharedRef makeSharedRef(uint32_t slot, uint32_t gen) {
    return SharedRef{(gen << kShareSlotBits) | slot};
}

enum class ShareState : uint8_t { Empty = 0, Live = 1, Revoked = 2 };

struct ShareStats {
    uint32_t live = 0;        // usable entries
    uint32_t revoked = 0;     // invalidated but still held (their holder has not released yet)
    uint32_t refs = 0;        // total references across live+revoked
    uint32_t importers = 0;   // references that came through importBacking
    uint32_t exported = 0;    // cumulative successful exports (new + joined)
    uint32_t imported = 0;    // cumulative successful imports
    uint32_t released = 0;    // cumulative references released
    uint32_t freed = 0;       // cumulative backings freed (last reference dropped)
    uint32_t refusedLayout = 0;
    uint32_t refusedStale = 0;
    uint32_t refusedPerm = 0;
    uint32_t refusedFull = 0;
    uint32_t refusedIdentity = 0;   // the looked-up IOSurface object is not the one this entry was exported from
};

// The registry never dereferences an OS object. The shell hands it the IOSurface object it resolved through
// IOSurfaceRoot::lookupSurface (the lookup's retained reference is TRANSFERRED to the registry on a new export),
// and the registry keeps that reference for the entry's whole life. A later IPC naming the same surface id has
// to present the same object: when the old IOSurface is freed and its id is reissued, the new object's pointer
// differs, and the old one cannot be at that address while the registry holds it. `releaseIdentity` is how the
// entry gives the reference back (called with no registry lock held; the shell releases the OSObject there).
typedef void (*IdentityReleaseFn)(void *user, void *identity);

// One retained identity per export attempt is passed in. On success the registry owns it (joining releases the
// redundant reference); on any error the caller keeps it, exactly like `mem`.

// The registry. One per device, owned by the shell; shared by every client's BoTable.
class SurfaceShare {
public:
    // `deviceId` is retained for the shell's identity/telemetry; it is NOT the cookie secret. The secret is a
    // 64-bit draw from `randomBytes` (the shell passes read_random; tests inject a deterministic seam), so it is
    // unpredictable across boots and processes rather than derivable from framebuffer geometry. A null or failing
    // source fails closed (Status::NotReady): no entropy, no registry.
    // `os` and `lock` are not owned. Idempotent for a repeated init on the same object. `releaseIdentity` is
    // called (outside every lock) for each identity the registry still holds when an entry dies.
    Status init(phx_os_ctx *os, phx_os_mutex *lock, uint64_t deviceId,
                IdentityReleaseFn releaseIdentity = nullptr, void *identityUser = nullptr,
                phx_random_bytes_fn randomBytes = nullptr, void *randomUser = nullptr);
    void   destroy();                      // frees every backing and identity a holder left behind (service stop)

    // Export a plane the SHELL has already authorized for `exporterPid` (IOSurfaceRoot lookup under that task).
    // On success the registry OWNS `mem` and `identity` (it releases a redundant pair when it joins an existing
    // entry) and returns one reference in *out, an opaque epoch-bound cookie, and in *canonicalOut the ONE
    // backing object the entry holds. The caller must hand *canonicalOut (not its own `mem`) to createShared.
    // On any error the caller keeps both. A repeated export of the same (surface, plane) with an identical layout
    // and the same resolved IOSurface object joins; a different layout or object is refused.
    // On NoResources, `limitOut` (when non-null) names the bound that refused: 1 = no free entry (kShareMaxEntries),
    // 2 = the target backing already holds kShareMaxRefs. `limitUsedOut` (when non-null) is that bound's occupancy
    // at the refusal: used entries for 1, the target backing's references for 2. Counts only; nothing about the
    // object is exposed. Both are 0 when the refusal is not a capacity bound.
    // `liveOut` (when non-null) is, for bound 1 only, how many of those used entries are still LIVE (not revoked).
    // `limitUsedOut - liveOut` is therefore the number of entries invalidated by a device generation change whose
    // holder has not released yet: the difference between "64 backings still in use" and "64 stale references".
    // It is 0 for bound 2 (the target backing's reference count is the whole story there) and on success.
    Status exportBacking(uint32_t surfaceID, const SurfaceLayout &layout, phx_os_mem *mem, uint32_t perm,
                         int32_t exporterPid, void *identity, SharedRef *out, uint64_t *cookieOut,
                         phx_os_mem **canonicalOut, uint32_t *limitOut = nullptr,
                         uint32_t *limitUsedOut = nullptr, uint32_t *liveOut = nullptr);

    // Import by cookie. The SHELL must have re-validated the calling task's IOSurface reference for this
    // (surfaceID, plane) first and pass the object it resolved: it must be the exact object the entry was
    // exported from. This call then proves the cookie is intact, belongs to the current device epoch, names the
    // same key, is not revoked, and that the requested rights are a subset of the grant.
    // Returns one reference and the entry's memory (owned by the registry; do NOT free it).
    Status importBacking(uint64_t cookie, uint32_t surfaceID, uint32_t plane, uint32_t wantPerm,
                         int32_t importerPid, void *identity, SharedRef *out, phx_os_mem **memOut,
                         SurfaceLayout *layoutOut);

    // Drop one reference. The last one frees the backing and gives the identity back (both outside the lock). A
    // stale ref is refused.
    Status release(SharedRef ref, int32_t pid);

    // Kernel display pin: the display path takes one reference to the LIVE entry over this exact object, so the
    // backing cannot be freed/reused while its pages may still be scanned. Only the in-kernel surface service calls
    // this (never a user client); the token is returned to the kernel caller and released with release(). Refused
    // for a revoked entry or an identity mismatch. `layoutOut` is the entry's authoritative layout.
    Status pinBacking(uint32_t surfaceID, uint32_t plane, void *identity, SharedRef *out, SurfaceLayout *layoutOut);
    // The backing object a held reference names (NULL for a stale/foreign reference). For kernel page enumeration.
    phx_os_mem *backingMem(SharedRef ref) const;

    // A device generation change (GPU reset, S4 restore, stop): every live entry is revoked in one step and the
    // cookie epoch moves, so every previously issued cookie and ref is now stale for NEW operations. Existing
    // references stay valid until released (a mapped client that is still draining is not yanked). Monotonic.
    Status invalidate(uint64_t newEpoch);
    uint64_t epoch() const { return epoch_; }

    // No reference taken. Used by the shell to validate an arm/present against a live backing, and by tests.
    // `identity` (when non-null) must be the same object the entry was exported from; a mismatch reads as empty.
    bool lookup(uint32_t surfaceID, uint32_t plane, void *identity, SharedRef *out, SurfaceLayout *layoutOut,
                uint32_t *permOut, ShareState *stateOut) const;

    ShareStats stats() const;
    // Snapshot the LIVE entries' identity for SurfaceReady's capacity pass, in ONE registry-lock section. Fills
    // livesOut[k] = the k-th live entry's PER-LIFE serial. A freed slot's next occupant gets a new, larger serial,
    // so unlike the 12-bit SharedRef generation a life can never wrap onto an old identity: its absence is a real
    // proof the backing is gone. If `queryRaw` names a live entry, *queryLifeOut is that entry's life (the
    // requester's own); otherwise it stays 0. *completeOut (when non-null) is true only when EVERY live entry fit
    // in `max`; a short buffer reports false so the caller treats the set as inconclusive. Revoked entries are
    // excluded (lookup reports them Revoked, not Live). No identity, address or content.
    uint32_t liveSnapshot(uint32_t queryRaw, uint64_t *livesOut, uint32_t max, bool *completeOut,
                          uint64_t *queryLifeOut = nullptr) const;
    // The cookie check alone (no registry state); exposed so a test can prove staleness without an entry.
    bool cookieValid(uint64_t cookie, uint32_t *slot, uint32_t *gen) const;

private:
    struct Entry {
        bool          used = false;
        bool          revoked = false;
        uint32_t      gen = 0;
        uint32_t      surfaceID = 0;
        SurfaceLayout layout{};
        phx_os_mem   *mem = nullptr;
        void         *identity = nullptr;   // the retained IOSurface object the export was authorized against
        uint32_t      perm = 0;
        int32_t       exporterPid = 0;
        uint32_t      refs = 0;
        uint32_t      importers = 0;
        uint64_t      serial = 0;     // per-life identity: unique for the registry's lifetime, never reused
    };
    Entry        e_[kShareMaxEntries];
    uint32_t     gen_[kShareMaxEntries]{};   // per-slot generation, bumped when a slot is freed
    uint64_t     serial_ = 0;                // monotonic per-life identity (never wrapped in practice)
    phx_os_ctx  *os_ = nullptr;
    phx_os_mutex *lock_ = nullptr;
    bool         ownsLock_ = false;
    uint64_t     epoch_ = 0;
    uint64_t     secret64_ = 0;         // CSPRNG-drawn cookie key (never the geometry-derived deviceId)
    uint32_t     usedCount_ = 0;
    IdentityReleaseFn identRelease_ = nullptr;
    void        *identUser_ = nullptr;
    mutable ShareStats st_{};                // guarded by lock_ (stats() copies under it)

    Entry       *findLiveLocked(uint32_t surfaceID, uint32_t plane);
    const Entry *findLiveLocked(uint32_t surfaceID, uint32_t plane) const;
    Entry       *entryOfLocked(SharedRef ref);
    uint32_t     takeSlotLocked();
    uint64_t     cookieForLocked(uint32_t slot, uint32_t gen) const;
    bool         parseCookieLocked(uint64_t cookie, uint32_t *slot, uint32_t *gen) const;
};

} // namespace mm
} // namespace phx
