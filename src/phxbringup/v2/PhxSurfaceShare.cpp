// SPDX-License-Identifier: MIT
// PhxSurfaceShare.cpp — selector 23: one IOSurface plane's backing shared by two authorized clients, and the
// async version fence over the same plane (core/mm/surface_share.cpp, core/sched/surface_ready.cpp).
//
// The IOSurface resolution is the one PhxAccel's nvrm-accel.cpp already runs on this machine
// (kexts/NVRM/accel/nvrm-accel.cpp: _ZN13IOSurfaceRoot13lookupSurfaceEjP4task, IOSurface::getMemoryDescriptor).
// IOSurfaceRoot::lookupSurface(id, task) is the AUTHORIZATION: it resolves the surface in the calling task's
// namespace, so a bare surface id from any other task resolves to nothing. This file therefore never compares
// pids instead of resolving, never trusts a cookie as authority, and never lets an id alone stand for an object:
// every op re-resolves the surface for the ACTUAL calling task and hands the registry the retained IOSurface
// reference (the identity) so a reissued id can never alias the old object's backing.
//
// Version 1 is deliberately narrow: plane 0 only, offset 0 only, packed formats whose geometry the IOSurface
// itself can confirm (width/height/bytesPerRow/pixel format), window inside the surface's memory descriptor.
// Anything else is refused here and the caller falls back to the existing copy path.
//
// What is deliberately NOT here: no RM handle, no KAPI, no dma-buf, no physical address in the reply, and no
// clientMemoryForType for a shared BO (the importer gets GPU access, not a kernel mapping of the producer's surface).
#include "PhxNativeClient.h"
#include "PhxV2Backend.h"

#include <sys/proc.h>
#include <string.h>

using namespace phx::v2;

// The kernel-internal IOSurface interface, declared exactly as nvrm-accel.cpp declares it (the same symbols,
// resolved from com.apple.iokit.IOSurface; see Info.plist OSBundleLibraries). Kept local to this TU so the rest of
// the shell has no IOSurface dependency.
class IOSurface {
public:
    IOMemoryDescriptor *getMemoryDescriptor() const;
    unsigned long long  getWidth() const;
    unsigned long long  getHeight() const;
    unsigned long long  getBytesPerRow() const;
    unsigned int        getPixelFormat() const;
};

extern "C" void *_ZN13IOSurfaceRoot13lookupSurfaceEjP4task(void *root, unsigned int id, task_t task);

static void *surfaceRoot() {
    static void *root = nullptr;
    if (!root) {
        OSDictionary *m = IOService::serviceMatching("IOSurfaceRoot");
        if (m) {
            root = IOService::waitForMatchingService(m, 5ull * 1000 * 1000 * 1000);
            m->release();
        }
    }
    return root;
}

// The IOSurface fourccs the core's PixelFormat understands. An unknown format is refused, never guessed: two
// clients that disagree about the bytes in a plane must not share it.
static uint32_t formatFromFourcc(uint32_t f) {
    switch (f) {
    case 0x42475241u: return static_cast<uint32_t>(phx::mm::PixelFormat::Bgra8);      // 'BGRA'
    case 0x52474241u: return static_cast<uint32_t>(phx::mm::PixelFormat::Rgba8);      // 'RGBA'
    case 0x6C313072u: return static_cast<uint32_t>(phx::mm::PixelFormat::Bgr10a2);    // 'l10r' ARGB2101010
    case 0x78663230u: return static_cast<uint32_t>(phx::mm::PixelFormat::P010);       // 'xf20' 10-bit biplanar
    case 0x78343230u: return static_cast<uint32_t>(phx::mm::PixelFormat::P010);       // 'x420' 10-bit biplanar
    default:          return 0;
    }
}

// The registry's identity-release callback (SurfaceShare::IdentityReleaseFn) AND the shell's own error path:
// every surface reference this file takes with lookupSurface is +1, and is given back exactly once through here.
void PhxBringup::releaseSurfaceIdentity(void *user, void *identity) {
    (void)user;
    if (identity) reinterpret_cast<OSObject *>(identity)->release();
}

// The calling task's own reference to the surface object, +1. Caller releases it with releaseSurfaceIdentity.
phx::Status PhxBringup::surfaceIdentity(task_t task, uint32_t surfaceID, void **identityOut) {
    if (identityOut) *identityOut = nullptr;
    if (!os_ || !task || !surfaceID || !identityOut) return phx::Status::BadArgument;
    void *root = surfaceRoot();
    if (!root) return phx::Status::NotReady;
    void *s = _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, surfaceID, task);
    if (!s) return phx::Status::NotFound;   // not this task's surface: no right to name it
    *identityOut = s;
    return phx::Status::Ok;
}

