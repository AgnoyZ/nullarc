// SPDX-License-Identifier: MIT
// harness.h — the shared SimDev of the core/mm tests: a fake GPU retire source + mapper, a high-UMA carve-out
// with a geometry the pinned validators accept, a WiredBudget and the S4 mirror, all over an os_iface_sim context.
//
// Userspace-only (ASan/UBSan/TSan, libc++ allowed): tests may use std::, core/ may not. The OS-contract layer's
// own test uses only the lower half, os_sim_harness.h (CHECK / CHECK_EQ and the basic sim context).
#pragma once
#include "os_sim_harness.h"

#include "phx_mm.h"
#include "mm/wired_budget.h"
#include "mm/uma_pool.h"
#include "mm/s4_save_restore.h"

namespace phx {
namespace test {

// ---- the fake GPU ----------------------------------------------------------------------------------------
// ready / retired are plain atomics the tests move by hand (deterministic: no threads, no timers).
class FakeGpu : public mm::GpuMapper, public mm::RetireSource {
public:
    bool     ready = true;
    uint64_t retired = 0;
    // what the fake PTE tables say: va -> {phys, bytes}
    struct Pte { uint64_t phys; uint64_t bytes; };
    std::vector<std::pair<uint64_t, Pte>> ptes;
    std::vector<std::pair<uint64_t, uint64_t>> unmapped;   // va, bytes of every unmap
    std::vector<std::pair<uint64_t, uint64_t>> revoked;    // fail-closed revocations (lo, hi)
    bool failNextMap = false;
    uint32_t vmidSeen = 0;

    bool gpuReady() const override { return ready; }
    uint64_t gpuRetired() const override { return retired; }
    bool gpuBusy(uint64_t seq) const override { return ready && seq != 0 && retired < seq; }
    bool mapSys(uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size) override {
        if (failNextMap) { failNextMap = false; return false; }
        vmidSeen = vmid;
        struct phx_os_mem_info info;
        if (phx_os_mem_info(ctx, mem, off, &info) != 0) return false;
        ptes.push_back({va, Pte{info.phys, size}});
        return true;
    }
    bool mapUma(uint32_t vmid, uint64_t va, uint64_t ownerId, uint32_t slot, uint64_t serial,
                uint64_t off, uint64_t size, bool) override {
        if (failNextMap) { failNextMap = false; return false; }
        vmidSeen = vmid;
        uint64_t phys = 0;
        if (!pool || !pool->pagePhysAddress(ownerId, slot, serial, off, &phys)) return false;
        ptes.push_back({va, Pte{phys, size}});
        return true;
    }
    bool unmap(uint32_t, uint64_t va, uint64_t size) override { unmapped.push_back({va, size}); return true; }
    phx_os_ctx *ctx = nullptr;
    mm::UmaPool *pool = nullptr;
    // the fail-closed hook the VM layer registers: clear every PTE into [lo, hi)
    static void revoke(void *user, uint64_t lo, uint64_t hi) {
        FakeGpu *g = static_cast<FakeGpu *>(user);
        g->revoked.push_back({lo, hi});
        std::vector<std::pair<uint64_t, Pte>> keep;
        for (auto &p : g->ptes) if (p.second.phys < lo || p.second.phys >= hi) keep.push_back(p);
        g->ptes.swap(keep);
    }
};

// ---- the device: ctx + carve-out + pool + budget + S4 ---------------------------------------------------------
struct SimDev {
    // A geometry the pinned validators accept: mcBase 0x8000000000, fbBytes 4 GiB + 256 MiB (16 MiB aligned),
    // BAR0 256 MiB. The pilot window is the first 64 MiB above BAR0 (offset 256 MiB): that is what the carve-out
    // models in host memory (64 MiB). fbPhys is placed so the carve-out's physical range is a plain number.
    static constexpr uint64_t kMcBase    = 0x8000000000ull;
    static constexpr uint64_t kFbPhys    = 0x40000000ull;        // 1 GiB: fbPhys + 256 MiB = 1.25 GiB carve base
    static constexpr uint64_t kBar0      = 256ull << 20;
    static constexpr uint64_t kFbBytes   = 4ull << 30;           // 4 GiB (> BAR0, 16 MiB aligned)
    static constexpr uint64_t kPilotOff  = kBar0;                // planHighUmaWindows: pilot = BAR0 .. +64 MiB
    static constexpr uint64_t kPilotBytes = 64ull << 20;

