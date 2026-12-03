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
    IOReturn doDbgFault(IOExternalMethodArguments *a);

    bool     debugAllowed() const;
    bool     ensureVmid();
    bool     beginGemVa();     // the per-client page-table gate (see the .cpp): prepare + walk are one critical section
    void     endGemVa();
    void     flushBos();
    void     writePendingFence(uint64_t seq);

    PhxBringup  *owner_ = nullptr;
    task_t       task_ = nullptr;
    bool         privileged_ = false;
    bool         hello_ = false;
    bool         sessionClaimed_ = false;
    uint32_t     vmid_ = 0;              // the GPUVM context handle (1..96)
    uint64_t     emitted_ = 0;           // newest sequence handed to this client
    uint32_t     pendFenceHandle_ = 0, pendFenceOffset_ = 0;
    uint64_t     pendFenceSeq_ = 0;
    bool         ctx_[PHXN_MAX_CTX + 1] = {};
    phx_os_mutex *prepareLock_ = nullptr;
    volatile int32_t preparing_ = 0;
    phx::mm::BoTable table_;             // ~460 KiB: one per client, as the live bos[]/maps[] were
};