// ---- the authorization + backing bridge ------------------------------------------------------------------------
phx::Status PhxBringup::surfaceBacking(task_t task, uint32_t surfaceID, const phx::mm::SurfaceLayout &layout,
                                       phx_os_mem **memOut, void **identityOut) {
    if (memOut) *memOut = nullptr;
    if (identityOut) *identityOut = nullptr;
    if (!os_ || !task || !surfaceID || !memOut || !identityOut) return phx::Status::BadArgument;
    // v1: plane 0 only, descriptor base only. A plane-1 window (biplanar chroma) or a nonzero base has no
    // independent per-plane geometry getter to check it against, so it is not shared in this increment.
    if (layout.plane != 0 || layout.offset != 0) return phx::Status::Unsupported;
    void *root = surfaceRoot();
    if (!root) return phx::Status::NotReady;
    IOSurface *s = static_cast<IOSurface *>(_ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, surfaceID, task));
    if (!s) return phx::Status::NotFound;                 // not this task's surface: no right to share it
    phx::Status st = phx::Status::Ok;
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!md) {
        st = phx::Status::NotFound;
    } else {
        // The surface's own geometry is authoritative for plane 0: the client's width/height/stride/format must
        // be exactly what the surface reports, so neither side can make the other read the wrong bytes.
        const uint64_t w = s->getWidth(), h = s->getHeight(), p = s->getBytesPerRow();
        const uint32_t fmt = formatFromFourcc(s->getPixelFormat());
        if (!w || !h || !p || w != layout.width || h != layout.height || p != layout.pitch ||
            fmt != layout.format)
            st = phx::Status::BadArgument;
        const uint64_t total = md->getLength();
        if (st == phx::Status::Ok && (layout.offset > total || layout.length > total - layout.offset))
            st = phx::Status::BadArgument;
        if (st == phx::Status::Ok) {
            // The backend retains and prepares the descriptor for the life of the mem. The IOSurface reference
            // is transferred to the caller (and then to the registry on export); on failure it is dropped here.
            if (phx_os_iokit_mem_from_descriptor(os_, md, layout.offset, layout.length, memOut) != 0)
                st = phx::Status::NoMemory;
        }
    }
    if (st != phx::Status::Ok) {
        reinterpret_cast<OSObject *>(s)->release();
        return st;
    }
    *identityOut = s;
    return phx::Status::Ok;
}

// The producer's version-specific consumption handoff (COMPOSITE). The version must have been armed by THIS
// connection (actorPid), and the caller's surface object must still be the one the registry exported: the live
// entry's reference generation must equal the version's bound backingRef. That is the whole binding: one
// authorized IOSurface object, one backing generation, one producer version.
phx::Status PhxBringup::surfaceComposite(task_t task, uint32_t surfaceID, uint32_t plane, uint64_t seq,
                                         uint32_t actorConnId) {
    if (!os_ || !seq || !actorConnId || plane != 0) return phx::Status::BadArgument;
    void *identity = nullptr;
    phx::Status r = surfaceIdentity(task, surfaceID, &identity);
    if (r != phx::Status::Ok) return r;
    const uint64_t now = phx_os_time_ns(os_);
    surfaces_.advance(now);
    uint32_t backingRef = 0;
    if (!surfaces_.backingOf(surfaceID, plane, seq, &backingRef)) {
        r = phx::Status::StaleHandle;
    } else {
        phx::mm::SharedRef ref{};
        phx::mm::SurfaceLayout live{};
        uint32_t perm = 0;
        phx::mm::ShareState state = phx::mm::ShareState::Empty;
        if (!share_.lookup(surfaceID, plane, identity, &ref, &live, &perm, &state) ||
            state != phx::mm::ShareState::Live) {
            r = phx::Status::StaleHandle;   // revoked by a reset, or the surface is no longer shared
        } else if (ref.raw != backingRef) {
            r = phx::Status::StaleHandle;   // a newer/different backing generation: this version is not current
        } else {
            r = surfaces_.composited(surfaceID, plane, seq, actorConnId, now);
            if (r == phx::Status::NotReady) {
                // The live p0 failure (#1A): Scheduler::retired() is the minimum across queues, so this seq can
                // sit in Producing for microseconds (occasionally a few ms) right after the NVMTLEventSync
                // queue-fence wait. That is a transient, not a refusal: an unconditional NotReady here orphaned
                // the Ready slot forever (it was never composited, never presented, and only a TTL could free
                // it). Wait boundedly WITHOUT holding any mutex, re-prove the identity/backing binding (the
                // backing may have been revoked or re-shared across the wait), refresh the clock, advance, and
                // retry the handoff exactly once.
                phx::sched::SurfState vs = phx::sched::SurfState::None;
                if (surfaces_.stateOf(surfaceID, plane, seq, &vs) == phx::Status::Ok &&
                    vs == phx::sched::SurfState::Producing) {
                    surfaces_.wait(surfaceID, plane, seq, 5000000ull);   // bounded 5 ms sleeping wait
                    uint32_t rearmed = 0;
                    phx::mm::SharedRef recheck{};
                    phx::mm::ShareState state2 = phx::mm::ShareState::Empty;
                    if (share_.lookup(surfaceID, plane, identity, &recheck, nullptr, nullptr, &state2) &&
                        state2 == phx::mm::ShareState::Live && recheck.raw == backingRef &&
                        surfaces_.backingOf(surfaceID, plane, seq, &rearmed) && rearmed == backingRef) {
                        const uint64_t now2 = phx_os_time_ns(os_);
                        surfaces_.advance(now2);
                        r = surfaces_.composited(surfaceID, plane, seq, actorConnId, now2);
                    }
                }
            }
        }
    }
    releaseSurfaceIdentity(nullptr, identity);
    return r;
}