    phx_os_ctx        *os = nullptr;
    FakeGpu            gpu;
    mm::WiredBudget    budget;
    mm::UmaPool        pool;
    mm::S4SaveRestore  s4;
    bool               withS4 = false;
    uint32_t           leakedObjects = 0; uint64_t leakedBytes = 0;

    // dirtyCache: the 64-byte dirty-line model (the zeroUmaRange / S4-restore bug class); fullUma: mode 2 window
    explicit SimDev(bool dirtyCache = false, bool withS4_ = false) : withS4(withS4_) {
        struct phx_os_pci_info info{};
        info.vendor = 0x1002; info.device = 0x1900;
        info.bar0_phys = kFbPhys; info.bar0_len = kBar0; info.bar2_len = 4096; info.bar5_len = 256ull << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.dirty_cache = dirtyCache ? 1 : 0; cfg.strict_lock_order = 1; cfg.log_to_stderr = 0;
        cfg.mmio_dwords = 1u << 22;    // 16 MiB of dwords: covers kRegIpDiscoveryVersion (0x16a00)
        phx_os_sim_configure(os, &cfg);
        // the carve-out: exactly the pilot window's physical range
        phx_os_sim_carveout_set(os, kFbPhys + kPilotOff, kPilotBytes);
        // IP discovery: RCC memsize = fbBytes in MiB, the TMR signature at fbBytes - 64 KiB. The sim's FakeMMIO is
        // only 256 KiB, so the discovery read goes through an mmio hook on kRegMmData that answers the signature.
        installDiscoveryFakes();
        gpu.ctx = os; gpu.pool = &pool;
        CHECK(pool.init(os, &gpu) == Status::Ok);
        gpu.pool = &pool;
        budget.init(os);
        mm::UmaPool::Probe probe{};
        mm::FbGeometry fb{kFbPhys, kMcBase, kFbBytes, kBar0, /*aliasMatched*/ true};
        const bool ok = pool.probe(fb, &probe);
        CHECK(ok);
        CHECK(probe.plan.valid);
        // the EFI map: the whole pilot window is EFI reserved (type 0, no runtime bit) => ReservedTypeOnly
        installReservedEfiMap(kFbPhys + kPilotOff, kPilotBytes);
        mm::UmaPool::Probe probe2{};
        CHECK(pool.probe(fb, &probe2));
        CHECK(probe2.pilotHostStatus == uma::HostExclusionStatus::ReservedTypeOnly);
        // the full high window reaches to the top of the 4 GiB FB, far beyond the modelled carve-out: it is
        // correctly Incomplete here (test_uma_pool covers the classification in both directions)
        CHECK(probe2.fullHostStatus == uma::HostExclusionStatus::Incomplete);
        if (withS4) CHECK(s4.init(os, &pool, &FakeGpu::revoke, &gpu) == Status::Ok);
    }
    ~SimDev() {
        if (withS4) s4.destroy();
        pool.destroy();
        phx_os_sim_leaks(os, &leakedObjects, &leakedBytes);
        if (leakedObjects) fprintf(stderr, "SimDev: %u leaked objects (%llu bytes)\n", leakedObjects, (unsigned long long)leakedBytes);
        phx_os_ctx_destroy(os);
    }
    // assert-and-die helper for tests: the ctx must end at 0/0
    void expectNoLeaks() const { CHECK_EQ(leakedObjects, 0u); CHECK_EQ(leakedBytes, 0ull); }

