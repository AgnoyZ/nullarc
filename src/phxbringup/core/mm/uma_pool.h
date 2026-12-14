// SPDX-License-Identifier: MIT
// uma_pool.h — the high-UMA carve-out pool as a device-level object (port of PhxBringup::umaAlloc / umaFree /
// umaQuarantine / umaQueryHiPool / zeroUmaRange / ensureUmaAdmittedLocked / probeUmaReadOnly onto os_iface).
//
// The allocator itself is NOT rewritten: ../../PhxUmaPool.h (phx::uma::HighUmaAllocator, 495 lines, verified by
// tools/build34_uma_boot_map.c and the live 3776 MiB pool) is included in place and wrapped. This class adds what
// the pinned kext did around it, through os_iface instead of IOKit:
//   * umaLock (rank Uma) serialising every allocator call, taken under gpuLock and the client lock, never reversed;
//   * zeroUmaRange(): a WC_ALIAS window over the new allocation, bzero, then a MANDATORY PHX_OS_CACHE_WB_INV before
//     the window closes (the live fix: the high-UMA PTE is SYSTEM=0/SNOOPED=0, so a dirty CPU line left behind is
//     evicted over the GPU's data later);
//   * umaFree(): a bounded wait (<= 2000 x 1 ms, lock NOT held) for gpuRetired() >= lastSeq, then quarantine on
//     timeout — a slot is never given back while the GPU may still DMA into it.
#pragma once

#include "../../PhxUmaPool.h"
#include "../os_iface.h"
#include "../phx_err.h"

namespace phx {
namespace mm {

// The GPU-side view the pool needs to wait on (what gpuReady()/gpuRetired() were on PhxBringup). The sched
// implements it; both must be lock-free readers (safe under umaLock).
class RetireSource {
public:
    virtual ~RetireSource() {}
    virtual bool     gpuReady() const = 0;
    virtual uint64_t gpuRetired() const = 0;
};

// The shell's verifyUmaAliasReadOnly(): the BAR0-vs-phx-fb-phys alias check needs BAR0's kernel VA, which the pool
// does not own. The pool calls this on demand when a probe found aliasMatched == false (a black boot screen before
// desktop scanout is the usual reason), exactly as the pinned ensureUmaAdmittedLocked calls verifyUmaAliasReadOnly
// again before refusing admission. It returns true and the three sample counts when the alias now matches.
class AliasVerifier {
public:
    virtual ~AliasVerifier() {}
    virtual bool verifyAlias(uint32_t *same, uint32_t *total, uint32_t *nonZero) = 0;
};

struct UmaCounters {
    int64_t allocs = 0, frees = 0, faults = 0, fallbacks = 0, bytesLive = 0;
};

// The fixed framebuffer facts the live kext read from its IOPCIFamily provider (phx-fb-phys, phx-fb-mc-base,
// phx-fb-size, phx-fb-aper-len) before any MMIO: the shell supplies them, the pool validates them.
struct FbGeometry {
    uint64_t physBase;    // phx-fb-phys: the CPU physical address of VRAM (what BAR0 and the carve-out alias)
    uint64_t mcBase;      // phx-fb-mc-base: the GPU's own address for the same bytes (0x8000000000 on Phoenix)
    uint64_t fbBytes;     // phx-fb-size: the whole framebuffer (16 MiB aligned)
    uint64_t bar0Bytes;   // phx-fb-aper-len: BAR0 (256 MiB)
    bool     aliasMatched;   // the shell's verifyUmaAliasReadOnly() result (BAR0 and phx-fb-phys alias the same bytes)
    uint32_t aliasSame = 0, aliasTotal = 0, aliasNonZero = 0;   // its sample counts, for phx-uma-alias-*
};

// The S4 mirror (s4_save_restore.h) hooks the pool's alloc / free / quarantine so the mirror is always current,
// the way the live staging inserted s4SlotAdd into umaAlloc. It runs under umaLock and must not block.
class UmaObserver {
public:
    virtual ~UmaObserver() {}
    virtual void onAllocated(uint32_t slot, uint64_t ownerId, uint64_t serial, uint64_t vramOffset, uint64_t bytes) = 0;
    virtual void onFreed   (uint32_t slot, uint64_t ownerId, uint64_t serial) = 0;   // a release that passed its wait
    // A free that arrived while suspended: it is released after the hold (the slot stays the pool's meanwhile)
    virtual void onFreeDeferred(uint32_t slot, uint64_t ownerId, uint64_t serial) = 0;
};

class UmaPool {
public:
    static constexpr uint32_t kMaxAllocs = phx::uma::HighUmaAllocator::kMaxAllocs;
    static constexpr int      kWaitSleeps = 2000;   // umaFree's bounded wait, 1 ms each, as the live kext

    // Creates umaLock. `retire` and `os` must outlive the pool.
    Status init(phx_os_ctx *os, RetireSource *retire);
    void   destroy();
    // Re-points the retire source after init (the provider wires its GPU half up after the pool): set before any
    // client is admitted; the pointer is read lock-free, so the caller publishes it before the first free.
    void   setRetireSource(RetireSource *retire) { retire_ = retire; }