// The display path's exact-object resolve (kernel platform function phxSurfResolve), called BEFORE it programs a
// flip. The identity is the IOSurface object the display holds; the registry compares it with the live entry's
// retained object, so an id reissued to a new surface can never resolve the old backing. Ok only when a live
// entry exists AND the newest COMPOSITED version for the key carries exactly that backing generation.
phx::Status PhxBringup::surfaceResolve(void *identity, uint32_t surfaceID, uint32_t plane, uint32_t *backingRef,
                                       uint64_t *seqOut, uint32_t *stateOut) {
    if (backingRef) *backingRef = 0;
    if (seqOut) *seqOut = 0;
    if (stateOut) *stateOut = static_cast<uint32_t>(phx::sched::SurfState::None);
    if (!os_ || !identity || !surfaceID || plane != 0 || !backingRef || !seqOut || !stateOut)
        return phx::Status::BadArgument;
    surfaces_.advance(phx_os_time_ns(os_));
    phx::mm::SharedRef ref{};
    phx::mm::ShareState state = phx::mm::ShareState::Empty;
    if (!share_.lookup(surfaceID, plane, identity, &ref, nullptr, nullptr, &state) ||
        state != phx::mm::ShareState::Live)
        return phx::Status::StaleHandle;
    uint64_t seq = 0;
    phx::sched::SurfState st = phx::sched::SurfState::None;
    if (!surfaces_.newest(surfaceID, plane, phx::sched::SurfState::Composited, &seq, &st))
        return phx::Status::NotReady;   // nothing composited yet: the flip carries no Presented evidence
    if (st != phx::sched::SurfState::Composited)
        return phx::Status::NotReady;   // already Presented: this frame latched once; a re-flip carries no new latch
    uint32_t bound = 0;
    if (!surfaces_.backingOf(surfaceID, plane, seq, &bound) || bound != ref.raw)
        return phx::Status::StaleHandle;   // the composited version belongs to a superseded backing
    *backingRef = ref.raw;
    *seqOut = seq;
    *stateOut = static_cast<uint32_t>(st);
    return phx::Status::Ok;
}

// The display path's latch confirmation (kernel platform function phxSurfPresent). The identity is the exact
// IOSurface object the display flipped; the registry must still hold that object as the live entry, the version
// must carry its backing generation, and the latch token proves the caller observed the actual HUBP latch. A
// reset-revoked entry refuses even if the old frame is still on screen -- cross-reset state must not read as a new
// presentation.
phx::Status PhxBringup::surfacePresentLatched(void *identity, uint32_t surfaceID, uint32_t plane, uint64_t seq,
                                              uint32_t backingRef, uint32_t head, uint64_t latchToken) {
    if (!os_ || !identity || !surfaceID || !seq || !backingRef || !latchToken || plane != 0)
        return phx::Status::BadArgument;
    const uint64_t now = phx_os_time_ns(os_);
    surfaces_.advance(now);
    uint32_t bound = 0;
    if (!surfaces_.backingOf(surfaceID, plane, seq, &bound) || bound != backingRef)
        return phx::Status::StaleHandle;
    phx::mm::SharedRef ref{};
    phx::mm::ShareState state = phx::mm::ShareState::Empty;
    if (!share_.lookup(surfaceID, plane, identity, &ref, nullptr, nullptr, &state) ||
        state != phx::mm::ShareState::Live || ref.raw != backingRef)
        return phx::Status::StaleHandle;
    return surfaces_.presentLatched(surfaceID, plane, seq, head, latchToken, now);
}

