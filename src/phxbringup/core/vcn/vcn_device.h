// SPDX-License-Identifier: MIT
// vcn_device.h — the OS-agnostic VCN 4.0.2 decode engine of Item #36 Milestone 2.
//
// One Device per PhxBringup. It owns exactly the state machine the non-root ABI promises and nothing hardware-
// specific: validation, per-connection quotas, the power reference count, the single kernel-owned ring bookkeeping,
// per-submit serialization, the timeout / one-shot recovery policy, and the quarantine latch. The hardware work
// (SMU PowerUpVcn/PowerDownVcn, the DPG SRAM boot, ring memory, WPTR, the fence page) is a Backend the shell
// implements; it never sees a client VA and the Device never sees an IOReturn.
//
// D1 (locked): the ring, fence page and every kernel window live in kernel-private VMID 0 and are never mapped into
// a client's GPUVM Space. A client's IB and buffers live in that client's own Space; a submission is executed under
// the client's hardware VMID (8..15) after the MMHUB VM-flush prefix points that VMID at the client's page-table
// base. An unprivileged ctx_out therefore carries ring_va = wb_va = doorbell_offset = 0.
//
// D2 (locked): no firmware blob is embedded or read here. The shell latches firmware into the PSP TMR (root
// selector 125 or the debug LOAD_IP_FW path) and calls noteFirmwareLoaded(); an unprivileged create fails closed
// with NotReady until that happened.
//
// Concurrency: one mutex (rank NONE). Every blocking Backend call (powerUp/powerDown/recovery) runs with NO lock
// held, coordinated by the transition latch; a submit/kick and a fence read run under the lock (they never sleep).
#pragma once

#include "../os_iface.h"
#include "../phx_err.h"
#include "../../PhxVcnABI.h"
#include "vcn_ring.h"

namespace phx {
namespace vcn {

// What the shell implements. It owns the kernel-private VMID-0 windows and the SMU/PSP/MMIO sequences.
class Backend {
public:
    virtual ~Backend() {}
    // Exact sequence: Smu13::smuPowerVcn(true) + the VCN 4.0.2 DPG SRAM boot + unified-ring init. May sleep.
    virtual Status powerUp() = 0;
    // Drain + stop plan + Smu13::smuPowerVcn(false). May sleep.
    virtual Status powerDown() = 0;
    // Hands the Device the kernel-private ring (kva + dword count + MC address) and the fence page's GPU address.
    // Called once, with no lock held; may allocate. Ok / NotReady.
    virtual Status kernelRing(uint32_t **ringKvaOut, uint32_t *ringDwordsOut, uint64_t *ringMcOut,
                              uint64_t *fenceGpuVaOut, uint32_t *fenceDwordsOut) = 0;
    // HDP/cache drain, then UVD_RB_WPTR = wptrDw (and its doorbell if the platform needs one). Never sleeps.
    virtual Status kick(uint64_t wptrDw) = 0;
    // The engine's read pointer (dword index) of the kernel ring. The Device checks free space from it BEFORE it
    // writes a packet, so a full ring is a clean Busy and never a fault. Never sleeps.
    virtual Status ringRptr(uint32_t *rptrDw) = 0;
    // The ring dword the next client packet must begin at. The DPG boot leaves the engine at RPTR = WPTR = 64
    // (its 64-dword VCPU ringtest), so the Device starts there instead of at 0 and never overwrites consumed SRAM.
    virtual uint64_t initialWptr() const { return 0; }
    // Programs MMHUB 3.0.1 VM_CONTEXT<vmid>: page-table base (VALID | SYSTEM), CNTL, start/end and the ENG0
    // invalidation, mirroring core/vm/tlb.cpp's GCVM vmidProgram(). Bounded poll of the ACK; the Device calls it
    // with the Device lock held only around the register program (the ACK poll's 100 us delay is within the OS
    // under-lock delay cap), so two VMIDs can never be programmed concurrently. Ok / BadArgument / NotReady /
    // Timeout.
    virtual Status programVmid(uint32_t vmid, uint64_t pageTableBase) = 0;
    // The newest FENCE value the engine wrote to the kernel fence page (0 when none). Never sleeps.
    virtual uint32_t fenceValue() = 0;
    // Diagnostic hook: the Device calls this with the sequence that timed out, immediately BEFORE recover(),
    // so the backend can log the engine's post-wedge state (RPTR/WPTR/STATUS/VCPU_CNTL/POWER_STATUS and the
    // MMHUB protection-fault registers). Default is a no-op; it must never touch the ENG0 semaphore. Never sleeps.
    virtual void logTimeoutDiag(uint32_t seq) { (void)seq; }

