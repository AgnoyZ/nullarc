// SPDX-License-Identifier: MIT
// phx_vm.h — the GPUVM layer of phx_core (blueprint §2.2). OS-agnostic: no IOKit, no STL, fixed capacity,
// talking to the OS only through os_iface.h. Everything here compiles as a user-space test under
// ASan/UBSan/TSan and as a kernel object under -mkernel -fapple-kext -nostdinc.
//
// What moves here from the live PhxBringup.cpp:
//   VmCtx / vm[] / ptTable / ptTablePhys / vmPte / vmMap / vmUnmap / vmMapUma     -> Space (vm/gpuvm.cpp)
//   kPteSysFlags / kPteLocalRwFlags / kPteLocalReadFlags (and the NC byte patch)   -> encode() (vm/mtype.cpp)
//   vmFlushTlb (eng17 request / ack)                                             -> tlbFlush() (vm/tlb.cpp)
//   vmBind / hwv[8] / vmidAlloc / vmidFree                                        -> VmidLender (vm/gpuvm.cpp)
//
// Three things are deliberately NOT what the pinned code does, each because the pinned behaviour is a known gap:
//   1. tlbFlush() returns a Status. vmFlushTlb() silently gave up after 1000 us (a stale TLB then faults later,
//      far from the cause).
//   2. A map that fails half-way is rolled back to zero PTEs over the whole range, for every kind of mapping.
//      The pinned vmMap() leaves the pages it already wrote; only vmMapUma() rolled back.
//   3. Page-table chunks are allocated by prepare(), before the walk. ptTablePhys() allocated (may sleep, may
//      fail late under fragmentation) in the middle of the walk under gpuLock; here the walk only consumes
//      tables that already exist, so it cannot block and cannot fail for want of memory.
//
// Lock rule: the walk itself needs no lock of its own, but the tables are read by the GPU, so the caller holds
// gpuLock (rank Gpu) across map / unmap / resetTables. prepare() calls phx_os_mem_alloc, which may block, so it
// must be called with NO phx_os_mutex held (the sim aborts on it): under the client lock only, before gpuLock.
// Neither is enforced here because the ranks are the caller's business; the sim enforces both.
#pragma once

#include "os_iface.h"
#include "phx_err.h"
#include "phx_atomic.h"