// ---- DCN canonical-backing lease (kernel to kernel) -------------------------------------------------------------
// The display must build its DCN page table from the registry's OWN pinned pages, not from a descriptor it made
// itself. This validates the caller's layout against the entry's authoritative one, pins the entry, and writes
// every 4 KiB physical page. PhxAccel compares these pages with its descriptor's pages and refuses on any
// difference; a page-table entry therefore names exactly the registry backing, not "some MD with the same size".
phx::Status PhxBringup::surfaceDcnAcquire(void *identity, uint32_t surfaceID, uint32_t plane, uint32_t head,
                                         uint32_t width, uint32_t height, uint32_t pitch, uint32_t fourcc,
                                         uint64_t *pages, uint32_t maxPages, uint32_t *pageCountOut,
                                         uint32_t *backingRefOut, uint64_t *seqOut, uint64_t *leaseOut) {
    if (pageCountOut) *pageCountOut = 0;
    if (backingRefOut) *backingRefOut = 0;
    if (seqOut) *seqOut = 0;
    if (leaseOut) *leaseOut = 0;
    if (!os_ || !identity || !surfaceID || plane != 0 || head > 3 || !pages || !maxPages || !pageCountOut ||
        !backingRefOut || !seqOut || !leaseOut)
        return phx::Status::BadArgument;
    const uint32_t fmt = formatFromFourcc(fourcc);
    if (!fmt) return phx::Status::Unsupported;
    surfaces_.advance(phx_os_time_ns(os_));
    phx::mm::SharedRef look{};
    phx::mm::SurfaceLayout live{};
    phx::mm::ShareState state = phx::mm::ShareState::Empty;
    if (!share_.lookup(surfaceID, plane, identity, &look, &live, nullptr, &state) ||
        state != phx::mm::ShareState::Live)
        return phx::Status::StaleHandle;
    // The display's geometry/format is checked against the entry, not trusted: a caller that disagrees with the
    // exported plane must not map its own idea of the layout onto these pages.
    if (live.width != width || live.height != height || live.pitch != pitch || live.format != fmt)
        return phx::Status::BadArgument;
    const uint64_t pageCount64 = (live.length + 4095ull) / 4096ull;
    if (!pageCount64 || pageCount64 > maxPages) return phx::Status::NoResources;

    phx::mm::SharedRef pin{};
    phx::mm::SurfaceLayout pinned{};
    phx::Status r = share_.pinBacking(surfaceID, plane, identity, &pin, &pinned);
    if (r != phx::Status::Ok) return r;
    if (pin.raw != look.raw) {   // the entry changed under us: the pin does not describe the lookup
        share_.release(pin, 0);
        return phx::Status::StaleHandle;
    }
    phx_os_mem *mem = share_.backingMem(pin);
    if (!mem || pinned.length != live.length) {
        share_.release(pin, 0);
        return phx::Status::StaleHandle;
    }
    for (uint32_t page = 0; page < static_cast<uint32_t>(pageCount64); page++) {
        struct phx_os_mem_info info{};
        if (phx_os_mem_info(os_, mem, static_cast<uint64_t>(page) * 4096ull, &info) != 0 || !info.phys ||
            (info.phys & 4095ull)) {
            share_.release(pin, 0);
            return phx::Status::BadArgument;
        }
        pages[page] = info.phys;
    }
    uint64_t seq = 0;
    phx::sched::SurfState st = phx::sched::SurfState::None;
    uint32_t bound = 0;
    // Only a still-Composited version may pass its seq as pending present evidence: an already-Presented frame
    // has latched once, and presentLatched() would refuse it (NotReady), which used to show up as a
    // phxfb_zc_present_refused spike with phxfb_zc_presented flat. The scanout is still allowed; it just
    // carries no Presented evidence.
    if (surfaces_.newest(surfaceID, plane, phx::sched::SurfState::Composited, &seq, &st) &&
        st == phx::sched::SurfState::Composited && surfaces_.backingOf(surfaceID, plane, seq, &bound) &&
        bound == pin.raw)
        ;   // seq is this backing's newest composited version
    else
        seq = 0;   // the scanout is still allowed; it just carries no Presented evidence

    if (!dcnLock_) {
        share_.release(pin, 0);
        return phx::Status::NotReady;
    }
    phx_os_mutex_lock(dcnLock_);
    DcnLease *slot = nullptr;
    for (uint32_t i = 0; i < kDcnLeases; i++)
        if (!dcnLeases_[i].used) { slot = &dcnLeases_[i]; break; }
    if (!slot) {
        phx_os_mutex_unlock(dcnLock_);
        share_.release(pin, 0);
        return phx::Status::NoResources;
    }
    const uint64_t token = ++dcnLeaseToken_;
    slot->used = true;
    slot->token = token;
    slot->ref = pin;
    slot->surfaceID = surfaceID;
    slot->plane = plane;
    slot->head = head;
    slot->backingRef = pin.raw;
    slot->seq = seq;
    slot->identity = identity;
    phx_os_mutex_unlock(dcnLock_);

    *pageCountOut = static_cast<uint32_t>(pageCount64);
    *backingRefOut = pin.raw;
    *seqOut = seq;
    *leaseOut = token;
    return phx::Status::Ok;
}