    // ---- coherent all-MC arena (PHXN_VCN_F_COHERENT_MC) ------------------------------------------------------
    // Allocates a bounded range from the kernel coherent pool and returns its MC base (`fbMcBase + poolOffset`) plus
    // a Device-unique id > 0. The range is NOT a GPUVM allocation: the client's whole job lives in it at MC
    // addresses. The backing is cacheable host RAM (PHX_OS_MEM_SYS_PAGES, Stage 10A), mapped under a device-assigned
    // MMHUB VMID 8..15 whose kernel-owned page table maps each arena MC VA to its host physical page; the VRAM fence
    // page is mapped too. MUST NOT SLEEP: the Device calls it under its own lock. Defaults fail closed so a backend
    // that does not implement the mode refuses it.
    virtual Status arenaAlloc(uint64_t bytes, uint32_t *idOut, uint64_t *mcBaseOut, uint64_t *bytesOut) {
        (void)bytes; (void)idOut; (void)mcBaseOut; (void)bytesOut;
        return Status::Unsupported;
    }
    // Releases an arena from arenaAlloc(). Pure bookkeeping; MUST NOT SLEEP. Ok for an unknown id.
    virtual Status arenaFree(uint32_t id) { (void)id; return Status::Unsupported; }
    // Copies `bytes` CPU<->arena at `offset`. `toArena` true writes, false reads. Bounds were already checked by
    // the Device; the backend re-checks. MUST NOT SLEEP (a plain copy between the caller's buffer and cacheable host
    // RAM, ordered by an mfence -- no BAR0 access and no HDP drain).
    virtual Status arenaCopy(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toArena) {
        (void)id; (void)offset; (void)buf; (void)bytes; (void)toArena;
        return Status::Unsupported;
    }
    // The bulk form (selector 127): the same copy for a range up to PHXN_VCN_BULK_IO_MAX bytes. Bounds were checked
    // by the Device; MUST NOT SLEEP. The default refuses it rather than looping arenaCopy(), because the loop's
    // per-call overhead is what this op exists to remove.
    virtual Status arenaCopyBulk(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toArena) {
        (void)id; (void)offset; (void)buf; (void)bytes; (void)toArena;
        return Status::Unsupported;
    }
    // The host physical address of the kernel-owned 4-level coherent page table that maps each arena MC VA to its
    // backing physical page (host RAM for the arena, frame-buffer PA for the fence page), 4 KiB aligned; 0 when the
    // backend has no coherent mode. It is built once,
    // off the Device lock, and is stable for the device's life; every coherent context shares it. The Device programs
    // it into the context's MMHUB VMID exactly as it programs a GPUVM Space root.
    virtual uint64_t coherentPtRoot() const { return 0; }

