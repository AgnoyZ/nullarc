// SPDX-License-Identifier: MIT
// phx_mm.h — the BO lifecycle of phx_core (blueprint §2.1.2). OS-agnostic: no IOKit, no STL, fixed capacity
// everywhere, talking to the OS only through os_iface.h. Everything here compiles as a user-space test under
// ASan/UBSan/TSan and as a kernel object under -mkernel -fapple-kext -nostdinc.
//
// What moves where (from the live IOAccelPhxNativeClient and PhxBringup):
//   bos[]/maps[]/findBo/doBoCreate/doBoFree/doBoImportHost/doGemVa/ibCovered  -> BoTable (bo_table.cpp)
//   PhxBringup::umaAlloc/umaFree/umaQuarantine/zeroUmaRange/ensureUmaAdmitted  -> UmaPool (uma_pool.cpp), wrapping
//       the pinned phx::uma::HighUmaAllocator (PhxUmaPool.h, included in place, never moved)
//   gMemBytes/gMemCapMb/memCharge/memUncharge/memRefused (#17)               -> WiredBudget (wired_budget.cpp)
//   Zombie ring / reapZombies / deferZombie (#18)                             -> BoTable (bo_fence_retire.cpp)
//   umaSaveUma/umaRestore/umaAbort/umaFailClosed + S4UmaSlot (PR #20)        -> S4SaveRestore (s4_save_restore.cpp)
//
// Lock rule (the blueprint's, encoded in the ranks): BoTable::lock_ IS the former client lock (rank Client). The
// table never takes the GPU or UMA lock itself; the device services it calls (UmaPool, GpuMapper) take their own
// locks under the caller's Client lock, in the DAG's fixed order Client -> Gpu -> Uma. No blocking os call happens
// under lock_: memory is allocated before the table is locked and freed after it is unlocked (bo_table.cpp does
// the dance doBoFree() does today: clear the slot, unlock, free, relock).
#pragma once

#include "os_iface.h"
#include "phx_err.h"
#include "phx_atomic.h"
#include "mm/surface_share.h"   // SharedRef: a Bo may hold one reference to a device-wide shared surface backing