phx::Status PhxBringup::surfaceDcnRelease(uint64_t lease, uint32_t head) {
    if (!os_ || !lease || !dcnLock_ || head > 3) return phx::Status::BadArgument;
    phx::mm::SharedRef ref{};
    phx_os_mutex_lock(dcnLock_);
    DcnLease *slot = nullptr;
    for (uint32_t i = 0; i < kDcnLeases; i++)
        if (dcnLeases_[i].used && dcnLeases_[i].token == lease && dcnLeases_[i].head == head)
            { slot = &dcnLeases_[i]; break; }
    if (!slot) {
        phx_os_mutex_unlock(dcnLock_);
        return phx::Status::StaleHandle;
    }
    ref = slot->ref;
    *slot = DcnLease{};
    phx_os_mutex_unlock(dcnLock_);
    return share_.release(ref, 0);   // outside the lease lock; may free the backing (no scanout can own it now)
}

// v2 present: the display's pin, the address/VMID it read back and the version must all be the same lease. A pin
// taken for an older composited version refuses a newer seq, so a late report cannot be attributed to it.
phx::Status PhxBringup::surfacePresentLatched2(void *identity, uint32_t surfaceID, uint32_t plane, uint64_t seq,
                                               uint32_t backingRef, uint32_t head, uint64_t latchToken,
                                               uint64_t lease, uint64_t address, uint32_t vmid) {
    if (!os_ || !lease || !address || (address & 4095ull) || !vmid || !dcnLock_)
        return phx::Status::BadArgument;
    phx_os_mutex_lock(dcnLock_);
    const DcnLease *slot = nullptr;
    for (uint32_t i = 0; i < kDcnLeases; i++)
        if (dcnLeases_[i].used && dcnLeases_[i].token == lease) { slot = &dcnLeases_[i]; break; }
    if (!slot || slot->head != head || slot->surfaceID != surfaceID || slot->plane != plane ||
        slot->identity != identity || slot->backingRef != backingRef || slot->ref.raw != backingRef) {
        phx_os_mutex_unlock(dcnLock_);
        return phx::Status::StaleHandle;
    }
    if (slot->seq && slot->seq != seq) {
        phx_os_mutex_unlock(dcnLock_);
        return phx::Status::StaleHandle;   // the pin belongs to a different composited version
    }
    phx_os_mutex_unlock(dcnLock_);
    return surfacePresentLatched(identity, surfaceID, plane, seq, backingRef, head, latchToken);
}

// ---- selector 23 ------------------------------------------------------------------------------------------------
static bool surfShape(const IOExternalMethodArguments *a) {
    return a->scalarInputCount == 0 && a->scalarOutputCount == 0 &&
           a->structureInputSize == sizeof(phxn_surf_share) &&
           a->structureOutputSize == sizeof(phxn_surf_share) && !a->structureInputDescriptor &&
           !a->structureOutputDescriptor;
}

