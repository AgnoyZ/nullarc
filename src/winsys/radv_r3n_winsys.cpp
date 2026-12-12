//
//  radv_r3n_winsys.cpp — Implementation of Mesa RADV Vulkan winsys adapter.
//
#include "radv_r3n_winsys.h"
#include <string.h>

namespace rdna3 {

RadvR3nWinsys::RadvR3nWinsys(R3nUserClient *client, bool n48nTransport)
    : client_(client), n48n_transport_(n48nTransport) {}

RadvR3nWinsys::~RadvR3nWinsys() { share_close(); }

bool RadvR3nWinsys::init() {
    if (!client_) return false;

    uint32_t out[4] = {};
    if (!client_->hello(R3N_ABI_VERSION, 0, out)) return false;

    r3n_info info = {};
    if (!client_->query_info(info)) return false;

    gpu_info_.pci_id             = (info.chip_id << 16) | info.chip_rev;
    gpu_info_.chip_class         = info.ip_version_major; // 11 (GFX11)
    gpu_info_.family             = info.family;           // CHIP_PHOENIX
    gpu_info_.num_cu             = info.cu_count;         // 12
    gpu_info_.max_waves_per_cu   = 32;
    gpu_info_.vram_size_bytes    = info.vram_size_bytes;
    gpu_info_.gtt_size_bytes     = info.gtt_size_bytes;
    gpu_info_.has_dedicated_vram = false;                 // APU
    gpu_info_.has_rebar          = (info.vram_visible_bytes >= info.vram_size_bytes - 64ull * kMiB);

    initialized_ = true;
    return true;
}

RadvBo *RadvR3nWinsys::alloc_bo(uint64_t size, uint32_t domain, uint64_t gpu_va) {
    if (!initialized_ || size == 0) return nullptr;

    r3n_gem_create_in in = {};
    in.size_bytes      = size;
    in.alignment_bytes = 4096;
    in.domain          = domain;

    uint32_t handle = 0;
    uint64_t allocated_size = 0;
    if (!client_->bo_create(in, handle, allocated_size)) return nullptr;

    // Map into GPU VA space
    if (gpu_va != 0) {
        r3n_gem_va va_in = {};
        va_in.handle    = handle;
        va_in.op        = R3N_VA_OP_MAP;
        va_in.flags     = R3N_VM_PAGE_READABLE | R3N_VM_PAGE_WRITEABLE;
        va_in.gpu_va    = gpu_va;
        va_in.map_size  = allocated_size;
        if (!client_->gem_va(va_in)) {
            client_->bo_free(handle);
            return nullptr;
        }
    }

    auto *bo = new RadvBo();
    bo->handle  = handle;
    bo->size    = allocated_size;
    bo->va      = gpu_va;
    bo->cpu_ptr = nullptr;
    return bo;
}

void RadvR3nWinsys::free_bo(RadvBo *bo) {
    if (!bo || !initialized_) return;

    if (bo->va != 0) {
        r3n_gem_va va_in = {};
        va_in.handle = bo->handle;
        va_in.op     = R3N_VA_OP_UNMAP;
        client_->gem_va(va_in);
    }

    client_->bo_free(bo->handle);
    delete bo;
}

uint64_t RadvR3nWinsys::submit_ib(uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t size_dwords, uint32_t ip_type) {
    if (!initialized_) return 0;

    r3n_cs_in cs = {};
    cs.ctx_id     = ctx_id;
    cs.num_ibs    = 1;
    cs.ibs[0].gpu_va      = ib_gpu_va;
    cs.ibs[0].size_dwords = size_dwords;
    cs.ibs[0].ip_type     = ip_type;

    uint64_t seqno = 0;
    if (!client_->submit_cs(cs, seqno)) return 0;
    // A real N48N submit is a ticket the selector-23 ARM can name; the kernel re-checks that THIS connection made
    // it, so recording it here is not authority. A simulated (non-N48N) submit is not recorded at all.
    if (n48n_transport_ && seqno) phx::share::noteSubmit(seqno, 0);
    return seqno;
}

bool RadvR3nWinsys::wait_fence(uint64_t fence_seqno, uint64_t timeout_ns) {
    if (!initialized_) return false;
    bool retired = false;
    if (!client_->wait_seq(fence_seqno, timeout_ns, retired)) return false;
    return retired;
}

// ---- selector 23 -----------------------------------------------------------------------------------------------

bool RadvR3nWinsys::share_open(phx::share::Transport *transport) {
    if (share_.isOpen()) return share_.capable();
    // No init() means no winsys BO/VM context; the client may still be opened by a caller that only exports a
    // surface the kernel already authorized, so this is deliberately not gated on initialized_.
    if (!transport) transport = phx::share::createIokitTransport();
    if (!transport) return false;
    // Client::open owns the transport from here (deletes it on any failure).
    const bool ok = share_.open(transport);
    if (ok) {
        // This is the submission side, so its connection is the one the process's other clients must borrow:
        // selector 23 binds a ticket to the connection that made it, and ARM from a different connection is refused.
        phx::share::adoptProcessClient(&share_);
    }
    return ok;
}

void RadvR3nWinsys::share_close() {
    if (phx::share::processClient() == &share_) phx::share::adoptProcessClient(nullptr);
    share_.close();
}

phx::share::Client *RadvR3nWinsys::processShareClient() { return phx::share::processClient(); }

bool RadvR3nWinsys::share_export(uint32_t surfaceID, uint32_t plane, const phx::share::Layout &layout,
                                 uint32_t perm, RadvSharedSurface *out) {
    if (!out || !share_available()) return false;
    phx::share::SurfaceDesc desc{};
    desc.surfaceID = surfaceID;
    desc.plane = plane;
    desc.layout = layout;
    uint64_t cookie = 0;
    uint32_t bo = 0;
    if (share_.exportBacking(desc, perm, &cookie, &bo) != phx::share::Result::Ok) return false;
    RadvSharedSurface s{};
    s.surfaceID = surfaceID;
    s.plane = plane;
    s.cookie = cookie;
    s.bo = bo;
    s.perm = perm;
    s.layout = layout;
    s.layout.plane = plane;
    *out = s;
    return true;
}

bool RadvR3nWinsys::share_import(uint32_t surfaceID, uint32_t plane, uint64_t cookie, uint32_t perm,
                                 RadvSharedSurface *out) {
    if (!out || !share_available()) return false;
    uint32_t bo = 0;
    phx::share::Layout got{};
    if (share_.importBacking(surfaceID, plane, cookie, perm, &got, &bo) != phx::share::Result::Ok) return false;
    RadvSharedSurface s{};
    s.surfaceID = surfaceID;
    s.plane = plane;
    s.cookie = cookie;
    s.bo = bo;
    s.perm = perm;
    s.layout = got;
    *out = s;
    return true;
}

bool RadvR3nWinsys::share_release(RadvSharedSurface &s) {
    if (!s.valid()) return false;
    const bool ok = share_.release(s.bo) == phx::share::Result::Ok;
    if (ok) s.bo = 0;   // released exactly once: a second release would name a handle another client may now hold
    return ok;
}

bool RadvR3nWinsys::share_arm(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t *seqOut,
                              uint32_t *stateOut) {
    if (!share_available()) return false;
    const phx::share::Ticket t = seq ? phx::share::Ticket{seq, 0} : phx::share::lastSubmit();
    if (!t.valid()) return false;   // nothing this process submitted: do not arm a version
    uint64_t armed = 0;
    if (share_.arm(surfaceID, plane, t, stateOut, &armed) != phx::share::Result::Ok) return false;
    // The kernel names the exact ticket; a reply that does not echo it is a kernel bug, not a version.
    if (armed != t.seq) return false;
    if (seqOut) *seqOut = armed;
    return true;
}

bool RadvR3nWinsys::share_ready(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut) {
    if (!share_available()) return false;
    return share_.ready(surfaceID, plane, seq, stateOut, nullptr) == phx::share::Result::Ok;
}

bool RadvR3nWinsys::share_composite(uint32_t surfaceID, uint32_t plane, uint64_t seq) {
    if (!share_available()) return false;
    return share_.composite(surfaceID, plane, seq, nullptr) == phx::share::Result::Ok;
}

bool RadvR3nWinsys::share_cancel(uint32_t surfaceID, uint32_t plane, uint64_t seq) {
    if (!share_available()) return false;
    return share_.cancel(surfaceID, plane, seq) == phx::share::Result::Ok;
}

} // namespace rdna3