namespace phx {
namespace mm { class WiredBudget; }
namespace vm {

// ---- geometry: the live kext's, which tools/phxctl/mesboot.c proved on the 780M ---------------------------------
static constexpr uint32_t kPtChunkBytes = 64u << 10;                  // one physically contiguous chunk (16 pages)
static constexpr uint32_t kPtChunkPages = kPtChunkBytes / 4096;      // 16
static constexpr uint32_t kPtChunks     = 192;                       // [staged] 192 (the pinned file says 64)
static constexpr uint32_t kMaxTables    = kPtChunks * kPtChunkPages;  // 3072 tables per context, root included
static constexpr uint32_t kMaxCtx       = 96;                        // = kMaxCtx: one page-table set per client
static constexpr uint32_t kFirstHwVmid  = 8;                         // VMIDs 8..15 are lent to client contexts
static constexpr uint32_t kNumHwVmids   = 8;

static constexpr uint64_t kPageBytes   = 4096;
static constexpr uint64_t kPtAddrMask  = 0x0000FFFFFFFFF000ull;     // GPUVM physical-address mask (kPtAddrMask)
static constexpr uint64_t kVaMask      = (1ull << 48) - 1;
static constexpr int      kTopShift    = 39;                        // 4 levels: 39, 30, 21, then the leaf at 12
static constexpr int      kLevels      = 3;                         // page-directory levels above the leaf table
static constexpr uint64_t kPdeFlags    = 7;                         // VALID | SYSTEM | SNOOPED (no BFS/TF: translate_further off)

// ---- MTYPE: one policy, one place (vm/mtype.cpp) -------------------------------------------------------------------
// Bits 0..5 are the PTE fragment bits, bits 50..48 the MTYPE. These are the ONLY values the live kext writes, and
// test_gpuvm asserts encode() reproduces each one exactly.
enum class Mtype : uint8_t {
    Uc   = 0,   // uncached
    Nc   = 1,   // non-coherent (never used by this driver; named so it cannot be confused with Uc)
    Cc   = 3,   // cache coherent ("Uncached3" in the blueprint's sketch: what the DCN zero-copy path writes)
    M4   = 4,   // the MTYPE every live PTE carries today (system pages AND high-UMA pages)
};
// What the PTE says about the page, independent of the MTYPE. `sys` + `snooped` is the system-page PTE
// (kPteSysFlags); neither is the high-UMA PTE (kPteLocal*: the carve-out is not snooped, see PhxUmaPool.h).
struct PteFlags {
    bool  valid   = true;
    bool  sys     = true;
    bool  snooped = true;
    bool  exec    = true;
    bool  read    = true;
    bool  write   = true;
    Mtype mtype   = Mtype::M4;
};
// The single encoder. phys is the page's physical address (the low 12 bits and anything above bit 51 are
// dropped, as the live `pa & kPtAddrMask`). constexpr, so mtype.cpp can assert at compile time that the three
// live flag constants are exactly what this policy produces.
struct PteBits { uint64_t value; };
static constexpr uint64_t encodeBits(const PteFlags &f) {
    return (f.valid ? 1ull << 0 : 0ull) | (f.sys ? 1ull << 1 : 0ull) | (f.snooped ? 1ull << 2 : 0ull) |
           (f.exec ? 1ull << 4 : 0ull) | (f.read ? 1ull << 5 : 0ull) | (f.write ? 1ull << 6 : 0ull) |
           (static_cast<uint64_t>(static_cast<uint8_t>(f.mtype) & 0x7u) << 48);
}
static constexpr uint64_t encode(uint64_t phys, const PteFlags &f) {
    return (phys & kPtAddrMask) | encodeBits(f);
}
// The two policies the driver uses. No caller assembles fragment bits by hand.
//   kSysPage   a system page (a user BO, wired host memory): snooped, every permission. = the live kPteSysFlags.
//   kLocalRw / kLocalRead   a high-UMA page: the carve-out is the GPU's own memory, so not SYSTEM and not snooped.
//              = the live kPteLocalRwFlags / kPteLocalReadFlags. The pool's encodePagePte is the same bits.
// vm/mtype.cpp asserts, at compile time, that encode() reproduces each live constant exactly.
static constexpr PteFlags kSysPage   {true, true, true, true, true, true,  Mtype::M4};
static constexpr PteFlags kLocalRw   {true, false, false, true, true, true,  Mtype::M4};
static constexpr PteFlags kLocalRead {true, false, false, true, true, false, Mtype::M4};
//   A shared surface plane is data, never executable. The grant decides the write bit: an importer that holds
//   ShareRead only maps read-only; the producer (ShareWrite) maps read/write. Same snooped system-page bits
//   otherwise, because the plane is host memory the GPU must see coherently.
static constexpr PteFlags kSharedRead  {true, true, true, false, true, false, Mtype::M4};
static constexpr PteFlags kSharedWrite {true, true, true, false, true, true,  Mtype::M4};

// Decodes the fragment bits of a leaf PTE (the walk and the tests read PTEs back with it).
struct PteInfo { uint64_t phys; PteFlags flags; };
static inline PteInfo decode(uint64_t pte) {
    PteInfo i{};
    i.phys = pte & kPtAddrMask;
    i.flags.valid   = (pte >> 0) & 1;
    i.flags.sys     = (pte >> 1) & 1;
    i.flags.snooped = (pte >> 2) & 1;
    i.flags.exec    = (pte >> 4) & 1;
    i.flags.read    = (pte >> 5) & 1;
    i.flags.write   = (pte >> 6) & 1;
    i.flags.mtype   = static_cast<Mtype>((pte >> 48) & 0x7u);
    return i;
}

// ---- a GPUVM context (= VmCtx) ---------------------------------------------------------------------------------------
// One page-table set per client, in chunks of kPtChunkPages 4 KiB pages that the context owns for as long as it
// is lent: the live model (VmCtx::chunk[k]), which keeps contexts isolated -- two contexts never share a table.
// Table i is page i % 16 of chunk i / 16; table 0 is the root. A context's tables cover up to
// (kMaxTables - 1) / 3 leaf tables = ~1.4 GiB of 4 KiB mappings; a sparse client prepares one or two chunks.
struct Space {
    phx_os_mem *chunk[kPtChunks] = {};     // the context's chunks; NULL until prepared
    uint64_t    chunkPhys[kPtChunks] = {};
    uint8_t    *chunkKva[kPtChunks] = {};  // the kernel's mapping of each chunk
    phx_os_ctx *os     = nullptr;
    // Optional refusal sink (Item 268): a page-table budget refusal increments Refusal::Pt; a page-table chunk
    // allocation/mapping failure inside ensureTables() increments Refusal::Alloc. Set once by the owner
    // (PhxBringup::start) before acquire(); NULL in tests that do not measure refusal counters.
    mm::WiredBudget *budget = nullptr;
    uint64_t    rootPhys = 0;              // physical address of table 0 (the page-directory base)
    uint32_t    used     = 0;              // tables handed out so far, root included; table `used` is next free
    uint32_t    reserved = 0;              // tables this context may hand out (prepare()): the walk stops here
    bool        busy     = false;          // lent to a client
    uint32_t    hw       = 0;              // the hardware VMID pointed at these tables, 0 = none

