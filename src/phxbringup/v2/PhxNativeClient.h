// SPDX-License-Identifier: MIT
// PhxNativeClient.h — the v2 user client: ABI v1.12 marshalling over core/.
//
// Drop-in for the live IOAccelPhxNativeClient: the same type 'N48N', the same selectors and exact shape checks,
// the same clientMemoryForType contract (memoryType == BO handle; a high-UMA BO has no CPU map and is refused),
// the same clientClose drain order. Nothing here walks a page table, allocates from the UMA pool, or touches the
// ring: doBoCreate is BoTable::create, doGemVa is BoTable::map, doSubmit is Scheduler::submit.
#pragma once

#include "PhxBringupService.h"

class IOAccelPhxNativeClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelPhxNativeClient)

public:
    bool     initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
    bool     start(IOService *provider) override;
    IOReturn clientClose() override;
    void     free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;

private:
    // selectors 0..8, 21, 22, 23, 30
    IOReturn doHello(IOExternalMethodArguments *a);
    IOReturn doQueryInfo(IOExternalMethodArguments *a);
    IOReturn doTopology(IOExternalMethodArguments *a);
    IOReturn doReadRegs(IOExternalMethodArguments *a);
    IOReturn doBoCreate(IOExternalMethodArguments *a);
    IOReturn doBoFree(IOExternalMethodArguments *a);
    IOReturn doBoImportHost(IOExternalMethodArguments *a);
    IOReturn doGemVa(IOExternalMethodArguments *a);
    IOReturn doCtx(IOExternalMethodArguments *a);
    IOReturn doSubmit(IOExternalMethodArguments *a);
    IOReturn doWaitSeq(IOExternalMethodArguments *a);
    IOReturn doSurfGpuMark(IOExternalMethodArguments *a);
    IOReturn doSurfShare(IOExternalMethodArguments *a);   // selector 23: export/import/release + arm/ready/present/cancel

    // selectors 120..125: the non-root VCN 4.0.2 decode path (present in every build; runtime-gated by
    // debug.phx_vcn_vt, except the root-only firmware stage, which is independent of that gate).
    IOReturn doVcnCtx(IOExternalMethodArguments *a);
    IOReturn doVcnCtxRelease(IOExternalMethodArguments *a);
    IOReturn doVcnSubmit(IOExternalMethodArguments *a);
    IOReturn doVcnWait(IOExternalMethodArguments *a);
    IOReturn doVcnStats(IOExternalMethodArguments *a);
    IOReturn doVcnStageFw(IOExternalMethodArguments *a);
    IOReturn doVcnArena(IOExternalMethodArguments *a);
    IOReturn doVcnBulk(IOExternalMethodArguments *a);   // selector 127: one BO <-> arena copy, one cache drain
    IOReturn doVcnBo(IOExternalMethodArguments *a);     // selector 130: dynamic VCN GPUVM BO create/free/query
    IOReturn doVcnBoIo(IOExternalMethodArguments *a);   // selector 131: dynamic VCN BO <-> connection Sys BO copy
    // selector 128: the in-kernel one-shot MES/KIQ bring-up (Item #77). Root only, NOT behind phxdebug, and the
    // only inputs are a bounded op and flag word -- the geometry comes from the kernel's own live registers.
    IOReturn doBootBringup(IOExternalMethodArguments *a);
    // selector 129: bounded root-only in-kernel PSP firmware staging (Item #77 Stage 2). Root only, NOT behind
    // phxdebug; fixed ops/args plus a <=4 KiB chunk for STAGE_CHUNK only.
    IOReturn doBootFwStage(IOExternalMethodArguments *a);
    // The ABI handle is CONNECTION-LOCAL (1..8): the Device's 1..64 handle is never exposed, so one client cannot
    // name another connection's context.
    uint32_t vcnLocalAlloc(uint32_t devHandle, bool coherent = false, bool gpuVmBo = false);
    uint32_t vcnDevOf(uint32_t localHandle) const;
    void     vcnLocalFree(uint32_t devHandle);

    // selectors 100..113 (compiled out with -DPHX_DEBUG_SELECTORS=0)
    IOReturn doDbgSmu(IOExternalMethodArguments *a);
    IOReturn doDbgPspRing(IOExternalMethodArguments *a);
    IOReturn doDbgVramRead(IOExternalMethodArguments *a);
    IOReturn doDbgPspSubmit(IOExternalMethodArguments *a);
    IOReturn doDbgFwStage(IOExternalMethodArguments *a);
    IOReturn doDbgLoadIpFw(IOExternalMethodArguments *a);
    IOReturn doDbgPspCtl(IOExternalMethodArguments *a);
    IOReturn doDbgPspRaw(IOExternalMethodArguments *a);
    IOReturn doDbgWriteReg(IOExternalMethodArguments *a);
    IOReturn doDbgVramWrite(IOExternalMethodArguments *a);
    IOReturn doDbgDoorbell(IOExternalMethodArguments *a);
    IOReturn doDbgSysMem(IOExternalMethodArguments *a);
    IOReturn doDbgAdoptQueue(IOExternalMethodArguments *a);
    IOReturn doDbgClaim(IOExternalMethodArguments *a);
    IOReturn doDbgFault(IOExternalMethodArguments *a);     // selector 114: op 0 first-fault, op 1 log ring
    IOReturn doDbgLogRing(IOExternalMethodArguments *a);   // selector 114 op 1 (Item 268): root-only, no phxdebug

    bool     debugAllowed() const;
    bool     ensureVmid();
    bool     beginGemVa();     // the per-client page-table gate (see the .cpp): prepare + walk are one critical section
    void     endGemVa();
    void     flushBos();
    void     writePendingFence(uint64_t seq);
    // The real scheduler tickets this connection submitted successfully. ARM may only bind one of these (with the
    // generation the ticket carries), so a client cannot arm a made-up sequence or a CPU-simulated completion.
    void     noteTicket(uint64_t seq, uint32_t generation);
    bool     recentTicket(uint64_t seq, uint32_t *generationOut) const;
    // Item 265: the per-connection ticket ring remembers (seq, generation) so doWaitSeq can answer a lost
    // generation's ticket honestly (kIOReturnAborted) instead of reading the restarted fence as completion.
    // 64 entries: the scheduler's lost history spans several resets and a wait may follow many submits.
    static constexpr uint32_t kRecentTickets = 64;
    uint64_t recentSeq_[kRecentTickets] = {};
    uint32_t recentGen_[kRecentTickets] = {};
    uint32_t recentPos_ = 0;

    PhxBringup  *owner_ = nullptr;
    task_t       task_ = nullptr;
    uint32_t     connId_ = 0;            // this connection's producer/consumer identity (not the pid)
    bool         privileged_ = false;
    bool         hello_ = false;
    bool         sessionClaimed_ = false;
    uint32_t     vmid_ = 0;              // the GPUVM context handle (1..96)
    int32_t      pid_ = 0;               // the opening process (telemetry owner)
    phx_ctx_role_t ctxRole_ = PHX_CTX_ROLE_APP;   // per-context hang recovery role (WindowServer = COMPOSITOR)
    bool         telemetryOpened_ = false;
    uint64_t     emitted_ = 0;           // newest sequence handed to this client
    uint32_t     pendFenceHandle_ = 0, pendFenceOffset_ = 0;
    uint64_t     pendFenceSeq_ = 0;
    bool         ctx_[PHXN_MAX_CTX + 1] = {};
    uint32_t     vcnHandles_[PHXN_VCN_MAX_CTX + 1] = {};   // local 1..8 -> Device handle 1..64 (0 = free)
    // Per-local-handle mode latch: true when the context was created in the coherent all-MC arena mode
    // (PHXN_VCN_F_COHERENT_MC). Such a context has no GPUVM Space, so doVcnSubmit must not run the VA-side
    // ibCovered() check -- the Device bounds-checks the MC address against its arena instead.
    bool         vcnCoherent_[PHXN_VCN_MAX_CTX + 1] = {};
    // Per-local-handle mode latch for dynamic VCN GPUVM BO contexts (PHXN_VCN_F_GPUVM_BO): no client Space and no
    // arena; the Device validates IB VA ownership against its BO table and skips the ibCovered() VA check.
    bool         vcnGpuVmBo_[PHXN_VCN_MAX_CTX + 1] = {};
    bool         vcnGranted_ = false;                      // HELLO granted PHXN_HELLO_F_VCN to THIS connection
    phx_os_mutex *prepareLock_ = nullptr;
    volatile int32_t preparing_ = 0;
    // This connection's BO memory accounting: every backing create/release in table_ becomes a global and per-PID
    // VRAM/GTT/host delta (debug.phx_vram_used_bytes, phxGpuTelemetry). Declared BEFORE table_ so the table (which
    // only holds its raw pointer) is destroyed before this observer.
    struct TelemetryMemory final : public phx::mm::MemoryObserver {
        PhxBringup *owner = nullptr;
        int32_t pid = 0;
        void onMemory(int64_t vramDelta, int64_t gttDelta, int64_t hostDelta) override {
            if (owner) owner->telemetryMemory(pid, vramDelta, gttDelta, hostDelta);
        }
    } memObs_;
    phx::mm::BoTable table_;             // ~460 KiB: one per client, as the live bos[]/maps[] were
};
