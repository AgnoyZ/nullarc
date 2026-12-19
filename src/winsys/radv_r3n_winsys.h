//
//  radv_r3n_winsys.h — Mesa RADV Vulkan winsys adapter for R3N UserClient.
//  Bridges Mesa RADV Vulkan driver interface to the freestanding R3N transport.
//
//  The surface-share facade (selector 23) is separate from the R3N BO/VM transport on purpose: a Shared Bo is an
//  N48N Bo over one authorized IOSurface plane, and it is only ever released through selector 23. When the service
//  or the capability is absent the facade reports "not available" and the caller keeps the existing path.
//
#pragma once
#include "../uapi/r3n_user_client.h"
#include "../uapi/phx_surf_share_client.h"
#include <stddef.h>
#include <stdint.h>
#include <unordered_map>

namespace rdna3 {

constexpr uint64_t kRadvPageSize       = 4096ull;
constexpr uint64_t kRadvMaxBoSizeBytes = (1ull << 36); // 64 GiB sanity cap (well below 64-bit wrap)
constexpr uint32_t kRadvIpTypeMax      = 2u;           // 0 = GFX, 1 = Compute, 2 = SDMA
constexpr uint32_t kRadvValidDomains   = R3N_GEM_DOMAIN_CPU | R3N_GEM_DOMAIN_GTT | R3N_GEM_DOMAIN_VRAM;

struct RadvGpuInfo {
    uint32_t pci_id;
    uint32_t chip_class;       // GFX11 (11)
    uint32_t family;           // CHIP_PHOENIX
    uint32_t num_cu;           // 12
    uint32_t max_waves_per_cu; // 32
    uint64_t vram_size_bytes;
    uint64_t gtt_size_bytes;
    bool     has_dedicated_vram; // false for APU
    bool     has_rebar;
};

struct RadvBo {
    uint32_t handle;
    uint64_t size;
    uint64_t va;
    void    *cpu_ptr;
};

struct RadvWinsysStats {
    uint64_t bo_allocs_ok          = 0;
    uint64_t bo_allocs_failed      = 0;
    uint64_t bo_frees              = 0;
    uint64_t bo_active             = 0;
    uint64_t va_maps               = 0;
    uint64_t va_unmaps             = 0;
    uint64_t va_overlap_rejects    = 0;
    uint64_t cs_submits_ok         = 0;
    uint64_t cs_submits_failed     = 0;
    uint64_t fence_waits_ok        = 0;
    uint64_t fence_wait_timeouts   = 0;
    uint64_t fence_wait_errors     = 0;
    uint64_t last_submitted_seqno  = 0;
    uint64_t last_retired_seqno    = 0;
};

// One plane of one IOSurface as this client sees it through selector 23. `bo` is an N48N Shared Bo: it is mapped
// by the core like any Bo but only `share_release` can free it.
struct RadvSharedSurface {
    uint32_t surfaceID = 0;
    uint32_t plane = 0;
    uint64_t cookie = 0;          // exporter only; the importer receives it out of band
    uint32_t bo = 0;
    uint32_t perm = 0;
    phx::share::Layout layout{};
    bool valid() const { return bo != 0; }
};

class RadvR3nWinsys {
public:
    // `n48nTransport` says whether `client_` really is this process's 'N48N' connection. Only then is a returned
    // seqno recorded as an armable ticket (phx::share::noteSubmit). The R3N harness is not N48N, so it leaves this
    // false: a simulated sequence must never look like a kernel ticket, and the kernel would refuse it anyway.
    explicit RadvR3nWinsys(R3nUserClient *client, bool n48nTransport = false);
    ~RadvR3nWinsys();

    RadvR3nWinsys(const RadvR3nWinsys &) = delete;
    RadvR3nWinsys &operator=(const RadvR3nWinsys &) = delete;

    bool init();
    bool is_initialized() const { return initialized_; }
    const RadvGpuInfo &get_gpu_info() const { return gpu_info_; }
    const RadvWinsysStats &get_stats() const { return stats_; }

    RadvBo *alloc_bo(uint64_t size, uint32_t domain, uint64_t gpu_va);
    bool add_bo_ref(RadvBo *bo);
    uint32_t bo_refcount(const RadvBo *bo) const;
    void free_bo(RadvBo *bo);

    uint64_t submit_ib(uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t size_dwords, uint32_t ip_type);
    uint64_t submit_cs(uint32_t ctx_id, const r3n_cs_ib *ibs, uint32_t num_ibs,
                       const RadvBo *const *bo_list = nullptr, uint32_t num_bos = 0);
    bool wait_fence(uint64_t fence_seqno, uint64_t timeout_ns);

    // ---- selector 23 (opt-in) -----------------------------------------------------------------------------------
    // Opens the shared-surface client. `transport` is taken over by the client; null means the real IOKit one.
    // False = no service/no capability (gate off or an older kext): callers must keep the old path.
    bool share_open(phx::share::Transport *transport = nullptr);
    void share_close();
    bool share_available() const { return share_.isOpen() && share_.capable(); }
    // The process's registered sender-side connection (null before share_open). Other in-process clients that only
    // arm (the Metal plugin) must use THIS one; see phx::share::adoptProcessClient.
    static phx::share::Client *processShareClient();

    // perm is PHXN_SS_PERM_READ|WRITE. Both fill `out` completely or return false with `out` untouched.
    bool share_export(uint32_t surfaceID, uint32_t plane, const phx::share::Layout &layout, uint32_t perm,
                      RadvSharedSurface *out);
    bool share_import(uint32_t surfaceID, uint32_t plane, uint64_t cookie, uint32_t perm, RadvSharedSurface *out);
    bool share_release(RadvSharedSurface &s);

    // Arms a produced version against `seq` — a real submit ticket from this process's N48N connection. seq == 0
    // means "the newest recorded submit". Returns false when the kernel refuses (no ticket, wrong connection,
    // wrong VMID, backing not mapped, gate off).
    bool share_arm(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint64_t *seqOut, uint32_t *stateOut);
    bool share_ready(uint32_t surfaceID, uint32_t plane, uint64_t seq, uint32_t *stateOut);
    // The producer states that THIS version's frame was the one composited.
    bool share_composite(uint32_t surfaceID, uint32_t plane, uint64_t seq);
    bool share_cancel(uint32_t surfaceID, uint32_t plane, uint64_t seq);

    int32_t share_status() const { return share_.kernelStatus(); }

private:
    struct TrackedBo {
        RadvBo  *bo;
        uint32_t handle;
        uint32_t refcount;
        uint64_t va;
        uint64_t size;
        bool     mapped;
    };

    bool has_va_overlap(uint64_t va, uint64_t size) const;
    void release_all_tracked_bos();

    R3nUserClient *client_ { nullptr };
    RadvGpuInfo    gpu_info_ = {};
    RadvWinsysStats stats_ = {};
    bool           initialized_ { false };
    bool           n48n_transport_ { false };
    phx::share::Client share_;
    std::unordered_map<const RadvBo *, TrackedBo> tracked_bos_;
};

} // namespace rdna3