    // ---- preparation (NO mutex held; may block, may fail) ----------------------------------------------------
    // Makes sure >= `pages` leaf pages can be mapped before the walk runs: allocates and zeroes whatever chunks
    // the worst case (4 tables a page) needs. Ok; NoMemory when a chunk allocation fails; NoResources when the
    // context's table budget cannot cover the worst case; NotReady when the context has no os. Idempotent and
    // one comparison in the steady state. NEVER under gpuLock: phx_os_mem_alloc may sleep (the sim aborts on
    // that under any phx_os_mutex).
    Status prepare(uint32_t pages);
    // prepare() for a known range: reserves exactly the tables its walk can create (the shared directories plus
    // one leaf table per 2 MiB window), so a large contiguous mapping does not reserve the 4-tables-a-page worst
    // case and fail against kMaxTables. Same contract as prepare(): NO mutex held, may block, may fail.
    // Item 268: when usedNow + need would exceed kMaxTables it refuses cleanly with Status::NoResources (and counts
    // Refusal::Pt) instead of silently clamping the reservation to kMaxTables and failing later inside walk().
    // `usedNow` is the caller's snapshot of `used` taken under the lock that serializes walk() (gpuLock_): this
    // function never reads the live counter, so a concurrent walk cannot race the reservation (RC4).
    Status prepareRange(uint64_t va, uint64_t bytes, uint32_t usedNow);
    // The table count, for a lock-free reader that needs a snapshot: walk() writes `used` under gpuLock_, so a
    // reader must either hold that lock or use this acquire load.
    uint32_t usedTables() const { return __atomic_load_n(&used, __ATOMIC_ACQUIRE); }
    // How many more 4 KiB pages this context can still map (worst case) without another prepare().
    uint32_t capacityPages() const;