namespace phx {
namespace mm {

static constexpr uint32_t kMaxBos       = 4096;   // = PHXN_MAX_BOS; userspace handles are the indices 1..4095
static constexpr uint32_t kMaxMaps      = 4096;   // = kMaxMaps
static constexpr uint32_t kGenBits      = 12;     // 4096 generations per slot before a wrap
static constexpr uint32_t kSlotBits     = 20;
static constexpr uint32_t kUmaMaxAllocs = 2048;   // = phx::uma::HighUmaAllocator::kMaxAllocs

// ---- placement bits and domain constants: exactly the ABI 1.12 values (PhxNativeABI.h) -------------------------
// The wire values, exactly as PhxNativeABI.h defines them for RADV (NOT the Linux DRM flag bits: the kext's ABI
// has its own). phx_mm.h keeps the names the core uses; test_pinned_parity asserts they equal the ABI header's.
static constexpr uint32_t kPlacedCpuMappable     = 1u << 0;   // PHXN_PLACED_CPU_MAPPABLE
static constexpr uint32_t kPlacedHiPool          = 1u << 2;   // PHXN_PLACED_HI_POOL
static constexpr uint32_t kPlacedZeroed          = 1u << 1;   // PHXN_PLACED_ZEROED
static constexpr uint64_t kDomainGtt             = 2;         // PHX_AMDGPU_GEM_DOMAIN_GTT
static constexpr uint64_t kDomainVram            = 4;         // PHX_AMDGPU_GEM_DOMAIN_VRAM
static constexpr uint64_t kCreateCpuAccessRequired = 1ull << 0;   // PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED
static constexpr uint64_t kCreateNoCpuAccess     = 1ull << 1;   // PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS
static constexpr uint64_t kCreateCpMqdGfx9        = 1ull << 8;  // PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9
static constexpr uint64_t kCreateEncrypted        = 1ull << 10; // PHX_AMDGPU_GEM_CREATE_ENCRYPTED
static constexpr uint64_t kCreatePreemptible      = 1ull << 11; // PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE
static constexpr uint32_t kVmPageExecutable       = 1u << 3;    // PHX_AMDGPU_VM_PAGE_EXECUTABLE
static constexpr uint32_t kVmPagePrt              = 1u << 4;    // PHX_AMDGPU_VM_PAGE_PRT
static constexpr uint32_t kVaOpMap                = 1;          // PHX_AMDGPU_VA_OP_MAP
static constexpr uint32_t kVaOpUnmap              = 2;          // PHX_AMDGPU_VA_OP_UNMAP
static constexpr uint32_t kVaOpClear              = 3;          // PHX_AMDGPU_VA_OP_CLEAR
static constexpr uint32_t kVaOpReplace            = 4;          // PHX_AMDGPU_VA_OP_REPLACE

// Per-client pools reported to RADV. Defaults are the LIVE build34 values (PhxBringup.cpp L103-108); the #17
// budget module doubles them (tests/core/test_budgets.cpp uses those). E1 backs every BO with system memory, so
// these are budgets, not hardware.
struct Budgets {
    uint64_t visTotal     = 256ull << 20;
    uint64_t hiTotal      = 1536ull << 20;
    uint64_t gttCap       = 512ull << 20;
    uint64_t umaFullGttCap = 2048ull << 20;   // the GTT cap once the full high-UMA window is admitted (mode 2)
    uint64_t gttMaxBo     = 256ull << 20;
    uint64_t hostCap      = 4096ull << 20;
    uint64_t hostMaxBo    = 1024ull << 20;
    // Item 265 P2 (additive, DEFAULT FALSE so the pinned-parity path is byte-identical): when a device-local VRAM
    // request that does NOT require CPU access (no CPU_ACCESS_REQUIRED; e.g. an opaque colour image BO) overflows
    // the CPU-visible pool and the wired high pool, try the high-UMA carve-out instead of refusing. The v2 shell
    // enables it alongside the #17 pool sizes (PhxV2Tables kClient*). CPU-mappable requests are never routed here.
    bool     vramOverflowToHiUma = false;
};

// ---- generational handle: kills the "BO handle 308 twice" ABA class --------------------------------------
// Userspace keeps seeing a plain uint32 (ABI 1.12 unchanged): the handle IS the table index, 1..4095, exactly as
// the live findBo(h) indexes bos[h] and doBoCreate's `h = 1; while (bos[h].md) h++` hands it out. Inside, a
// handle is {slot:20, gen:12}: the kernel keeps a generation per slot, and a kernel-side holder of a BoHandle
// (a Map entry, a zombie, a pending fence) that names a slot whose Bo was already released resolves to nothing
// instead of to whatever now lives there. A userspace handle carries only the slot, so for it the slot's state
// decides: a slot whose Bo is a zombie (backing held, userspace handle dead) is not a valid target until reaped.
struct BoHandle {
    uint32_t raw = 0;
    uint32_t slot() const { return raw & ((1u << kSlotBits) - 1u); }
    uint32_t gen()  const { return raw >> kSlotBits; }
};
static inline BoHandle makeHandle(uint32_t slot, uint32_t gen) { return BoHandle{(gen << kSlotBits) | slot}; }
static inline uint32_t    toUserspace(BoHandle h) { return h.slot(); }   // today's contract: the handle is the index

enum class Backing : uint8_t { None = 0, Sys = 1, Uma = 2, Host = 3, Shared = 4 };

struct Bo {
    Backing     backing = Backing::None;
    uint32_t    gen     = 0;
    uint64_t    size    = 0;
    uint32_t    domain  = 0;
    uint32_t    bits    = 0;
    phx_os_mem *mem     = nullptr;   // Sys / Host / Shared (a Shared mem is owned by the SurfaceShare entry)
    uint8_t    *kva     = nullptr;   // the kernel's view of a Sys BO; NULL for Host, Uma and Shared
    struct Uma {
        uint64_t ownerId = 0, serial = 0, offset = 0;
        uint32_t slot = 0;
    } uma{};
    SharedRef   share{};             // Shared: the registry reference this Bo owns (released on free)
    uint32_t    sharePerm = 0;       // Shared: the grant this Bo holds (ShareRead | ShareWrite), enforced at map
    uint32_t    shareSurfaceID = 0;  // Shared: the plane this Bo was created for (selector-23 checks)
    uint32_t    sharePlane = 0;
    uint32_t    pins    = 0;         // bulk-copy pins (pinSys/unpin); free() answers Busy while non-zero
    uint64_t    lastUseTick = 0;
    uint64_t    lastFenceSeq = 0;
    uint32_t    mapInFlight = 0;
    bool        reclaimable = false;
    bool live() const { return backing != Backing::None; }
};

// A bulk-copy pin over one of THIS client's Sys BOs (selector 127). The shell resolves it here, under the table
// lock, and then copies with no table lock held: a Client-rank lock must never nest with the Device's unranked
// lock. The pin keeps the pages alive across that window -- releaseCommon() refuses to free a pinned BO -- so a
// second thread of the same client cannot release the backing under the copy.
struct BoPin {
    uint32_t handle = 0;    // the userspace handle (table slot)
    uint32_t gen = 0;
    uint8_t *kva = nullptr; // the kernel's view of the whole Sys BO
    uint64_t size = 0;      // the BO's size
    uint64_t off = 0;       // the validated start of the requested range
};

struct Map {
    bool     used = false;
    bool     pending = false;
    BoHandle bo{};
    uint64_t va = 0, size = 0, off = 0;
    uint32_t flags = 0;
};

struct Stats {
    uint64_t visUsed = 0, hiUsed = 0, gttUsed = 0, hostUsed = 0, umaUsed = 0, sharedUsed = 0;
    uint32_t liveBos = 0, liveMaps = 0, zombies = 0, sharedBos = 0;
    uint32_t freeSlots = 0;
};

// Device-wide BO counters the shell exposes as debug.phx_bo_deferred / phx_bo_close_busy. Every client table
// updates its own integers (the live kext's bos[] and closeBusy were per client); when the shell passes one of
// these, the table also adds the event here, so one read gives the device total.
struct BoCounters {
    volatile int32_t deferred = 0;
    volatile int32_t closeBusy = 0;
};

struct BoCreateIn {
    uint64_t boSize, alignment, domains, domainFlags;
};

class WiredBudget;   // mm/wired_budget.h: the #17 all-client wired cap, shared by every BoTable
class UmaPool;       // mm/uma_pool.h: the high-UMA carve-out pool, one per device

// ---- the device-side services BoTable needs (what the live code called on `owner`) -------------------------
// The shell/sched implements them over gpuLock (rank Gpu) and umaLock (rank Uma); the sim harness fakes them.
// They run under BoTable::lock_ (rank Client) and take their own locks in the DAG's order. They never block
// except where the comment says so, and then BoTable has already dropped its lock.
class GpuMapper {
public:
    virtual ~GpuMapper() {}
    virtual bool     gpuReady() const = 0;
    virtual uint64_t gpuRetired() const = 0;               // lock-free reader (the live gpuRetired())
    virtual bool     gpuBusy(uint64_t seq) const = 0;      // a ready GPU whose retired seq is behind `seq` (seq != 0)
    virtual bool mapSys (uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size) = 0;
    // A shared surface plane: the grant decides the PTE. Read-only when the Bo's rights lack ShareWrite, and
    // never executable (a shared scanout/compute plane is data). The default forwards to mapSys so a test
    // mapper that does not model PTE rights keeps working; the shell overrides it with the real encoder.
    virtual bool mapShared(uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size,
                           bool writable) {
        (void)writable;
        return mapSys(vmid, va, mem, off, size);
    }
    virtual bool mapUma (uint32_t vmid, uint64_t va, uint64_t ownerId, uint32_t umaSlot, uint64_t umaSerial,
                        uint64_t off, uint64_t size, bool executable) = 0;
    virtual bool unmap  (uint32_t vmid, uint64_t va, uint64_t size) = 0;
};

// ---- BO memory accounting ---------------------------------------------------------------------------------
// One observer per client BoTable, told every time a BO's backing is CREATED or DESTROYED. Deltas are bytes:
//   vram: a CPU-visible VRAM BO and a high-UMA BO (both are the framebuffer carve-out / visible pool),
//   gtt:  a GTT/system-pages BO (host memory the GPU reaches through the GMMU),
//   host: a host import (the caller's own pages, prepared).
// A Shared BO moves no delta: its backing belongs to another client (the exporter) and is accounted there, so
// importing it adds a mapping, not an allocation (see createShared). Exactly one positive delta is reported per
// BO and exactly one negative delta per backing, on whichever path releases it -- selector free, deferred fence
// retirement, or client teardown (BoTable::closeAll). Account under lock_ on create and without it on release;
// an implementation must therefore be non-blocking in both cases.
class MemoryObserver {
public:
    virtual ~MemoryObserver() {}
    virtual void onMemory(int64_t vramDelta, int64_t gttDelta, int64_t hostDelta) = 0;
};

// ---- BoTable -------------------------------------------------------------------------------------------
// Capacity: BoTable is allocated once per client by the shell (phx_os_mem_alloc is not used: it is a fixed-size
// object the shell embeds, as the live kext does bos/maps with IOMallocZero). Every public method takes lock_
// itself; none of them holds it across a blocking os call.
class BoTable {
public:
    static constexpr uint32_t kMaxZombies = 1024;
    // Zombies released per pass outside the lock. The live kext moved 32 Zombie structs (Bo + seq) on its stack;
    // a Bo here carries more (the Uma mirror, the handle), so the batch is 8 Bo (<= 1024 bytes: G4's frame cap)
    // and reapLocked loops until the list stops yielding: same bounded stack, same "no sleep under the lock".
    static constexpr uint32_t kZombieBatch = 4;