    // ---- dynamic per-BO VCN GPUVM (PHXN_VCN_F_GPUVM_BO, Stage 1) ---------------------------------------------
    // `id` is a Device BO token (1..PHXN_VCN_MAX_TOTAL_BO). The backend owns the backing, the shared VCN page
    // table and the VA allocator; the Device owns ownership, quotas, IB validation and the lifecycle policy.
    // gpuVmMap/UnmapPt/FreeBacking/Copy may block (backing allocation/free, chunk allocation, WB aliases) and
    // MUST be called with NO Device lock held; the backend serializes its own table mutations. gpuVmInvalidate
    // touches only the MMHUB ENG0 semaphore/request/ack registers (never MMHUB globals or ENG16) and is called
    // WITH the Device lock held so it serializes with programVmid. vmidMask bit i means MMHUB VMID 8+i.
    // Defaults fail closed (Unsupported) so a backend that does not implement the mode refuses it.
    virtual Status gpuVmMap(uint32_t id, uint64_t bytes, uint64_t align, uint32_t flags, uint64_t *vaOut,
                            uint64_t *bytesOut) {
        (void)id; (void)bytes; (void)align; (void)flags; (void)vaOut; (void)bytesOut;
        return Status::Unsupported;
    }
    // Clears the BO's PTEs (after flushing each leaf) but keeps the backing and the BO record; called with NO
    // Device lock held. Ok / NotFound / BadArgument.
    virtual Status gpuVmUnmapPt(uint32_t id) { (void)id; return Status::Unsupported; }
    // FreeBacking(false): releases and forgets the backing + VA after a successful gpuVmUnmapPt. FreeBacking(true):
    // DMA-live quarantine — forgets nothing, unmaps nothing, never returns the backing to its pool. Both are
    // called with NO Device lock held. Ok / NotFound / Faulted.
    virtual Status gpuVmFreeBacking(uint32_t id, bool quarantine) {
        (void)id; (void)quarantine; return Status::Unsupported;
    }
    // Bounded CPU copy BO<->caller kernel buffer (selector 131). Bounds were checked by the Device; re-checked
    // here. May block (WB alias mapping). Called with NO Device lock held.
    virtual Status gpuVmCopy(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toVm) {
        (void)id; (void)offset; (void)buf; (void)bytes; (void)toVm;
        return Status::Unsupported;
    }
    // MMHUB ENG0 invalidate for the VMIDs whose bits are set in `vmidMask` (bit i = VMID 8+i). Called WITH the
    // Device lock held; only bounded register polling (<=100 us steps), never sleeps. Ok / NotReady / Timeout.
    virtual Status gpuVmInvalidate(uint32_t vmidMask) { (void)vmidMask; return Status::Ok; }
    // Root physical address of the shared VCN 4-level page table (same root coherent contexts use). 0 when the
    // backend has no VCN table (dynamic create then fails closed NotReady).
    virtual uint64_t vcnVmRoot() const { return coherentPtRoot(); }
};

// What the shell supplies for one context: the client's GPUVM identity.
struct CtxInfo {
    uint32_t vmid = 0;            // 0 = the Device assigns an MMHUB VMID 8..15; otherwise 8..15 (tests/root)
    uint64_t pageTableBase = 0;   // that Space's root physical address (MMHUB VM_CONTEXT<vmid>)
    uint32_t pid = 0;
};

class Device {
public:
    Status init(phx_os_ctx *os, Backend *backend);
    void   destroy();

    // debug.phx_vcn_vt: the fail-closed gate. When off every mutating call returns Unsupported.
    void   setGate(bool on);
    bool   gateOn() const { return __atomic_load_n(&gate_, __ATOMIC_ACQUIRE) != 0; }
    // debug.phx_vcn_gpuvm: the fail-closed dynamic VCN GPUVM gate (default 0). Independent of gate_: dynamic
    // create/BO/IO also require gateOn(), and every old mode stays usable with this off.
    void   setGpuVmGate(bool on);
    bool   gpuVmGateOn() const { return __atomic_load_n(&gpuVmGate_, __ATOMIC_ACQUIRE) != 0; }

    // Latch the PSP's LOAD_IP_FW answer (type 13). Called from both the debug path and root selector 125.
    void   noteFirmwareLoaded(uint64_t fwMc, uint32_t fwBytes);
    bool   firmwareLoaded() const { return __atomic_load_n(&fwLoaded_, __ATOMIC_ACQUIRE) != 0; }
    uint64_t firmwareMc() const { return fwMc_; }
    uint32_t firmwareBytes() const { return fwBytes_; }