    // The read-only probe, probeUmaReadOnly() step for step: geometry, IP discovery (MMIO-indexed VRAM read for
    // the TMR signature), the window plan, and the host-exclusion classification of the pilot and full windows
    // against the boot-args EFI map (phx_os_bootargs_efi_map). The BAR0/FB-alias check is the shell's (it owns
    // BAR0's kernel VA) and arrives through FbGeometry::aliasMatched. Publishes nothing itself.
    struct Probe {
        phx::uma::Geometry geometry{};
        phx::uma::DiscoveryProbe discovery{};
        phx::uma::WindowPlan plan{};
        phx::uma::HostExclusionStatus pilotHostStatus = phx::uma::HostExclusionStatus::Unchecked;
        phx::uma::HostExclusionStatus fullHostStatus  = phx::uma::HostExclusionStatus::Unchecked;
        bool aliasMatched = false;
        uint32_t aliasSame = 0, aliasTotal = 0, aliasNonZero = 0;
    };
    // Returns false when the geometry is invalid (the pool then stays unadmitted: every VRAM BO is wired).
    bool probe(const FbGeometry &fb, Probe *out);

    void setObserver(UmaObserver *o) { observer_ = o; }
    // On-demand alias re-verification (the pool calls it under umaLock only when the probe says false). Set before
    // the first query/alloc; the pointer is published once at init time.
    void setAliasVerifier(AliasVerifier *v) { aliasVerifier_ = v; }
    // While an S4 hold lasts no slot is given out (s4_sleep: umaAlloc refuses while suspended).
    void setSuspended(bool s) { suspended_ = s; }
    bool suspended() const { return suspended_; }

    // mode: 0 off, 1 pilot window, 2 full high window (= debug.phx_uma_vram).
    bool queryHiPool(uint64_t *totalOut, uint64_t *freeOut, int *activeModeOut);
    void setMode(int mode) { mode_ = mode; }
    int  mode() const { return mode_; }
    int  activeMode() const { return activeMode_; }
    // Admits the pool for `requestedMode` if not yet admitted (ensureUmaAdmittedLocked: re-admits only when the
    // pool is empty and healthy; a different mode while allocations live keeps the current one). umaLock held.
    bool ensureAdmittedLocked(int requestedMode, bool sleeping);

    // Allocates and zeroes a range. Ok and `out` filled; NoMemory when the pool is off / full / refused; Faulted
    // when the zeroing failed (the slot is then quarantined and the pool tripped, as the live kext does).
    // Takes umaLock itself; called with NO lock held (zeroUmaRange opens a WC window: not under umaLock).
    Status alloc(uint64_t ownerId, uint64_t size, uint64_t align, phx::uma::HighUmaAllocator::Allocation *out);
    // Releases the slot once the GPU has retired `lastSeq` (bounded wait, no lock held; quarantine on timeout).
    // Called with NO lock held.
    Status free(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t lastSeq);
    Status quarantine(uint64_t ownerId, uint32_t slot, uint64_t serial);
    void   tripFault();

    // Page-table encoding for the VM layer (const reads of the immutable geometry + a record: lock-free as the
    // live vmMapUma, which read umaPool under gpuLock only).
    bool pagePhysAddress(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t boOffset, uint64_t *physOut) const;
    bool encodePagePte    (uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t boOffset, bool writable, uint64_t *pteOut) const;

    // Lock-free snapshots for sysctls and the shell (phx_os_uma_*).
    phx::uma::HighUmaAllocator::Stats stats() const;     // takes umaLock
    // Caller holds umaLock (it is not recursive): the same view without taking it again.
    phx::uma::HighUmaAllocator::Stats statsLocked() const { return pool_.stats(); }
    phx::uma::Range window() const;                      // caller holds umaLock (non-recursive)
    const Probe &probeResult() const { return probe_; }
    const UmaCounters &counters() const { return counters_; }
    phx_os_mutex *lock() const { return umaLock_; }
    // The S4 fail-closed path trips the pool (no further slot, no further PTE) without touching the window.
    void failClosed() { tripFault(); }
    // The live umaQueryHiPool's numbers: capacity - used, or 0 when not admitted / faulted.
    uint64_t freeBytes() const;

private:
    uint32_t vramReadMmIndex(uint64_t pos);
    bool classifyWindows(const FbGeometry &fb, Probe *out);
    bool zeroRange(uint64_t physBase, uint64_t bytes);

    phx_os_ctx   *os_     = nullptr;
    RetireSource *retire_ = nullptr;
    phx_os_mutex *umaLock_ = nullptr;
    phx::uma::HighUmaAllocator pool_;
    Probe probe_{};
    FbGeometry fb_{};
    int   mode_ = 0;          // debug.phx_uma_vram
    int   activeMode_ = 0;
    bool  suspended_ = false;
    UmaObserver *observer_ = nullptr;
    AliasVerifier *aliasVerifier_ = nullptr;
    UmaCounters counters_{};
};

} // namespace phx::mm
} // namespace phx