    // RCC memsize register + the TMR signature read through the MMIO index/data pair
    struct HookState { SimDev *self; uint32_t idxLo; uint32_t idxHi; };
    void installDiscoveryFakes() {
        static HookState hs;
        hs = HookState{this, 0, 0};
        phx_os_mmio_write(os, uma::kRegRccConfigMemsize, static_cast<uint32_t>(kFbBytes >> 20));   // 4096 MiB
        phx_os_mmio_write(os, uma::kRegIpDiscoveryVersion, 1);
        // MMIO-indexed VRAM read (vramReadMmIndex): index (0) takes (uint32)pos | 0x80000000, indexHi (6) takes
        // pos >> 31, and data (1) answers. The address is rebuilt when data is read, after both are written.
        phx_os_sim_mmio_hook(os, uma::kRegMmIndex, nullptr, [](void *u, uint32_t v) { static_cast<HookState *>(u)->idxLo = v; }, &hs);
        phx_os_sim_mmio_hook(os, uma::kRegMmIndexHi, nullptr, [](void *u, uint32_t v) { static_cast<HookState *>(u)->idxHi = v; }, &hs);
        phx_os_sim_mmio_hook(os, uma::kRegMmData, [](void *u) -> uint32_t {
            HookState *h = static_cast<HookState *>(u);
            // the index register's bit 31 is the "address valid" flag; the address is {idxHi:idxLo[30:0]} plus
            // bit 31 of pos, which vramReadMmIndex folded into idxHi (pos >> 31)
            const uint64_t pos = (static_cast<uint64_t>(h->idxHi) << 31) | (h->idxLo & 0x7FFFFFFFu);
            h->self->lastMmIndex = pos;
            return pos == h->self->kFbBytes - uma::kDiscoveryTmrOffset ? uma::kDiscoverySignature : 0; }, nullptr, &hs);
    }
    uint64_t lastMmIndex = 0;

    // A boot-args style EFI map in which [base, base+bytes) is covered by reserved (type 0, no runtime) descriptors
    // of 128 MiB each, interleaved with conventional memory elsewhere, plus the map's own physical address.
    void installReservedEfiMap(uint64_t base, uint64_t bytes) {
        std::vector<phx_os_efi_desc> d;
        const uint64_t kMapPhys = 0x7FFE0000ull;
        auto push = [&](uint64_t phys, uint64_t pages, uint32_t type, uint64_t attrs) {
            phx_os_efi_desc e{}; e.physical = phys; e.pages = pages; e.type = type; e.attributes = attrs; e.map_physical = kMapPhys;
            d.push_back(e);
        };
        push(0x0, 0x9FC00 / 4096, 7, 0);                       // below 1 MiB: reserved conventional
        push(0x100000, (kFbPhys - 0x100000) / 4096, 2, 0);     // conventional up to fbPhys
        for (uint64_t o = 0; o < bytes; o += 128ull << 20) {
            const uint64_t n = bytes - o < (128ull << 20) ? bytes - o : (128ull << 20);
            push(base + o, n / 4096, 0, 0);                    // reserved: the carve-out
        }
        phx_os_sim_set_efi_map(os, d.data(), static_cast<uint32_t>(d.size()));
    }

    // A client table on this device (vmid 1, owner 7). The caller deletes it (and must closeAll first).
    mm::BoTable *newTable(const mm::Budgets &b = mm::Budgets{}) {
        mm::BoTable *t = new mm::BoTable();
        CHECK(t->init(os, 7, &budget, &pool, &gpu, 1, b) == Status::Ok);
        return t;
    }
    static void deleteTable(mm::BoTable *t) { t->destroy(); delete t; }
};

// the carve-out as the GPU sees it (offset relative to the pilot window)
inline const uint8_t *gpuView(phx_os_ctx *os) { return phx_os_sim_carveout_gpu_view(os); }

} // namespace phx::test
} // namespace phx