    bool     faulted() const { return __atomic_load_n(&deviceFaulted_, __ATOMIC_ACQUIRE) != 0; }
    bool     powered() const { return __atomic_load_n(&powered_, __ATOMIC_ACQUIRE) != 0; }
    uint32_t ctxActive() const { return __atomic_load_n(&ctxActive_, __ATOMIC_ACQUIRE); }
    uint32_t powerRef() const { return __atomic_load_n(&powerRef_, __ATOMIC_ACQUIRE); }
    uint64_t decodes() const { return __atomic_load_n(&decodes_, __ATOMIC_ACQUIRE); }
    uint64_t encodes() const { return __atomic_load_n(&encodes_, __ATOMIC_ACQUIRE); }
    uint64_t errors() const { return __atomic_load_n(&errors_, __ATOMIC_ACQUIRE); }
    uint32_t resets() const { return __atomic_load_n(&resets_, __ATOMIC_ACQUIRE); }
    // Diagnostic counters: selector 127 bulk copies and selector 126 arena copies that completed successfully.
    uint64_t bulkOps() const { return __atomic_load_n(&bulkOps_, __ATOMIC_ACQUIRE); }
    uint64_t arenaOps() const { return __atomic_load_n(&arenaOps_, __ATOMIC_ACQUIRE); }

    // ---- Stage 10F diagnostics -------------------------------------------------------------------------------
    // The last step the state machine reached, for a post-mortem after a wedge (debug.phx_vcn_last_step,
    // phx-vcn-last-step). Steps: 1 initCoherentIdentity enter; 2 pool + WB alias mapped; 3 coherent table built;
    // 4 create -> powerUp done; 5 create -> arenaAlloc done; 6 create -> programVmid done; 7 create complete;
    // 10/11 arenaBulk enter/exit; 12/13 arenaIo enter/exit; 20/21 submit enter/kick done; 30 wait timeout;
    // 31 kick failed. Written by the Device and (for 1..3) by the shell's backend through setLastStep().
    void     setLastStep(uint32_t step) { __atomic_store_n(&lastStep_, step, __ATOMIC_RELEASE); }
    uint32_t lastStep() const { return __atomic_load_n(&lastStep_, __ATOMIC_ACQUIRE); }
    // The sysctl rows point straight at these words (INT, 4 bytes); the accessors hand out a plain pointer.
    uint32_t *lastStepPtr() const { return const_cast<uint32_t *>(&lastStep_); }
    uint32_t *autoRecoverPtr() const { return const_cast<uint32_t *>(&autoRecover_); }
    // debug.phx_vcn_auto_recover, DEFAULT 0: a timeout or a failed kick faults the context and returns, WITHOUT
    // power-cycling the block. The old unconditional recover() power-cycled DPG/SMU on every timeout, which is the
    // 8D/9D dual-reset wake storm. Non-zero restores the one-shot power-cycle recovery.
    void setAutoRecover(uint32_t on) { __atomic_store_n(&autoRecover_, on, __ATOMIC_RELEASE); }
    bool autoRecover() const { return __atomic_load_n(&autoRecover_, __ATOMIC_ACQUIRE) != 0; }