    // ---- the walk (caller holds gpuLock) --------------------------------------------------------------------
    // Maps [va, va+bytes) page by page to the physical page of `mem` at `off`, with `flags` as the MTYPE policy.
    // `va` and `off` page aligned; `bytes` a non-zero multiple of 4 KiB; the range inside 48 bits. On any failure
    // (BadArgument; NoResources when the reserved tables run out: prepare() was too small) every leaf is back to 0.
    Status mapPages(uint64_t va, const phx_os_mem *mem, uint64_t off, uint64_t bytes, const PteFlags &flags);
    Status mapPagesBatched(uint64_t va, const phx_os_mem *mem, uint64_t off, uint64_t bytes, const PteFlags &flags);
    // The same for a range the caller has already encoded (the high-UMA pool's encodePagePte: the leaf carries
    // the pool's own flags, which the VM layer must not second-guess). The callback returns 0 for a page it
    // refuses, which fails the whole map with Faulted and rolls back.
    typedef uint64_t (*EncodePage)(void *ctx, uint64_t off);
    Status mapEncoded(uint64_t va, uint64_t off, uint64_t bytes, EncodePage encodePage, void *ctx);
    Status mapEncodedBatched(uint64_t va, uint64_t off, uint64_t bytes, EncodePage encodePage, void *ctx);
    // Writes 0 to every mapped leaf in the range and flushes each line. Never-mapped leaves are skipped: the
    // result is "nothing in [va, va+bytes) is mapped", as the pinned vmUnmap(). Ok / BadArgument.
    Status unmap(uint64_t va, uint64_t bytes);
    Status unmapBatched(uint64_t va, uint64_t bytes);
    struct BatchOp {
        enum class Kind : uint8_t { MapSys = 1, MapEncoded = 2, Unmap = 3 };
        Kind kind = Kind::MapSys;
        uint64_t va = 0, off = 0, bytes = 0;
        const phx_os_mem *mem = nullptr;
        PteFlags flags = kSysPage;
        EncodePage encodePage = nullptr;
        void *ctx = nullptr;
    };
    Status applyBatch(const BatchOp *ops, uint32_t count, uint32_t *appliedOut = nullptr);
    Status applyBatchAndFlush(const BatchOp *ops, uint32_t count, uint32_t *appliedOut = nullptr);
    // Fail-closed S4 path: clears every LEAF whose physical page lies in [physLo, physHi), wherever it is mapped.
    // Only tables recorded as leaves are scanned, so a PDE (child | 7) is never mistaken for a mapping. Returns
    // how many leaves were cleared.
    uint32_t revokePhys(uint64_t physLo, uint64_t physHi);
    // vmidFree's zeroing: the tables this context used go back to zero and it is no longer lent (used = 1,
    // busy = false, hw = 0). The hardware VMID must have been released first (VmidLender::release).
    void   resetTables();
    // Binds the context to its os context (NO mutex held; frees nothing unless chunks were left behind).
    // Ok / BadArgument. A Space is zero-initialised, so this is all a fresh one needs before acquire().
    Status init(phx_os_ctx *ctx);
    // Lends this context out: reserves `pages` worth of tables (may allocate chunks) and zeroes the root.
    // NO mutex held (it calls prepare). Ok / NoMemory / NoResources (then the context stays unlent).
    Status acquire(phx_os_ctx *ctx, uint32_t pages);
    // Reads a leaf PTE back (0 when the walk does not reach a leaf). Tests, and revokePhys's counterpart.
    uint64_t readPte(uint64_t va) const;
    // Releases every chunk (NO mutex held). For a context that is not lent.
    void   releaseChunks();

private:
    Status applyBatchInternal(const BatchOp *ops, uint32_t count, uint32_t *appliedOut, bool *mutated);
    uint64_t *tableKva(uint32_t index) const;
    uint64_t  tablePhys(uint32_t index) const;
    // Walks to the leaf PTE, taking intermediate tables out of the reserved budget when `alloc`. NULL when the
    // walk meets an absent table it may not fill, or when the budget is empty. Iterative: no recursion.
    uint64_t *walk(uint64_t va, bool alloc);
    // Makes the first `upto` tables of THIS context exist (allocates and zeroes chunks; NO mutex held).
    bool      ensureTables(uint32_t upto);
    void      markLeaf(uint64_t tablePhysAddr);
    uint32_t  leafBitmap_[kMaxTables / 32];   // bit i: table i holds leaf PTEs (so revokePhys skips directories)
};

// ---- the hardware VMID lender (= vmBind / hwv[8]) -------------------------------------------------------------------
// Eight hardware VMIDs (8..15) are shared among up to 96 contexts. A context keeps its VMID once bound; when
// none is free, the least recently used one whose submissions have all finished is taken (bounded wait).
class VmidLender {
public:
    struct Hw {
        uint32_t ctx = 0;        // the context handle (1..kMaxCtx) it points at, 0 = free
        uint64_t lastSeq = 0;    // its newest submission
        uint64_t lastUse = 0;    // when it was last bound or used
    };
    // What the lender needs from the device: the live kext's gpuRetired() (a lock-free reader).
    class Retire {
    public:
        virtual ~Retire() {}
        virtual uint64_t gpuRetired() const = 0;
    };

