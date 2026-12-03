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
                                         int32_t actorPid) {
    if (!os_ || !seq || plane != 0) return phx::Status::BadArgument;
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
            r = surfaces_.composited(surfaceID, plane, seq, static_cast<uint32_t>(actorPid), now);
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
        r = owner_->surfaceBacking(task_, in.surfaceID, L, &mem, &identity);
        if (r == phx::Status::Ok)
            r = owner_->surfaceShare().exportBacking(in.surfaceID, L, mem, in.flags, pid, identity, &ref, &cookie,
                                                     &canonical);
        if (r != phx::Status::Ok) {
            // The registry owns both only after a successful export; otherwise this call still does.
            if (mem) phx_os_mem_free(owner_->osCtx(), mem);
            if (identity) PhxBringup::releaseSurfaceIdentity(nullptr, identity);
            break;
        }
        // The join may have handed us the entry's canonical backing instead of `mem` (and already freed the
        // duplicate). The Bo must reference exactly what the registry will keep alive.
        phx::mm::BoHandle h{};
        r = table_.createShared(ref, canonical, L.length, in.flags, in.surfaceID, in.plane, &h);
        if (r != phx::Status::Ok) {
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
    case PHXN_SS_OP_RELEASE:
        // The ONLY release path for a Shared Bo; an ordinary BOFREE refuses Shared, so a grant cannot be dropped
        // from under the other client or the display by the wrong selector.
        r = table_.releaseShared(in.bo_handle, table_.lastSeq());
        break;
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
        r = owner_->surfaceIdentity(task_, in.surfaceID, &identity);   // the task must still own the surface
        if (r == phx::Status::Ok)
            r = owner_->surfaceReady().arm(in.surfaceID, in.plane, seq, static_cast<uint32_t>(pid), held.raw,
                                           ticketGen, now);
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
            if (in.seq) {
                r = owner_->surfaceReady().stateOf(in.surfaceID, in.plane, in.seq, &st);
            } else {
                uint64_t newestSeq = 0;
                if (owner_->surfaceReady().newest(in.surfaceID, in.plane, phx::sched::SurfState::Ready, &newestSeq,
                                                  &st)) {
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
        r = owner_->surfaceComposite(task_, in.surfaceID, in.plane, in.seq, pid);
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
            r = owner_->surfaceReady().cancel(in.surfaceID, in.plane, in.seq, static_cast<uint32_t>(pid));
        break;
    }
    default:
        break;
    }

    out.status = static_cast<uint32_t>(r);
    bcopy(&out, a->structureOutput, sizeof(out));
    return kIOReturnSuccess;
}