    // ---- selectors 120..124 -----------------------------------------------------------------------------------
    // `handleOut` is the DEVICE handle (1..64); the shell maps it to a per-connection local handle 1..8.
    Status create(uint32_t connId, const phxn_vcn_ctx_in &in, const CtxInfo &info, bool privileged,
                  bool debugAllowed, uint32_t *handleOut, phxn_vcn_ctx_out *out);
    Status release(uint32_t connId, uint32_t handle);
    // The unified ring's INDIRECT_BUFFER consumes `in.ib_va` verbatim. In the default GPUVM mode that is the
    // client VA and the packet names it under the client's vmid (after the VM-flush prefix). In coherent-MC mode
    // it is the arena's MC address, emitted under the context's programmed vmid 8..15 (the kernel coherent page
    // table maps that MC VA to the frame-buffer PA) with no prefix. The shell's `covered` gate is the VA-side check
    // for the default mode; coherent-MC submissions are validated against the arena below.
    Status submit(uint32_t connId, const phxn_vcn_submit_in &in, bool covered, bool awake,
                  phxn_vcn_submit_out *out);
    // Selector 126: a bounded CPU copy into/out of a coherent-MC context's arena. `buf` is the caller's kernel
    // staging buffer. BadArgument / NotSupported for a non-coherent context, or an out-of-arena range.
    Status arenaIo(uint32_t connId, uint32_t handle, uint64_t offset, void *buf, uint32_t bytes, bool toArena,
                   uint32_t *doneOut);
    // Selector 127: the bulk form of the same copy. `buf` is the caller's pinned BO range (the shell resolved and
    // pinned it, under the BoTable lock only, BEFORE this call -- the Device lock is never nested with it). One
    // backend call and one cache drain move the whole range under the Device lock, exactly like arenaIo.
    Status arenaBulk(uint32_t connId, uint32_t handle, uint64_t offset, void *buf, uint32_t bytes, bool toArena,
                     uint32_t *copiedOut);
    Status wait(uint32_t connId, const phxn_vcn_wait_in &in, bool awake, phxn_vcn_wait_out *out);
    void   stats(uint32_t connId, uint32_t handle, phxn_vcn_stats_out *out);

    // ---- selectors 130/131: dynamic VCN GPUVM BOs -------------------------------------------------------------
    // One control call (CREATE/FREE/QUERY, selector 130). `in.handle` is the DEVICE context handle the shell
    // mapped from the connection-local handle; `in.bo_handle` is the connection-local BO handle.
    Status boControl(uint32_t connId, const phxn_vcn_bo &in, phxn_vcn_bo *out);
    // Selector 131: copy between one VCN BO and the caller's pinned staging range. `buf` is the kernel staging
    // buffer the shell resolved and pinned; bounds/offset checks happen here under the Device lock, the copy
    // runs outside it, and the context copy-pin keeps release/close from racing it.
    Status boCopy(uint32_t connId, uint32_t handle, uint32_t boHandle, uint64_t offset, void *buf, uint32_t bytes,
                  bool toVm, uint32_t *copiedOut);
    // Pure validation of the selector-130 wire struct (no Device/OS state).
    static Status validateBoIn(const phxn_vcn_bo &in);
    uint32_t boActive() const { return __atomic_load_n(&boActive_, __ATOMIC_ACQUIRE); }
    uint64_t boBytes() const { return __atomic_load_n(&boBytes_, __ATOMIC_ACQUIRE); }
    uint32_t boQuarantined() const { return __atomic_load_n(&boQuarantine_, __ATOMIC_ACQUIRE); }
    uint64_t boFaults() const { return __atomic_load_n(&boFaults_, __ATOMIC_ACQUIRE); }
    uint64_t boCopyOps() const { return __atomic_load_n(&boCopyOps_, __ATOMIC_ACQUIRE); }

    // ---- lifecycle ----------------------------------------------------------------------------------------------
    // Every context of one connection (clientClose/free). Idempotent.
    void   clientClose(uint32_t connId);
    // Sleep: fail active contexts and power the block down. Resume: mark the block needing a re-boot.
    void   suspendAll();
    void   resumeAll();

    // Pure validation, exposed so the tests and the shell agree on one rule set.
    static Status validateCtxIn(const phxn_vcn_ctx_in &in, bool privileged, bool debugAllowed);
    static Status validateSubmitIn(const phxn_vcn_submit_in &in);
    static Status validateWaitIn(const phxn_vcn_wait_in &in);
    // The arena a context would charge: stack + context + fw-shared + ring + fence + dpb frames + output frame.
    static uint64_t ctxArenaBytes(const phxn_vcn_ctx_in &in, uint32_t ringDwords);

private:
    static constexpr uint32_t kMaxCtx = PHXN_VCN_MAX_TOTAL_CTX;
    static constexpr uint32_t kRecentSeqs = 16;
    static constexpr uintptr_t kEvent = 0x56434E31u;   // 'VCN1' condition event

