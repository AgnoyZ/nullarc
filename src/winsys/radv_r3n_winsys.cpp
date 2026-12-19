//
//  radv_r3n_winsys.cpp — Implementation of Mesa RADV Vulkan winsys adapter.
//
#include "radv_r3n_winsys.h"
#include <limits.h>
#include <new>
#include <string.h>

namespace rdna3 {

namespace {

constexpr uint64_t kRebarReserveBytes = 64ull * kMiB;

bool align_up_page(uint64_t size, uint64_t *aligned_out) {
    if (size == 0 || size > kRadvMaxBoSizeBytes) return false;
    if (size > UINT64_MAX - (kRadvPageSize - 1ull)) return false;
    const uint64_t aligned = (size + (kRadvPageSize - 1ull)) & ~(kRadvPageSize - 1ull);
    if (aligned == 0 || aligned > kRadvMaxBoSizeBytes) return false;
    if (aligned_out) *aligned_out = aligned;
    return true;
}

bool va_range_valid(uint64_t va, uint64_t size) {
    if (va == 0 || size == 0) return false;
    if ((va & (kRadvPageSize - 1ull)) != 0) return false;
    if (va > UINT64_MAX - size) return false;
    return true;
}

bool ib_descriptor_valid(const r3n_cs_ib &ib) {
    if (ib.gpu_va == 0 || (ib.gpu_va & 3ull) != 0) return false;
    if (ib.size_dwords == 0) return false;
    if (ib.ip_type > kRadvIpTypeMax) return false;
    const uint64_t ib_bytes = static_cast<uint64_t>(ib.size_dwords) * 4ull;
    if (ib.gpu_va > UINT64_MAX - ib_bytes) return false;
    return true;
}

} // namespace

RadvR3nWinsys::RadvR3nWinsys(R3nUserClient *client, bool n48nTransport)
    : client_(client), n48n_transport_(n48nTransport) {}

RadvR3nWinsys::~RadvR3nWinsys() {
    release_all_tracked_bos();
    share_close();
}

void RadvR3nWinsys::release_all_tracked_bos() {
    for (auto &kv : tracked_bos_) {
        const TrackedBo &entry = kv.second;
        if (initialized_ && client_) {
            if (entry.mapped && entry.va != 0) {
                r3n_gem_va va_in = {};
                va_in.handle = entry.handle;
                va_in.op     = R3N_VA_OP_UNMAP;
                client_->gem_va(va_in);
                stats_.va_unmaps++;
            }
            if (entry.handle != 0) {
                client_->bo_free(entry.handle);
            }
        }
        delete entry.bo;
        stats_.bo_frees++;
    }
    tracked_bos_.clear();
    stats_.bo_active = 0;
}

bool RadvR3nWinsys::has_va_overlap(uint64_t va, uint64_t size) const {
    if (!va_range_valid(va, size)) return true;
    const uint64_t end = va + size;
    for (const auto &kv : tracked_bos_) {
        const TrackedBo &e = kv.second;
        if (!e.mapped || e.va == 0 || e.size == 0) continue;
        const uint64_t e_end = e.va + e.size;
        if (va < e_end && e.va < end) return true;
    }
    return false;
}

bool RadvR3nWinsys::init() {
    if (!client_) return false;
    if (initialized_) return true;

    uint32_t out[4] = {};
    if (!client_->hello(R3N_ABI_VERSION, 0, out)) return false;

    r3n_info info = {};
    if (!client_->query_info(info)) return false;

    RadvGpuInfo next_info = {};
    next_info.pci_id             = ((info.chip_id & 0xFFFFu) << 16) | (info.chip_rev & 0xFFFFu);
    next_info.chip_class         = info.ip_version_major; // 11 (GFX11)
    next_info.family             = info.family;           // CHIP_PHOENIX
    next_info.num_cu             = info.cu_count;         // 12
    next_info.max_waves_per_cu   = 32;
    next_info.vram_size_bytes    = info.vram_size_bytes;
    next_info.gtt_size_bytes     = info.gtt_size_bytes;
    next_info.has_dedicated_vram = false;                 // APU
    next_info.has_rebar          =
        (info.vram_size_bytes > kRebarReserveBytes) &&
        (info.vram_visible_bytes >= info.vram_size_bytes - kRebarReserveBytes);

    gpu_info_ = next_info;
    initialized_ = true;
    return true;
}

RadvBo *RadvR3nWinsys::alloc_bo(uint64_t size, uint32_t domain, uint64_t gpu_va) {
    if (!initialized_ || !client_) {
        stats_.bo_allocs_failed++;
        return nullptr;
    }

    uint64_t aligned_size = 0;
    if (!align_up_page(size, &aligned_size)) {
        stats_.bo_allocs_failed++;
        return nullptr;
    }
    if (domain == 0 || (domain & ~kRadvValidDomains) != 0) {
        stats_.bo_allocs_failed++;
        return nullptr;
    }
    if (tracked_bos_.size() >= R3N_MAX_BOS) {
        stats_.bo_allocs_failed++;
        return nullptr;
    }
    if (gpu_va != 0) {
        if (!va_range_valid(gpu_va, aligned_size)) {
            stats_.bo_allocs_failed++;
            return nullptr;
        }
        if (has_va_overlap(gpu_va, aligned_size)) {
            stats_.va_overlap_rejects++;
            stats_.bo_allocs_failed++;
            return nullptr;
        }
    }

    r3n_gem_create_in in = {};
    in.size_bytes      = aligned_size;
    in.alignment_bytes = kRadvPageSize;
    in.domain          = domain;

    uint32_t handle = 0;
    uint64_t allocated_size = 0;
    if (!client_->bo_create(in, handle, allocated_size) || handle == 0 ||
        allocated_size < aligned_size || allocated_size > kRadvMaxBoSizeBytes) {
        if (handle != 0) client_->bo_free(handle);
        stats_.bo_allocs_failed++;
        return nullptr;
    }

    // Re-check VA range and overlap with the actual kernel-allocated size before mapping.
    bool mapped = false;
    if (gpu_va != 0) {
        if (!va_range_valid(gpu_va, allocated_size) || has_va_overlap(gpu_va, allocated_size)) {
            client_->bo_free(handle);
            stats_.va_overlap_rejects++;
            stats_.bo_allocs_failed++;
            return nullptr;
        }
        r3n_gem_va va_in = {};
        va_in.handle    = handle;
        va_in.op        = R3N_VA_OP_MAP;
        va_in.flags     = R3N_VM_PAGE_READABLE | R3N_VM_PAGE_WRITEABLE;
        va_in.gpu_va    = gpu_va;
        va_in.map_size  = allocated_size;
        if (!client_->gem_va(va_in)) {
            client_->bo_free(handle);
            stats_.bo_allocs_failed++;
            return nullptr;
        }
        mapped = true;
    }

    RadvBo *bo = new (std::nothrow) RadvBo();
    if (!bo) {
        if (mapped) {
            r3n_gem_va va_in = {};
            va_in.handle = handle;
            va_in.op     = R3N_VA_OP_UNMAP;
            client_->gem_va(va_in);
        }
        client_->bo_free(handle);
        stats_.bo_allocs_failed++;
        return nullptr;
    }
    bo->handle  = handle;
    bo->size    = allocated_size;
    bo->va      = gpu_va;
    bo->cpu_ptr = nullptr;

    TrackedBo tracked = {};
    tracked.bo       = bo;
    tracked.handle   = handle;
    tracked.refcount = 1u;
    tracked.va       = gpu_va;
    tracked.size     = allocated_size;
    tracked.mapped   = mapped;
    tracked_bos_.emplace(bo, tracked);

    stats_.bo_allocs_ok++;
    stats_.bo_active = tracked_bos_.size();
    if (mapped) stats_.va_maps++;
    return bo;
}

bool RadvR3nWinsys::add_bo_ref(RadvBo *bo) {
    if (!bo || !initialized_) return false;
    auto it = tracked_bos_.find(bo);
    if (it == tracked_bos_.end()) return false;
    if (it->second.refcount == 0u || it->second.refcount == UINT32_MAX) return false;
    it->second.refcount++;
    return true;
}

uint32_t RadvR3nWinsys::bo_refcount(const RadvBo *bo) const {
    if (!bo) return 0u;
    auto it = tracked_bos_.find(bo);
    return (it == tracked_bos_.end()) ? 0u : it->second.refcount;
}

void RadvR3nWinsys::free_bo(RadvBo *bo) {
    if (!bo || !initialized_ || !client_) return;

    auto it = tracked_bos_.find(bo);
    if (it == tracked_bos_.end()) return; // Refuse double-free or foreign pointer

    if (it->second.refcount > 1u) {
        it->second.refcount--;
        return;
    }

    const TrackedBo entry = it->second;
    tracked_bos_.erase(it);

    if (entry.mapped && entry.va != 0) {
        r3n_gem_va va_in = {};
        va_in.handle = entry.handle;
        va_in.op     = R3N_VA_OP_UNMAP;
        client_->gem_va(va_in);
        stats_.va_unmaps++;
    }

    if (entry.handle != 0) {
        client_->bo_free(entry.handle);
    }

    bo->handle  = 0;
    bo->size    = 0;
    bo->va      = 0;
    bo->cpu_ptr = nullptr;
    delete bo;

    stats_.bo_frees++;
    stats_.bo_active = tracked_bos_.size();
}

uint64_t RadvR3nWinsys::submit_ib(uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t size_dwords, uint32_t ip_type) {
    r3n_cs_ib ib = {};
    ib.gpu_va      = ib_gpu_va;
    ib.size_dwords = size_dwords;
    ib.ip_type     = ip_type;
    return submit_cs(ctx_id, &ib, 1u, nullptr, 0u);
}

uint64_t RadvR3nWinsys::submit_cs(uint32_t ctx_id, const r3n_cs_ib *ibs, uint32_t num_ibs,
                                  const RadvBo *const *bo_list, uint32_t num_bos) {
    if (!initialized_ || !client_ || ctx_id == 0) {
        stats_.cs_submits_failed++;
        return 0;
    }
    if (!ibs || num_ibs == 0 || num_ibs > R3N_MAX_IBS) {
        stats_.cs_submits_failed++;
        return 0;
    }
    if (num_bos > R3N_MAX_BOS || (num_bos > 0 && !bo_list)) {
        stats_.cs_submits_failed++;
        return 0;
    }

    // Validate every referenced BO belongs to this winsys and is still live.
    for (uint32_t i = 0; i < num_bos; ++i) {
        const RadvBo *b = bo_list[i];
        if (!b) {
            stats_.cs_submits_failed++;
            return 0;
        }
        auto it = tracked_bos_.find(b);
        if (it == tracked_bos_.end() || it->second.refcount == 0u || it->second.handle == 0u) {
            stats_.cs_submits_failed++;
            return 0;
        }
    }

    r3n_cs_in cs = {};
    cs.ctx_id  = ctx_id;
    cs.num_ibs = num_ibs;
    for (uint32_t i = 0; i < num_ibs; ++i) {
        if (!ib_descriptor_valid(ibs[i])) {
            stats_.cs_submits_failed++;
            return 0;
        }
        cs.ibs[i] = ibs[i];
    }

    uint64_t seqno = 0;
    if (!client_->submit_cs(cs, seqno) || seqno == 0) {
        stats_.cs_submits_failed++;
        return 0;
    }

    stats_.cs_submits_ok++;
    if (seqno > stats_.last_submitted_seqno) stats_.last_submitted_seqno = seqno;

    // A real N48N submit is a ticket the selector-23 ARM can name; the kernel re-checks that THIS connection made
    // it, so recording it here is not authority. A simulated (non-N48N) submit is not recorded at all.
    if (n48n_transport_) phx::share::noteSubmit(seqno, 0);
    return seqno;
}

bool RadvR3nWinsys::wait_fence(uint64_t fence_seqno, uint64_t timeout_ns) {
    if (!initialized_ || !client_) {
        stats_.fence_wait_errors++;
        return false;
    }
    if (fence_seqno == 0) {
        stats_.fence_waits_ok++;
        return true;
    }
    bool retired = false;
    if (!client_->wait_seq(fence_seqno, timeout_ns, retired)) {
        stats_.fence_wait_errors++;
        return false;
    }
    if (!retired) {
        stats_.fence_wait_timeouts++;
        return false;
    }
    stats_.fence_waits_ok++;
    if (fence_seqno > stats_.last_retired_seqno) stats_.last_retired_seqno = fence_seqno;
    return true;
}

// ---- selector 23 -----------------------------------------------------------------------------------------------

bool RadvR3nWinsys::share_open(phx::share::Transport *transport) {
    if (share_.isOpen()) {
        // Ownership rule: callers pass a heap-allocated transport expecting share_open to own it.
        // If already open, release the unused extra transport cleanly instead of leaking it.
        delete transport;
        return share_.capable();
    }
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
    if (!s.valid() || !share_available()) return false;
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