    BoTable();
    // `budget` is the shared all-client wired counter (#17); may be NULL (no cap, no accounting).
    // `uma` allocates/frees high-UMA backing; NULL disables the UMA path (every VRAM BO is wired).
    // `gpu` maps/unmaps PTEs; NULL means the GPU is not ready (mappings are recorded only).
    Status init   (phx_os_ctx *os, uint64_t ownerId, WiredBudget *budget, UmaPool *uma, GpuMapper *gpu, uint32_t vmid,
                  const Budgets &budgets = Budgets{}, BoCounters *counters = nullptr,
                  SurfaceShare *share = nullptr);
    void   destroy();
    bool   ready() const { return lock_ != nullptr; }
    // Per-client memory accounting (the shell's telemetry). Set before the first create; must outlive the table.
    void   setMemoryObserver(MemoryObserver *o) { memObserver_ = o; }
    void   setCompositor(bool c) { isCompositor_ = c; }
    bool   isCompositor() const { return isCompositor_; }
    Status setReclaimable(uint32_t userspaceHandle, bool reclaimable, uint64_t fenceSeq = 0);
    uint64_t reclaimIdle(uint64_t targetBytes, uint32_t *reclaimedCountOut = nullptr);

    Status create     (const BoCreateIn &in, BoHandle *out, uint64_t *outSize, uint32_t *outDomain, uint32_t *outBits);
    Status importHost (uint64_t userVa, uint64_t bytes, void *task, BoHandle *out);
    // A BO over a surface backing another client exported: `ref` is one SurfaceShare reference (the registry's
    // `mem` is owned by the entry and must NOT be freed here), `perm` is the grant this Bo holds (the registry
    // already checked it is a subset of the exporter's) and (surfaceID, plane) name the plane it was created
    // for. Ownership of `ref` transfers to the Bo; if this call fails the caller must release(ref). No memory is
    // charged to this client: the backing was exported and accounted once by its owner, and importing adds a
    // mapping, not an allocation.
    Status createShared(SharedRef ref, phx_os_mem *mem, uint64_t bytes, uint32_t perm, uint32_t surfaceID,
                        uint32_t plane, BoHandle *out);
    // Does this client hold a Shared Bo over exactly (surfaceID, plane) whose grant includes `needPerm`? On true,
    // *refOut is that Bo's registry reference (the shell compares it with the version's bound backing).
    bool   holdsSharedSurface(uint32_t surfaceID, uint32_t plane, uint32_t needPerm, SharedRef *refOut);
    // ---- submit -> backing binding -------------------------------------------------------------------------
    // ARM may only bind a ticket that this client actually submitted while it held the SAME writable shared
    // backing mapped in the SAME GPUVM context. noteSubmitShared is called by the shell after Scheduler::submit
    // returned Ok; it snapshots every Shared+ShareWrite Bo of this client that currently has a GPU mapping, with
    // the ticket and VMID. A ticket from before the import/release, one submitted in another VMID, or one from
    // another connection therefore cannot arm a version of this plane. This is still not a proof of what the IB
    // writes (PhxBringup does not parse command streams); it binds the ticket's execution context to the grant.
    void   noteSubmitShared(uint64_t seq, uint32_t vmid);
    bool   sharedWriteBinding(uint64_t seq, uint32_t surfaceID, uint32_t plane, SharedRef ref,
                              uint32_t vmid) const;
    // Frees the BO: unmaps every GPU mapping at once, then releases the backing, or holds it as a zombie until the
    // GPU has retired `lastSeq` (#18). Returns NotFound for an unknown or stale userspace handle.
    Status free        (uint32_t userspaceHandle, uint64_t lastSeq);
    // The ONLY release path for a Shared Bo (selector 23 RELEASE). Refuses every other backing, so an ordinary
    // BOFREE cannot drop a shared grant out from under the other client or the display.
    Status releaseShared(uint32_t userspaceHandle, uint64_t lastSeq);
    // Bulk-copy pin (selector 127). Validates that `userspaceHandle` is this client's live Sys BO with a kernel
    // mapping and that [off, off+bytes) lies inside it, then records one pin and hands back the kernel view. free()
    // of a pinned BO answers Busy, so the backing cannot be released while the shell copies without the table lock.
    Status pinSys      (uint32_t userspaceHandle, uint64_t off, uint64_t bytes, BoPin *out);
    void   unpin       (const BoPin &pin);
    Status map         (uint32_t userspaceHandle, uint64_t vaCanon, uint64_t off, uint64_t size, uint32_t flags, uint32_t op);
    // EXEC-flagged map coverage over [va, va+bytes); a range mapped from a high-UMA BO is refused (live CP fault,
    // 2026-11-28). Caller holds lock_.
    bool   ibCovered   (uint64_t vaCanon, uint64_t bytes) const;
    // Releases the zombies the GPU is done with (bo_fence_retire.cpp). Takes lock_ itself and drops it around the
    // releases. Called from create/free and from the retire path / WAITSEQ; closeAll drains with all = true.
    void   reap        (bool all);
    // The sched retire path: reaps what `retiredSeq` covers; returns the zombies left. Takes lock_.
    uint32_t reapRetired(uint64_t retiredSeq);
    // clientClose: the VMID has been torn down first (the GPU is past every submission), so this drains every
    // BO and zombie, releasing backings outside the lock. Must leave 0 live / 0 zombie / freeCount == kMaxBos-1.
    void   closeAll    ();
    Stats  stats       ();        // takes lock_
    Stats  statsLocked () const;   // caller holds lock_
    // The pools this table enforces (what the shell passed to init). Used by QUERYINFO so the client sees the real
    // budget instead of a compiled default (Item 265 P2).
    const Budgets &budgets() const { return budgets_; }
    void   lock()   { phx_os_mutex_lock(lock_); }
    void   unlock() { phx_os_mutex_unlock(lock_); }
    Bo    *lookupUserspace(uint32_t userspaceHandle);   // caller holds lock_; NULL when unknown / stale / zombie
    const Bo *lookupUserspace(uint32_t userspaceHandle) const;
    Bo    *lookup(BoHandle h);                         // caller holds lock_; NULL on gen mismatch (StaleHandle)
    uint32_t zombieCount() const { return nZombies_; }
    uint64_t ownerId() const { return ownerId_; }
    uint32_t vmid() const { return vmid_; }
    void   setVmid(uint32_t v) { vmid_ = v; }
    // The client's newest submission (the live lastSeq, set by every doSubmit): closeAll counts a close that still
    // had the GPU behind it (debug.phx_bo_close_busy), exactly as clientClose did with closingSeq.
    void   setLastSeq(uint64_t seq) { lastSeq_ = seq; }
    uint64_t lastSeq() const { return lastSeq_; }
    // Counters the live kext exposes as debug.phx_bo_deferred / phx_bo_close_busy.
    int32_t deferredCount = 0;   // cumulative: every Bo ever put on the zombie list (a gauge is stats().zombies)
    int32_t closeBusyCount = 0;
    uint64_t reclaimedBytesCount = 0;
    uint32_t reclaimedBosCount = 0;

private:
    void   releaseBacking  (Bo &b);              // NO lock held: frees memory / returns UMA slot (may block)
    // Reports one BO's backing to memObserver_ (add = created, !add = destroyed). The classification is the one
    // the pools use: Uma/visible/high-pool -> vram, GTT -> gtt, Host -> host, Shared -> nothing (see MemoryObserver).
    void   accountMemory   (const Bo &b, bool add);
    // The body of free()/releaseShared(): one lock hold, so the backing check and the release cannot race a
    // second free of the same userspace handle. requireShared: only Backing::Shared; !requireShared: never Shared.
    Status releaseCommon   (uint32_t userspaceHandle, uint64_t lastSeq, bool requireShared);
    void   unmapAllLocked  (uint32_t userspaceHandle, Bo *b);   // drops map slots and PTEs
    bool   gpuBusy         (uint64_t seq) const { return gpu_ && gpu_->gpuBusy(seq); }
    bool   deferZombie     (const Bo &freed, uint64_t seq);      // lock_ held; may drop it to wait
    void   reapLocked      (bool all);            // lock_ held; drops it around the releases
    uint64_t reclaimIdleLocked(uint64_t targetBytes, uint32_t *reclaimedCountOut);
    bool hasExecMapLocked(uint32_t slot, uint32_t gen) const;
    uint32_t takeFreeSlotLocked();
    void   putFreeSlotLocked(uint32_t slot);
    // Item 265 P1: rate-limited refusal telemetry (caller holds NO lock): names the pool that said no, the
    // request's size/domains/flags and every pool's occupancy. First 16 and every 1024th are logged.
    void   logRefusal(const char *pool, uint64_t size, uint64_t domains, uint64_t flags);