    struct Ctx {
        bool     used = false;
        uint32_t handle = 0;
        uint32_t connId = 0;
        uint32_t pid = 0;
        uint32_t vmid = 0;
        uint64_t pageTableBase = 0;
        uint32_t codec = 0, width = 0, height = 0, bitDepth = 0, dpbSlots = 0, flags = 0;
        uint64_t arenaBytes = 0;
        // Coherent all-MC mode (PHXN_VCN_F_COHERENT_MC): the client owns no GPUVM Space; the job lives in this
        // kernel-allocated VRAM arena at MC addresses and runs under a device-assigned MMHUB VMID 8..15 whose
        // page table (pageTableBase = the backend's coherent root) maps each MC VA to its frame-buffer PA.
        bool     coherentMc = false;
        bool     gpuVmBo = false;
        bool     isEncode = false;
        bool     closing = false;
        uint32_t arenaId = 0;
        uint32_t copyPins = 0;                // active lock-free arenaIo/arenaBulk/boCopy transfers; release/close waits
        uint32_t boPins = 0;                  // in-flight boControl pending backend maps; release/close waits
        uint64_t arenaMcBase = 0;
        uint64_t arenaMcBytes = 0;
        // Device-global FENCE sequences this context has issued and not yet seen retired. The Device has ONE
        // monotonic sequence space, so a context never compares its own counter against another's global fence.
        uint32_t inflightSeqs[PHXN_VCN_MAX_INFLIGHT] = {};
        uint32_t inflightCount = 0;
        uint32_t retiredSeq = 0;              // newest device-global sequence this context saw retire
        uint32_t recent[kRecentSeqs] = {};    // the last issued sequence numbers, so wait() can reject a foreign one
        uint32_t recentPos = 0;
        uint64_t decodes = 0, errors = 0;
        bool     faulted = false;
        bool     quarantined = false;
    };

    struct Bo {
        bool     used = false;
        bool     pending = false;
        bool     quarantined = false;
        uint32_t id = 0;
        uint32_t handle = 0;       // connection-local handle 1..PHXN_VCN_MAX_BO_PER_CONN
        uint32_t connId = 0;
        uint32_t ctxHandle = 0;    // Device context handle (1..PHXN_VCN_MAX_TOTAL_CTX)
        uint32_t vmid = 0;         // MMHUB VMID 8..15 of the owning context
        uint32_t flags = 0;
        uint64_t va = 0;
        uint64_t bytes = 0;
    };
    static constexpr uint32_t kMaxBos = PHXN_VCN_MAX_TOTAL_BO;

    Ctx     *find(uint32_t connId, uint32_t handle);
    Ctx     *findAny(uint32_t handle);
    // Reaps (safe) or quarantines (DMA-live) every BO owned by one context. Called with NO Device lock held;
    // `forceQuarantine` means the context is faulted or had in-flight work when it closed.
    void     reapCtxBos(uint32_t connId, uint32_t ctxHandle, bool forceQuarantine);
    // Reaps/quarantines every remaining BO (Device::destroy path) — always quarantine: teardown cannot prove the
    // GPU has stopped, so DMA-live pages are never returned to a pool.
    void     abandonAllBos();
    uint32_t activeVmidMaskLocked() const;
    bool     ibCoveredByBoLocked(const Ctx &c, uint64_t va, uint64_t bytes) const;
    Bo      *findBoLocked(uint32_t connId, uint32_t ctxHandle, uint32_t handle);
    static bool boOverlaps(uint64_t a, uint64_t ab, uint64_t b, uint64_t bb) {
        return a < b + bb && b < a + ab;
    }
    uint32_t freeSlot();
    uint32_t liveForConn(uint32_t connId) const;
    void     refreshRetired(Ctx &c, uint32_t fence);
    void     failAllLocked();
    void     markUnprogrammedLocked();
    // Returns the coherent-MC arena to the backend (if any) and clears the context's arena state. Caller holds
    // lock_; Backend::arenaFree is pure bookkeeping and never sleeps.
    void     freeArenaLocked(Ctx &c);
    // True when MMHUB VM_CONTEXT<vmid> is not known to hold pageTableBase. Caller holds lock_.
    bool     mmhubStaleLocked(uint32_t vmid, uint64_t pageTableBase) const;
    // Reprograms the MMHUB context of every live VMID after a power-up. No lock held; best effort (a submit
    // reprograms its own VMID if this failed).
    void     reprogramLive();
    // Serialization helpers. They may sleep and must be called with NO lock held.
    Status   ensureRing();
    Status   ensurePowered();
    void     dropPower();
    void     dropPowerBy(uint32_t n);
    void     recover();

