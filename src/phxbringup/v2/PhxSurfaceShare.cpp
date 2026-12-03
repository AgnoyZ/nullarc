// SPDX-License-Identifier: MIT
// PhxSurfaceShare.cpp — selector 23: one IOSurface plane's backing shared by two authorized clients, and the
// async version fence over the same plane (core/mm/surface_share.cpp, core/sched/surface_ready.cpp).
//
// The IOSurface resolution is the one PhxAccel's nvrm-accel.cpp already runs on this machine
// (kexts/NVRM/accel/nvrm-accel.cpp: _ZN13IOSurfaceRoot13lookupSurfaceEjP4task, IOSurface::getMemoryDescriptor).
// IOSurfaceRoot::lookupSurface(id, task) is the AUTHORIZATION: it resolves the surface in the calling task's
// namespace, so a bare surface id from any other task resolves to nothing. This file therefore never compares
// pids and never trusts a cookie as authority; the cookie only names a registry entry whose integrity and epoch
// the core checks. A client's own geometry is verified against the surface's, and the window must lie inside the
// surface's memory descriptor, before any page is shared.
//
// What is deliberately NOT here: no RM handle, no KAPI, no dma-buf, no physical address in the reply, and no
// clientMemoryForType for a shared BO (the importer gets GPU access, not a kernel mapping of the producer's surface).
#include "PhxNativeClient.h"
#include "PhxV2Backend.h"

#include <sys/proc.h>
#include <string.h>

using namespace phx::v2;

// The kernel-internal IOSurface interface, declared exactly as nvrm-accel.cpp declares it (the same three symbols,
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

// ---- the authorization + backing bridge ------------------------------------------------------------------------
phx::Status PhxBringup::surfaceBacking(task_t task, uint32_t surfaceID, const phx::mm::SurfaceLayout &layout,
                                       phx_os_mem **memOut) {
    if (memOut) *memOut = nullptr;
    if (!os_ || !task || !surfaceID || !memOut) return phx::Status::BadArgument;
    void *root = surfaceRoot();
    if (!root) return phx::Status::NotReady;
    IOSurface *s = static_cast<IOSurface *>(_ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, surfaceID, task));
    if (!s) return phx::Status::NotFound;                 // not this task's surface: no right to share it
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!md) {
        reinterpret_cast<OSObject *>(s)->release();
        return phx::Status::NotFound;
    }
    phx::Status st = phx::Status::Ok;
    if (layout.plane == 0) {
        // The surface's own geometry is authoritative for plane 0. (A biplanar plane > 0 has no independent
        // geometry getter here; its window is still bounded by the descriptor check below and identical across
        // both clients, because the registry compares the full layout of every exporter against the first one.)
        const uint64_t w = s->getWidth(), h = s->getHeight(), p = s->getBytesPerRow();
        const uint32_t fmt = formatFromFourcc(s->getPixelFormat());
        if (!w || !h || !p || w != layout.width || h != layout.height || p != layout.pitch ||
            fmt != layout.format)
            st = phx::Status::BadArgument;
    }
    const uint64_t total = md->getLength();
    if (st == phx::Status::Ok && (layout.offset > total || layout.length > total - layout.offset))
        st = phx::Status::BadArgument;
    if (st == phx::Status::Ok) {
        // The backend retains and prepares the descriptor for the life of the mem; our surface reference is all
        // this call needs, so it is dropped on every path below.
        if (phx_os_iokit_mem_from_descriptor(os_, md, layout.offset, layout.length, memOut) != 0)
            st = phx::Status::NoMemory;
    }
    reinterpret_cast<OSObject *>(s)->release();
    return st;
}

phx::Status PhxBringup::surfaceAuthorize(task_t task, uint32_t surfaceID, uint32_t plane, uint64_t offset,
                                         uint64_t length) {
    if (!task || !surfaceID || plane >= phx::mm::kSharePlaneMax) return phx::Status::BadArgument;
    void *root = surfaceRoot();
    if (!root) return phx::Status::NotReady;
    IOSurface *s = static_cast<IOSurface *>(_ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, surfaceID, task));
    if (!s) return phx::Status::NotFound;
    phx::Status st = phx::Status::Ok;
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!md) {
        st = phx::Status::NotFound;
    } else if (length) {
        const uint64_t total = md->getLength();
        if (offset > total || length > total - offset) st = phx::Status::BadArgument;
    }
    reinterpret_cast<OSObject *>(s)->release();
    return st;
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

    switch (in.op) {
    case PHXN_SS_OP_EXPORT: {
        phx_os_mem *mem = nullptr;
        phx::mm::SharedRef ref{};
        uint64_t cookie = 0;
        r = owner_->surfaceBacking(task_, in.surfaceID, L, &mem);
        if (r == phx::Status::Ok)
            r = owner_->surfaceShare().exportBacking(in.surfaceID, L, mem, in.flags, pid, &ref, &cookie);
        if (r != phx::Status::Ok) {
            // The registry owns `mem` only after a successful export; otherwise the caller still does.
            if (mem) phx_os_mem_free(owner_->osCtx(), mem);
            break;
        }
        phx::mm::BoHandle h{};
        r = table_.createShared(ref, mem, L.length, &h);
        if (r != phx::Status::Ok) {
            owner_->surfaceShare().release(ref, pid);   // frees the backing if this was its last reference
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
        r = owner_->surfaceAuthorize(task_, in.surfaceID, in.plane, 0, 0);
        if (r == phx::Status::Ok)
            r = owner_->surfaceShare().importBacking(in.cookie, in.surfaceID, in.plane, in.flags, pid, &ref, &mem,
                                                    &got);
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
            r = table_.createShared(ref, mem, got.length, &h);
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
        r = table_.free(in.bo_handle, table_.lastSeq());
        break;
    case PHXN_SS_OP_ARM: {
        const uint64_t seq = in.seq ? in.seq : emitted_;
        if (!seq) break;
        r = owner_->surfaceAuthorize(task_, in.surfaceID, in.plane, 0, 0);
        if (r == phx::Status::Ok)
            r = owner_->surfaceReady().arm(in.surfaceID, in.plane, seq, static_cast<uint32_t>(pid), now);
        if (r == phx::Status::Ok) {
            out.seq = seq;
            if (owner_->surfaceReady().stateOf(in.surfaceID, in.plane, seq, &st) == phx::Status::Ok)
                out.state = static_cast<uint32_t>(st);
        }
        break;
    }
    case PHXN_SS_OP_READY: {
        r = owner_->surfaceAuthorize(task_, in.surfaceID, in.plane, 0, 0);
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
    case PHXN_SS_OP_PRESENT:
        r = owner_->surfaceAuthorize(task_, in.surfaceID, in.plane, 0, 0);
        if (r == phx::Status::Ok)
            r = owner_->surfaceReady().present(in.surfaceID, in.plane, in.seq, now);
        if (r == phx::Status::Ok &&
            owner_->surfaceReady().stateOf(in.surfaceID, in.plane, in.seq, &st) == phx::Status::Ok)
            out.state = static_cast<uint32_t>(st);
        break;
    case PHXN_SS_OP_CANCEL:
        r = owner_->surfaceAuthorize(task_, in.surfaceID, in.plane, 0, 0);
        if (r == phx::Status::Ok) r = owner_->surfaceReady().cancel(in.surfaceID, in.plane, in.seq);
        break;
    default:
        break;
    }

    out.status = static_cast<uint32_t>(r);
    bcopy(&out, a->structureOutput, sizeof(out));
    return kIOReturnSuccess;
}