    phx_os_ctx   *os_     = nullptr;
    uint64_t      ownerId_ = 0;
    uint32_t      vmid_   = 0;
    phx_os_mutex *lock_   = nullptr;
    WiredBudget  *budget_ = nullptr;
    UmaPool      *uma_    = nullptr;
    GpuMapper    *gpu_    = nullptr;
    BoCounters   *counters_ = nullptr;
    SurfaceShare *share_  = nullptr;   // the device-wide shared-backing registry (NULL: no sharing this client)
    MemoryObserver *memObserver_ = nullptr;   // optional per-client BO memory accounting (telemetry)
    Budgets       budgets_{};

    Bo   bos_[kMaxBos];
    uint32_t gen_[kMaxBos];
    // O(1) lowest-free slot allocator: 64 words x 64 bits. Bit set = slot in use. The lowest set bit of the
    // complement gives the lowest free slot, so userspace sees exactly today's "first free index" sequence.
    uint64_t used_[kMaxBos / 64];
    uint32_t freeCount_;
    uint32_t liveBos_;

    Map     maps_[kMaxMaps];
    uint32_t liveMaps_;

    struct Zombie { Bo bo; uint64_t seq; };
    Zombie   zq_[kMaxZombies];
    uint32_t nZombies_;

    // (ticket, VMID) -> writable shared Bo snapshot. Fixed ring; a later submit overwrites the oldest. A binding
    // that has been overwritten can no longer arm (fail closed), which is the bounded-history contract of the
    // recent-ticket ring above it.
    struct SharedWrite {
        uint64_t  seq = 0;
        uint32_t  vmid = 0;
        uint32_t  bo = 0;          // the BoHandle raw value at submit time (slot+generation)
        SharedRef ref{};
        uint32_t  surfaceID = 0, plane = 0, perm = 0;
    };
    static constexpr uint32_t kSharedWriteRing = 64;
    SharedWrite sw_[kSharedWriteRing]{};
    uint32_t    swPos_ = 0;
    uint32_t    swCount_ = 0;
    void dropSharedWritesLocked(uint32_t boRaw);   // the grant/mapping a binding names is gone

    uint64_t visUsed_ = 0, hiUsed_ = 0, gttUsed_ = 0, hostUsed_ = 0, umaUsed_ = 0, sharedUsed_ = 0;
    uint32_t sharedBos_ = 0;
    uint64_t lastSeq_ = 0;
    volatile uint32_t refusalLogs_ = 0;   // Item 265 P1: rate limit for logRefusal
    uint64_t useTick_ = 0;
    bool isCompositor_ = false;
};

} // namespace phx::mm
} // namespace phx