    phx_os_ctx   *os_ = nullptr;
    Backend      *backend_ = nullptr;
    phx_os_mutex *lock_ = nullptr;

    uint32_t *ringKva_ = nullptr;
    uint32_t  ringDwords_ = 0;
    uint64_t  ringMc_ = 0;
    uint64_t  fenceGpuVa_ = 0;
    uint32_t  fenceDwords_ = 0;
    uint64_t  ringWptr_ = 0;          // monotonic dword position of the next packet
    uint32_t  nextSeq_ = 1;           // device-wide dense FENCE sequence (never reset while the Device lives)

    volatile int32_t  gate_ = 0;
    volatile int32_t  gpuVmGate_ = 0;
    volatile int32_t  fwLoaded_ = 0;
    volatile int32_t  powered_ = 0;
    volatile int32_t  deviceFaulted_ = 0;
    volatile int32_t  suspended_ = 0;
    volatile uint32_t powerRef_ = 0;
    volatile uint32_t ctxActive_ = 0;
    volatile uint32_t resets_ = 0;
    volatile uint64_t decodes_ = 0;
    volatile uint64_t encodes_ = 0;
    volatile uint64_t errors_ = 0;
    volatile uint64_t bulkOps_ = 0;    // selector 127 successful copies
    volatile uint64_t arenaOps_ = 0;   // selector 126 successful copies
    volatile uint64_t boCopyOps_ = 0;  // selector 131 successful copies
    volatile uint32_t boActive_ = 0;   // live, non-quarantined BOs
    volatile uint64_t boBytes_ = 0;    // bytes owned by live, non-quarantined BOs
    volatile uint32_t boQuarantine_ = 0;   // cumulative BOs handed to DMA-live quarantine
    volatile uint64_t boFaults_ = 0;   // refused/failed dynamic BO operations
    volatile uint32_t lastStep_ = 0;   // Stage 10F breadcrumb (see setLastStep)
    volatile uint32_t autoRecover_ = 0;   // debug.phx_vcn_auto_recover, default 0 (fault, do not power-cycle)
    uint64_t fwMc_ = 0;
    uint32_t fwBytes_ = 0;

    uint32_t transition_ = 0;         // 1 while a blocking Backend power op runs (under lock_)
    bool     ringReady_ = false;      // both guarded by lock_
    bool     ringIniting_ = false;

    // The page-table base last programmed into each MMHUB VMID 8..15, guarded by lock_. This is DEVICE state,
    // not per-context: two contexts whose device slots map to the same MMHUB VMID (slot & 7) can share a VMID
    // with different Spaces, so a per-context "programmed" bool would let the second context run under the
    // first's page tables. Zero means "unknown/unprogrammed"; every power-down/suspend/recover zeroes it.
    uint64_t mmhubRoot_[kClientVmidLast - kClientVmidFirst + 1]{};

    Ctx      ctx_[kMaxCtx]{};
    Bo       bos_[kMaxBos]{};
    uint32_t nextBoId_ = 1;
};

} // namespace vcn
} // namespace phx