// In/out: phxn_surf_share in structureInput, the same struct with status/state/bo_handle/cookie filled in
// structureOutput. Op failures are reported IN BAND (status = phx::Status) and the method returns success; a
// malformed shape or an unknown version is a bad argument, because there is no valid reply to write.
//
// Gate (debug.phx_surfshare, default 0): EXPORT/IMPORT/ARM/COMPOSITE are refused while it is 0. READY/CANCEL/
// RELEASE stay available so a client can always sample, fail and drain what it already holds. PRESENT is refused
// unconditionally: only the display path's latch confirmation (phxSurfPresent) may mark a frame Presented.
IOReturn IOAccelPhxNativeClient::doSurfShare(IOExternalMethodArguments *a) {
    if (!owner_) return kIOReturnNotReady;
    if (!surfShape(a)) return kIOReturnBadArgument;
    phxn_surf_share in;
    bcopy(a->structureInput, &in, sizeof(in));
    phxn_surf_share out = in;
    out.bo_handle = 0;
    out.cookie = 0;
    out.state = PHXN_SS_STATE_NONE;
    out.status = static_cast<uint32_t>(phx::Status::BadArgument);

    phx::Status r = phx::Status::BadArgument;
    if (in.version != PHXN_SURF_SHARE_VERSION || in.reserved[0] || in.reserved[1] || in.reserved[2] ||
        in.reserved[3]) {
        bcopy(&out, a->structureOutput, sizeof(out));
        return kIOReturnSuccess;
    }

    const int32_t pid = proc_selfpid();
    const uint64_t now = phx_os_time_ns(owner_->osCtx());
    phx::mm::SurfaceLayout L{};
    L.offset = in.offset; L.length = in.length; L.pitch = in.pitch;
    L.width = in.width; L.height = in.height; L.format = in.format; L.plane = in.plane;
    phx::sched::SurfState st = phx::sched::SurfState::None;

    // v1 shares plane 0 only (see surfaceBacking). RELEASE names a Bo, not a plane.
    const bool planeOk = in.op == PHXN_SS_OP_RELEASE || in.plane == 0;
    const bool gated = in.op == PHXN_SS_OP_EXPORT || in.op == PHXN_SS_OP_IMPORT || in.op == PHXN_SS_OP_ARM ||
                       in.op == PHXN_SS_OP_COMPOSITE;
    if (!planeOk) {
        out.status = static_cast<uint32_t>(phx::Status::Unsupported);
        bcopy(&out, a->structureOutput, sizeof(out));
        return kIOReturnSuccess;
    }
    if (gated && !owner_->surfShareEnabled()) {
        out.status = static_cast<uint32_t>(phx::Status::Unsupported);
        bcopy(&out, a->structureOutput, sizeof(out));
        return kIOReturnSuccess;
    }

    switch (in.op) {
    case PHXN_SS_OP_EXPORT: {
        phx_os_mem *mem = nullptr;
        void *identity = nullptr;
        phx::mm::SharedRef ref{};
        uint64_t cookie = 0;
        phx_os_mem *canonical = nullptr;
        uint32_t shareLimit = 0;   // 1 free entry, 2 refs on the target backing
        uint32_t shareUsed = 0;    // that bound's occupancy at the refusal (counts only)
        uint32_t shareLive = 0;    // of shareUsed, how many entries are live rather than revoked (bound 1 only)
        r = owner_->surfaceBacking(task_, in.surfaceID, L, &mem, &identity);
        if (r == phx::Status::Ok)
            r = owner_->surfaceShare().exportBacking(in.surfaceID, L, mem, in.flags, pid, identity, &ref, &cookie,
                                                     &canonical, &shareLimit, &shareUsed, &shareLive);
        if (r != phx::Status::Ok) {
            // The registry owns both only after a successful export; otherwise this call still does.
            if (mem) phx_os_mem_free(owner_->osCtx(), mem);
            if (identity) PhxBringup::releaseSurfaceIdentity(nullptr, identity);
            if (r == phx::Status::NoResources && shareLimit) {
                // Counts only: name WHICH bound refused, without a cookie, handle, address or content. A failure
                // BEFORE exportBacking (shareLimit 0) has no proved bound, so it reports nothing rather than
                // guessing an entry/ref attribution.
                out.reserved[0] = shareLimit;   // 1 entry, 2 ref
                out.reserved[1] = shareUsed;    // occupancy of THAT bound (not a global ref total)
                out.reserved[2] = shareLimit == 2 ? phx::mm::kShareMaxRefs : phx::mm::kShareMaxEntries;
                // For the entry-table bound, how many of `used` are still live. used-live is the number of
                // revoked entries a generation change invalidated whose holders have not released: this is what
                // separates a legitimately full table from a missing-release backlog. Bound 2 reports 0.
                out.reserved[3] = shareLimit == 1 ? shareLive : 0;
            }
            break;
        }
        // The join may have handed us the entry's canonical backing instead of `mem` (and already freed the
        // duplicate). The Bo must reference exactly what the registry will keep alive.
        phx::mm::BoHandle h{};
        r = table_.createShared(ref, canonical, L.length, in.flags, in.surfaceID, in.plane, &h);
        if (r != phx::Status::Ok) {
            if (r == phx::Status::NoResources) {
                // The BoTable side of the same EXPORT NoResources: the per-client BO table is full.
                const phx::mm::Stats bs = table_.stats();
                out.reserved[0] = 3;
                out.reserved[1] = bs.liveBos;
                out.reserved[2] = phx::mm::kMaxBos;
            }
            owner_->surfaceShare().release(ref, pid);   // frees the backing/identity if this was its last reference
            break;
        }
        out.cookie = cookie;
        out.bo_handle = phx::mm::toUserspace(h);
        break;
    }
    case PHXN_SS_OP_IMPORT: {
        phx::mm::SharedRef ref{};
        phx_os_mem *mem = nullptr;
        phx::mm::SurfaceLayout got{};
        void *identity = nullptr;
        r = owner_->surfaceIdentity(task_, in.surfaceID, &identity);
        if (r == phx::Status::Ok) {
            r = owner_->surfaceShare().importBacking(in.cookie, in.surfaceID, in.plane, in.flags, pid, identity,
                                                     &ref, &mem, &got);
            PhxBringup::releaseSurfaceIdentity(nullptr, identity);   // the registry compared it; it kept no ref
        }
        if (r == phx::Status::Ok) {
            // A caller that supplied geometry must match the entry exactly: the registry already pins the first
            // exporter's layout, and this keeps a second client from aliasing a different stride/format onto it.
            const bool mismatch = (in.format && in.format != got.format) ||
                                  (in.width && in.width != got.width) ||
                                  (in.height && in.height != got.height) ||
                                  (in.pitch && in.pitch != got.pitch) ||
                                  (in.offset && in.offset != got.offset) ||
                                  (in.length && in.length != got.length);
            if (mismatch) {
                owner_->surfaceShare().release(ref, pid);
                r = phx::Status::BadArgument;
            }
        }
        if (r == phx::Status::Ok) {
            phx::mm::BoHandle h{};
            // The importing Bo holds the grant THIS client asked for (<= the entry's), and mapSharedRange turns
            // it into PTEs: read-only importers can never write the producer's plane.
            r = table_.createShared(ref, mem, got.length, in.flags, in.surfaceID, in.plane, &h);
            if (r != phx::Status::Ok) {
                owner_->surfaceShare().release(ref, pid);
            } else {
                out.bo_handle = phx::mm::toUserspace(h);
                out.offset = got.offset;
                out.length = got.length;
                out.format = got.format;
                out.width = got.width;
                out.height = got.height;
                out.pitch = got.pitch;
            }
        }
        break;
    }
    case PHXN_SS_OP_RELEASE: {
        // The ONLY release path for a Shared Bo; an ordinary BOFREE refuses Shared, so a grant cannot be dropped
        // from under the other client or the display by the wrong selector.
        // Releasing a mapped shared BO unmaps its PTEs and issues a GCVM TLB flush (GC MMIO) if bound to a HW VMID.
        PhxBringup::GfxoffGuard gfx(owner_);
        r = gfx.ok ? table_.releaseShared(in.bo_handle, table_.lastSeq()) : phx::Status::Busy;
        break;
    }
    case PHXN_SS_OP_ARM: {
        // `seq` must be one of THIS connection's real scheduler tickets (recorded only when Scheduler::submit
        // returned Ok). The CPU-simulated path (no GPU) never records one, so it can never arm a version, and a
        // ticket minted before a reset carries its old generation and is refused by the core fence.
        uint32_t ticketGen = 0;
        const uint64_t seq = in.seq ? in.seq : emitted_;
        void *identity = nullptr;
        if (!seq || !recentTicket(seq, &ticketGen)) {
            r = phx::Status::StaleHandle;
            break;
        }
        phx::mm::SharedRef held{};
        if (!table_.holdsSharedSurface(in.surfaceID, in.plane, phx::mm::ShareWrite, &held)) {
            r = phx::Status::BadArgument;   // the producer must hold its own writable grant over this plane
            break;
        }
        // The grant alone is not the binding: the named ticket must have been submitted by THIS connection, in
        // THIS VMID, while that exact writable backing was mapped. A ticket minted before the import (or after a
        // release/re-map that changed the grant) does not arm the version.
        if (!vmid_ || !table_.sharedWriteBinding(seq, in.surfaceID, in.plane, held, vmid_)) {
            r = phx::Status::StaleHandle;
            break;
        }
        r = owner_->surfaceIdentity(task_, in.surfaceID, &identity);   // the task must still own the surface
        if (r == phx::Status::Ok) {
            // Same tick discipline as READY/COMPOSITE/RESOLVE/PRESENT/DCN_ACQUIRE: promote/expire before acting.
            // Omitting it here was the #1B aggravator — expired-but-not-yet-failed records were invisible to the
            // capacity pass until some other op happened to advance first.
            owner_->surfaceReady().advance(now);
            // Order matters and the two RANK_NONE locks never nest: read the insertion boundary under SurfaceReady's
            // own lock FIRST (released before the registry is touched), then take ONE complete registry snapshot
            // under SurfaceShare's own lock. A record armed after the boundary carries a serial above it, so this
            // sample can never free a backing that connection B created and armed after A's snapshot. The registry's
            // per-life identity — not the 12-bit SharedRef generation — is the absence evidence.
            const uint64_t boundary = owner_->surfaceReady().livenessBoundary();
            uint64_t liveLives[phx::mm::kShareMaxEntries];
            bool liveComplete = false;
            uint64_t myLife = 0;
            const uint32_t liveCount = owner_->surfaceShare().liveSnapshot(held.raw, liveLives,
                                                                           phx::mm::kShareMaxEntries, &liveComplete,
                                                                           &myLife);
            phx::sched::BackingLiveness live{};
            live.lives = liveLives;
            live.count = liveCount;
            live.serialBoundary = boundary;
            live.backingLife = myLife;
            live.complete = liveComplete;
            phx::sched::ArmBusyDiag busy{};
            r = owner_->surfaceReady().arm(in.surfaceID, in.plane, seq, connId_, held.raw, ticketGen, now, &busy, live);
            if (r == phx::Status::Busy) {
                // Counts only (no handle/address/content): which capacity refused and the occupancy at that
                // moment, so a live refusal is attributable without changing the status or the policy.
                out.reserved[0] = busy.reason;
                out.reserved[1] = busy.used;
                out.reserved[2] = busy.pending;
                out.reserved[3] = busy.slots;
            }
        }
        PhxBringup::releaseSurfaceIdentity(nullptr, identity);
        if (r == phx::Status::Ok) {
            out.seq = seq;
            if (owner_->surfaceReady().stateOf(in.surfaceID, in.plane, seq, &st) == phx::Status::Ok)
                out.state = static_cast<uint32_t>(st);
        }
        break;
    }
    case PHXN_SS_OP_READY: {
        void *identity = nullptr;
        r = owner_->surfaceIdentity(task_, in.surfaceID, &identity);
        PhxBringup::releaseSurfaceIdentity(nullptr, identity);
        if (r == phx::Status::Ok) {
            owner_->surfaceReady().advance(now);
            // READY is answered only to a connection that actually holds this plane's live shared backing (its
            // own SharedRef generation). Merely being able to name the surface is not enough: a stale/foreign
            // backing must not read someone else's version as its own.
            phx::mm::SharedRef held{};
            if (!table_.holdsSharedSurface(in.surfaceID, in.plane, 0, &held)) {
                r = phx::Status::StaleHandle;
                break;
            }
            if (in.seq) {
                r = owner_->surfaceReady().stateChecked(in.surfaceID, in.plane, in.seq, held.raw, &st);
            } else {
                uint64_t newestSeq = 0;
                uint32_t bound = 0;
                if (owner_->surfaceReady().newest(in.surfaceID, in.plane, phx::sched::SurfState::Ready, &newestSeq,
                                                  &st) &&
                    owner_->surfaceReady().backingOf(in.surfaceID, in.plane, newestSeq, &bound) &&
                    bound == held.raw) {
                    out.seq = newestSeq;
                    r = phx::Status::Ok;
                } else {
                    r = phx::Status::NotFound;
                }
            }
            if (r == phx::Status::Ok) out.state = static_cast<uint32_t>(st);
        }
        break;
    }
    case PHXN_SS_OP_COMPOSITE:
        // Version-specific consumption handoff: names the exact (surface, plane, seq) this producer armed, and
        // re-checks the caller's IOSurface object against the registry entry generation the version is bound to.
        r = owner_->surfaceComposite(task_, in.surfaceID, in.plane, in.seq, connId_);
        if (r == phx::Status::Ok &&
            owner_->surfaceReady().stateOf(in.surfaceID, in.plane, in.seq, &st) == phx::Status::Ok)
            out.state = static_cast<uint32_t>(st);
        break;
    case PHXN_SS_OP_PRESENT:
        // Refused by design. Presented requires the display path's real latch evidence; a user client cannot
        // supply it, and a "submitted"/VBL counter is not a latch. The display path calls phxSurfPresent instead.
        r = phx::Status::Unsupported;
        break;
    case PHXN_SS_OP_CANCEL: {
        void *identity = nullptr;
        r = owner_->surfaceIdentity(task_, in.surfaceID, &identity);
        PhxBringup::releaseSurfaceIdentity(nullptr, identity);
        if (r == phx::Status::Ok)
            r = owner_->surfaceReady().cancel(in.surfaceID, in.plane, in.seq, connId_);
        break;
    }
    default:
        break;
    }

    out.status = static_cast<uint32_t>(r);
    bcopy(&out, a->structureOutput, sizeof(out));
    return kIOReturnSuccess;
}
