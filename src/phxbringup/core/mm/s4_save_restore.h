// SPDX-License-Identifier: MIT
// s4_save_restore.h — the high-UMA half of S4 (a faithful port of origin/feature/s4-hibernation-pr20 @ 5c07dfd,
// tools/upstream34_layout/s4_sleep_uma.cpp: umaCopyRange / s4SlotAdd / s4SlotRemoveLocked / s4SlotMarkFreeing /
// umaDropBackups / umaReleaseDeferred / umaFailClosed / umaSaveUma / umaRestore / umaAbort) onto os_iface.
//
// The one structural change the blueprint makes (§2.1.2): umaFailClosed walked every VmCtx's page tables under
// gpuLock itself; here it calls the `revokeWindow(physLo, physHi)` the VM layer registers, so this file never
// sees a VmCtx and never takes gpuLock. Everything else is the live algorithm: the slot mirror indexed by the
// pool's own slot, copies made through WC windows and flushed BEFORE the mapping goes (the restore's clflush
// that the corruption zeroUmaRange() showed was missing), the orphan / freeing marks for a release that races
// the hold, the deferred releases after it, and the fail-closed path on any failure.
#pragma once

#include "../os_iface.h"
#include "../phx_err.h"
#include "uma_pool.h"

namespace phx {
namespace mm {

static constexpr uint64_t kS4UmaChunkBytes = 2ull << 20;   // umaCopyRange's piece size: one WC window at a time
static constexpr int      kS4UmaCapMbDefault = 2048;       // debug.phx_s4_uma_cap_mb: 0 = no cap

struct S4Counters {
    int64_t savedBos = 0, savedBytes = 0, restoredBos = 0, fails = 0;
};

class S4SaveRestore : public UmaObserver {
public:
    typedef void (*RevokeWindowFn)(void *user, uint64_t physLo, uint64_t physHi);

    // `pool` and `retire` outlive this. `revoke` is the VM layer's fail-closed hook (clears every PTE into
    // [physLo, physHi) and flushes the TLB); it takes gpuLock itself, and this class never holds umaLock across it.
    Status init(phx_os_ctx *os, UmaPool *pool, RevokeWindowFn revoke, void *revokeUser);
    void   destroy();     // from stop(): drops every copy, releases the deferred frees
    // UmaObserver (under umaLock, never blocking): the mirror follows the pool's own alloc / free.
    void onAllocated(uint32_t slot, uint64_t ownerId, uint64_t serial, uint64_t vramOffset, uint64_t bytes) override {
        slotAdd(slot, ownerId, serial, vramOffset, bytes);
    }
    void onFreed(uint32_t slot, uint64_t ownerId, uint64_t serial) override { slotRemove(ownerId, slot, serial); }
    void onFreeDeferred(uint32_t slot, uint64_t ownerId, uint64_t serial) override {
        if (slot < kMaxSlots) {
            Slot &e = slots_[slot];
            if (e.ownerId == ownerId && e.serial == serial) e.freeing = true;
        }
    }

    // setPowerState(0) once the GPU is drained and held. The hold starts first: while `suspended` the pool
    // refuses new allocations (UmaPool::alloc checks suspended()) and a free is marked, not done.
    Status save  ();
    // The gfx re-adoption before the hold ends: every saved range goes back into the carve-out, flushed out of
    // the CPU caches. On any failure the pool fails closed. Either way every copy is released afterwards.
    Status restore();
    // debug.phx_s4_abort: the wake found the GPU still up, the power was never lost. Nothing is restored.
    Status abort ();
    // What a failed save or restore comes to: the pool is tripped and every PTE into the window is revoked.
    Status failClosed();

    bool suspended() const { return suspended_; }
    void setCapMb(int mb) { capMb_ = mb; }
    int  capMb() const { return capMb_; }
    const S4Counters &counters() const { return counters_; }
    uint32_t heldSlots() const { return held_; }
    // The mirror's live entries (for the shell's properties / tests): count of entries naming a live allocation
    // or holding a copy, and the bytes of the copies held.
    void mirrorStats(uint32_t *entries, uint64_t *heldBytes) const;

    static constexpr uint32_t kMaxSlots = phx::uma::HighUmaAllocator::kMaxAllocs;   // = kS4UmaMaxSlots

private:
    struct Slot {
        uint64_t ownerId = 0, serial = 0, offset = 0, bytes = 0;
        uint32_t slot = 0;
        phx_os_mem *copy = nullptr;   // the system-memory backup (SYS_PAGES), held across the sleep
        bool freeing = false;         // umaFree() while suspended: release it after the hold
        bool orphan  = false;         // the pool gave the slot up while a copy of it was held
    };
    Status copyRange(uint64_t carveOffset, uint64_t bytes, uint8_t *buffer, bool toBuffer);
    bool   slotAdd   (uint32_t slot, uint64_t ownerId, uint64_t serial, uint64_t offset, uint64_t bytes);
    void   slotRemove(uint64_t ownerId, uint32_t slot, uint64_t serial);
    void   dropBackups();
    void   releaseDeferred();

    phx_os_ctx   *os_ = nullptr;
    UmaPool      *pool_ = nullptr;
    RevokeWindowFn revoke_ = nullptr;
    void         *revokeUser_ = nullptr;
    Slot          slots_[kMaxSlots];
    bool          suspended_ = false;
    uint32_t      held_ = 0;
    int           capMb_ = kS4UmaCapMbDefault;
    S4Counters    counters_{};
};

} // namespace phx::mm
} // namespace phx