    phx_os_ctx *os = nullptr;
    Space      *spaces = nullptr;            // the device's kMaxCtx contexts
    Retire     *retire = nullptr;
    uint64_t    tick = 0;                    // = hwTick: a monotonic "now" for LRU
    Hw          hw[kNumHwVmids]{};

    void  init(phx_os_ctx *os, Space *spaces, Retire *retire);
    // Points a hardware VMID at the context's tables (gpuLock held). Returns the VMID, or 0 with *status set
    // (BadArgument for an unknown or unlent context, Timeout when none became free in time or the register
    // sequence's TLB flush did not ack). deadlineNs = 0: the live ~2 s budget; else also that absolute time.
    uint32_t bind(uint32_t ctx, uint64_t deadlineNs, Status *status);
    // Forgets the context's VMID (gpuLock held). Does not flush: the caller has already reset the tables and
    // is about to re-bind or free them.
    void    release(uint32_t ctx);
    // Notes the context's newest submission (the LRU only reuses a VMID the GPU is past).
    void    noteSeq(uint32_t vmid, uint64_t seq);
    // The context bound to a VMID (0 = none).
    uint32_t ctxOf(uint32_t vmid) const { return valid(vmid) ? hw[vmid - kFirstHwVmid].ctx : 0; }
    uint32_t vmidOf(uint32_t ctx) const;
    bool    valid(uint32_t vmid) const { return vmid >= kFirstHwVmid && vmid < kFirstHwVmid + kNumHwVmids; }
    // The context handle is one of the device's and is lent (the live vmCtx(handle) != NULL).
    bool    lent(uint32_t ctx) const { return spaces && ctx && ctx <= kMaxCtx && spaces[ctx - 1].busy; }

private:
    Status rebind(uint32_t ctx, uint32_t slot);
};

// ---- TLB (vm/tlb.cpp) ----------------------------------------------------------------------------------------------
// GC 11.0.1 registers (absolute dword index, GC base 0x1260): context n = context 0 + n (CNTL) / + 2n (address
// pairs); invalidation engine 17. The live kext's constants, verbatim.
static constexpr uint32_t kRegCtx0Cntl   = 0x28E8, kRegCtx0BaseLo = 0x2953;
static constexpr uint32_t kRegCtx0StartLo = 0x2973, kRegCtx0EndLo = 0x2993;
static constexpr uint32_t kRegInvEng17Req = 0x291C, kRegInvEng17Ack = 0x292E;
static constexpr uint32_t kRegGrbmStatus  = 0x0DE3;
static constexpr uint32_t kTlbPollUs      = 1000;     // the live loop: 1000 x 1 us
static constexpr uint32_t kCtxCntlValue   = 0x01fffe07;
static constexpr uint32_t kCtxEndLoValue  = 0xffffffffu, kCtxEndHiValue = 0xf;

// Invalidates VMID `vmid`'s translations on engine 17 and waits (bounded) for the ack. Ok, or Timeout when the
// engine did not ack within kTlbPollUs (the live code gave up silently after the same budget; here the caller
// learns of it). May be called under gpuLock: it only spins (phx_os_delay_us <= the under-lock cap).
Status tlbFlush(phx_os_ctx *os, uint32_t vmid);
Status tlbFlushBatch(phx_os_ctx *os, const uint32_t *vmids, uint32_t count, uint32_t *flushedCountOut = nullptr);
// Points hardware VMID `vmid` (8..15) at the page directory at `rootPhys` and flushes it: the register writes
// are vmBind's, verbatim (base lo|3, base hi, CNTL, start 0, end 0xf_ffffffff). Ok / BadArgument / Timeout.
// May be called under gpuLock: it only spins.
Status vmidProgram(phx_os_ctx *os, uint32_t vmid, uint64_t rootPhys);

} // namespace phx::vm
} // namespace phx
