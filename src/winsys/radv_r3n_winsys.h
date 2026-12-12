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

namespace rdna3 {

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

    bool init();
    const RadvGpuInfo &get_gpu_info() const { return gpu_info_; }

    RadvBo *alloc_bo(uint64_t size, uint32_t domain, uint64_t gpu_va);
    void free_bo(RadvBo *bo);

    uint64_t submit_ib(uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t size_dwords, uint32_t ip_type);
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
    R3nUserClient *client_ { nullptr };
    RadvGpuInfo    gpu_info_ = {};
    bool           initialized_ { false };
    bool           n48n_transport_ { false };
    phx::share::Client share_;
};

} // namespace rdna3
