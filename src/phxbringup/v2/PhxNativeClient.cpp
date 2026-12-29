// SPDX-License-Identifier: MIT
// PhxNativeClient.cpp — ABI v1.12 over core/. Every selector here is a shape check and a call into BoTable,
// Scheduler, VmidLender or the UMA pool; the ones that are not (Hello, QueryInfo, Ctx, the composite mark) are
// marshalling over counters the client already owns.
#include "PhxNativeClient.h"
#include "PhxV2Backend.h"

#include <sys/proc.h>
#include <string.h>

using namespace phx::v2;

OSDefineMetaClassAndStructors(IOAccelPhxNativeClient, IOUserClient)

static bool shape(const IOExternalMethodArguments *a, uint32_t sin, uint32_t sout, uint32_t stin, uint32_t stout) {
    return a->scalarInputCount == sin && a->scalarOutputCount == sout && a->structureInputSize == stin &&
           a->structureOutputSize == stout && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}

static inline bool vaCanonical(uint64_t va) {
    const uint64_t top = va >> 47;
    return top == 0 || top == 0x1FFFF;
}

// Counts one GPU submission against the PM gate for its whole lifetime, on every return path. enter() blocks
// while setPowerState(Off) is draining, exactly as the gate's contract says the user-client path must.
struct GateGuard {
    phx::mm::PmGate *gate = nullptr;
    bool entered = false;
    bool enter(phx::mm::PmGate &g, uint64_t timeoutNs = 0) { gate = &g; entered = g.enter(timeoutNs); return entered; }
    ~GateGuard() { if (entered) gate->exit(); }
};

// A caller already waiting on the gate when a suspend begins must not wait forever if the wake then fails. Two
// seconds is the same budget setPowerState gives its drain; on timeout the call returns NOTREADY and userspace
// retries. A normal sleep therefore still holds a submit across the transition, but a terminal ResumeFailed
// cannot wedge the process.
static constexpr uint64_t kAdmissionWaitNs = 2000ull * 1000000ull;

bool IOAccelPhxNativeClient::initWithTask(task_t owningTask, void *securityID, UInt32 type) {
    if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
    privileged_ = clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    task_ = owningTask;
    return true;
}

bool IOAccelPhxNativeClient::start(IOService *provider) {
    owner_ = OSDynamicCast(PhxBringup, provider);
    if (!owner_) return false;
    connId_ = owner_->nextConnectionId();
    if (!connId_) return false;
    const int32_t pid = proc_selfpid();
    char procName[32] = {};
    proc_name(pid, procName, sizeof(procName));
    ctxRole_ = phx_ctx_recovery_classify_proc(procName);
    if (owner_->sched().isPidQuarantined(pid, ctxRole_)) return false;
    if (owner_->sessionClaim()) sessionClaimed_ = true;
    prepareLock_ = phx_os_mutex_alloc(owner_->osCtx(), "v2-client-prep", PHX_OS_RANK_NONE);
    if (!prepareLock_) return false;
    // Item 265 P2: the shell's per-client pools are the proven #17 sizes (1 GiB visible / 3 GiB wired high /
    // 2 GiB GTT / 512 MiB max BO); the core Budgets{} default (256 MiB visible) spilled opaque colour images to
    // system memory while the card had gigabytes free. See PhxV2Tables.h kClient* and docs/gfx11-hang-recovery-and-attribution.md.
    phx::mm::Budgets budgets{};
    budgets.visTotal = phx::v2::kClientVisTotal;
    budgets.hiTotal = phx::v2::kClientHiTotal;
    budgets.gttCap = phx::v2::kClientGttCap;
    budgets.umaFullGttCap = phx::v2::kClientUmaFullGttCap;
    budgets.gttMaxBo = phx::v2::kClientGttMaxBo;
    budgets.hostCap = phx::v2::kClientHostCap;
    budgets.hostMaxBo = phx::v2::kClientHostMaxBo;
    // Item 265 P2: a device-local (CPU access not required) VRAM BO that overflows the visible + wired high pools
    // tries the high-UMA carve-out before failing; CPU_ACCESS_REQUIRED BOs stay on the CPU-mappable path.
    budgets.vramOverflowToHiUma = true;
    const phx::Status r = table_.init(owner_->osCtx(), reinterpret_cast<uint64_t>(this), &owner_->budget(),
                                      &owner_->uma(), owner_->mapper(), 0, budgets,
                                      &owner_->boCounters(), &owner_->surfaceShare());
    if (r != phx::Status::Ok) {
        phx_os_mutex_free(prepareLock_);
        prepareLock_ = nullptr;
        return false;
    }
    table_.setCompositor(ctxRole_ == PHX_CTX_ROLE_COMPOSITOR);
    pid_ = pid;
    // Every BO backing this connection creates or destroys is accounted into the device telemetry for `pid`.
    memObs_.owner = owner_;
    memObs_.pid = pid;
    table_.setMemoryObserver(&memObs_);
    owner_->telemetryOpen(pid, procName);
    telemetryOpened_ = true;
    return IOUserClient::start(provider);
}

IOReturn IOAccelPhxNativeClient::clientClose() {
    const int32_t pid = pid_ ? pid_ : proc_selfpid();
    // VCN contexts first: they hold the client's GPUVM identity, and vmidFree tears those page tables down.
    if (owner_ && connId_) owner_->vcn().clientClose(connId_);
    for (uint32_t i = 0; i <= PHXN_VCN_MAX_CTX; i++) { vcnHandles_[i] = 0; vcnCoherent_[i] = false; vcnGpuVmBo_[i] = false; }
    if (vmid_ && owner_) {
        owner_->sched().unregisterCtx(vmid_);
        owner_->vmidFree(vmid_, table_.lastSeq());   // waits for the GPU, then tears the page tables down
        table_.setVmid(0);
        vmid_ = 0;
    }
    if (table_.ready()) table_.closeAll();            // drains every BO / zombie / budget outside the table lock
    // This connection can never COMPOSITE or CANCEL again, and its id is monotonic and never reused: fail the
    // Producing/Ready versions it produced (keeps Composited for a late display present, and Presented on screen).
    if (owner_ && connId_) owner_->surfaceReady().producerClosed(connId_);
    if (sessionClaimed_ && owner_) {
        owner_->sessionRelease();
        sessionClaimed_ = false;
    }
    if (telemetryOpened_ && owner_) {
        owner_->telemetryClose(pid);
        telemetryOpened_ = false;
    }
    terminate();
    return kIOReturnSuccess;
}

void IOAccelPhxNativeClient::free() {
    if (owner_ && connId_) {
        owner_->vcn().clientClose(connId_);   // idempotent if clientClose ran; keeps the Device quota exact
        for (uint32_t i = 0; i <= PHXN_VCN_MAX_CTX; i++) { vcnHandles_[i] = 0; vcnCoherent_[i] = false; vcnGpuVmBo_[i] = false; }
    }
    if (vmid_ && owner_) {
        owner_->sched().unregisterCtx(vmid_);
        owner_->vmidFree(vmid_, table_.lastSeq());
        table_.setVmid(0);
        vmid_ = 0;
    }
    // An abrupt close (start() failed after telemetryOpen, or the connection was torn down without clientClose)
    // reaches free() directly: release the table's BOs before destroying its lock and close the telemetry entry
    // so no backing, pinned page, budget charge or per-PID telemetry record is leaked. Both calls are idempotent
    // after clientClose().
    if (table_.ready()) table_.closeAll();
    table_.destroy();
    if (owner_ && connId_) owner_->surfaceReady().producerClosed(connId_);   // idempotent if clientClose ran
    if (prepareLock_) { phx_os_mutex_free(prepareLock_); prepareLock_ = nullptr; }
    if (sessionClaimed_ && owner_) { owner_->sessionRelease(); sessionClaimed_ = false; }
    if (telemetryOpened_ && owner_) {
        owner_->telemetryClose(pid_ ? pid_ : proc_selfpid());
        telemetryOpened_ = false;
    }
    IOUserClient::free();
}

bool IOAccelPhxNativeClient::ensureVmid() {
    if (vmid_) return true;
    if (owner_->sched().isPidQuarantined(pid_ ? pid_ : proc_selfpid(), ctxRole_)) return false;
    vmid_ = owner_->vmidAlloc();
    if (vmid_) {
        table_.setVmid(vmid_);
        (void)owner_->sched().registerCtx(vmid_, pid_ ? pid_ : proc_selfpid(), ctxRole_,
                                          phx_os_time_ns(owner_->osCtx()));
    }
    return vmid_ != 0;
}

bool IOAccelPhxNativeClient::debugAllowed() const { return owner_ && owner_->debugEnabled() && privileged_; }

IOReturn IOAccelPhxNativeClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    if (!memory) return kIOReturnBadArgument;
    table_.lock();
    const phx::mm::Bo *b = table_.lookupUserspace(type);
    // A shared BO is GPU-only by contract: its mem is a subrange of another client's authorized IOSurface, and
    // mapping that descriptor into this client's address space is neither needed for the zero-copy path nor part
    // of the selector-23 grant. Refuse it exactly like a high-UMA BO, so no descriptor (and no physical range)
    // crosses processes through this call.
    const bool shared = b && b->backing == phx::mm::Backing::Shared;
    IOMemoryDescriptor *md = (b && b->mem && !shared) ? phx_os_iokit_mem_descriptor(owner_->osCtx(), b->mem)
                                                      : nullptr;
    table_.unlock();
    if (!md) return kIOReturnNotFound;   // a high-UMA BO has no CPU map: never hand the carve-out to userspace
    *memory = md;
    *options = 0;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                IOExternalMethodDispatch *, OSObject *, void *) {
    if (selector == PHXN_SEL_WAITSEQ) return doWaitSeq(a);
    if (selector == PHXN_SEL_TOPOLOGY) return doTopology(a);
    if (selector == PHXN_SEL_SURF_GPU_MARK) return doSurfGpuMark(a);
    if (selector != PHXN_SEL_HELLO && !hello_) return kIOReturnNotReady;
    switch (selector) {
    case PHXN_SEL_HELLO: return doHello(a);
    case PHXN_SEL_QUERYINFO: return doQueryInfo(a);
    case PHXN_SEL_READREGS: return doReadRegs(a);
    case PHXN_SEL_BOCREATE: return doBoCreate(a);
    case PHXN_SEL_BOFREE: return doBoFree(a);
    case PHXN_SEL_BOIMPORTHOST: return doBoImportHost(a);
    case PHXN_SEL_GEMVA: return doGemVa(a);
    case PHXN_SEL_CTX: return doCtx(a);
    case PHXN_SEL_SUBMIT: return doSubmit(a);
    case PHXN_SEL_SURF_SHARE: return doSurfShare(a);
    case PHXN_SEL_VCN_CTX: return doVcnCtx(a);
    case PHXN_SEL_VCN_CTX_RELEASE: return doVcnCtxRelease(a);
    case PHXN_SEL_VCN_SUBMIT: return doVcnSubmit(a);
    case PHXN_SEL_VCN_WAIT: return doVcnWait(a);
    case PHXN_SEL_VCN_STATS: return doVcnStats(a);
    case PHXN_SEL_VCN_STAGE_FW: return doVcnStageFw(a);
    case PHXN_SEL_VCN_ARENA_IO: return doVcnArena(a);
    case PHXN_SEL_VCN_BULK_IO: return doVcnBulk(a);
    case PHXN_SEL_VCN_BO: return doVcnBo(a);
    case PHXN_SEL_VCN_BO_IO: return doVcnBoIo(a);
    case PHXN_SEL_BOOT_BRINGUP: return doBootBringup(a);
    case PHXN_SEL_BOOT_FW_STAGE: return doBootFwStage(a);
    case PHXN_SEL_DBG_SMU: return doDbgSmu(a);
    case PHXN_SEL_DBG_PSP_RING: return doDbgPspRing(a);
    case PHXN_SEL_DBG_VRAM_READ: return doDbgVramRead(a);
    case PHXN_SEL_DBG_PSP_SUBMIT: return doDbgPspSubmit(a);
    case PHXN_SEL_DBG_FW_STAGE: return doDbgFwStage(a);
    case PHXN_SEL_DBG_PSP_LOADIPFW: return doDbgLoadIpFw(a);
    case PHXN_SEL_DBG_PSP_CTL: return doDbgPspCtl(a);
    case PHXN_SEL_DBG_PSP_RAW: return doDbgPspRaw(a);
    case PHXN_SEL_DBG_WRITE_REG: return doDbgWriteReg(a);
    case PHXN_SEL_DBG_VRAM_WRITE: return doDbgVramWrite(a);
    case PHXN_SEL_DBG_DOORBELL: return doDbgDoorbell(a);
    case PHXN_SEL_DBG_SYSMEM: return doDbgSysMem(a);
    case PHXN_SEL_DBG_ADOPTQ: return doDbgAdoptQueue(a);
    case PHXN_SEL_DBG_CLAIM: return doDbgClaim(a);
    case PHXN_SEL_DBG_FAULT: return doDbgFault(a);
    default: return kIOReturnBadArgument;
    }
}

// ---- selectors 0..8, 21, 22, 30 ----------------------------------------------------------------------------------
IOReturn IOAccelPhxNativeClient::doHello(IOExternalMethodArguments *a) {
    if (!shape(a, 2, 4, 0, 0)) return kIOReturnBadArgument;
    // Additive capability negotiation: the base call carries 0, an ABI 1.12 client asks for MINOR, and a client
    // that wants selector 23 also sets SURFSHARE. Anything else is a flag this kext does not speak -- refuse it,
    // never silently mask it.
    const uint64_t want = a->scalarInput[1];
    if (want & ~static_cast<uint64_t>(PHXN_HELLO_F_MINOR | PHXN_HELLO_F_SURFSHARE | PHXN_HELLO_F_LIVEDIAG |
                                      PHXN_HELLO_F_VCN | PHXN_HELLO_F_VCN_GPUVMB))
        return kIOReturnBadArgument;
    if (a->scalarInput[0] != PHXN_ABI_VERSION) return kIOReturnUnsupported;
    hello_ = true;
    // Advertise SURFSHARE only while the gate is on: the capability bit means "usable now", not "compiled in".
    // The gate is read again on every mutating selector-23 op, so turning it off later still stops new grants.
    const uint64_t surfShare = (want & PHXN_HELLO_F_SURFSHARE) && owner_->surfShareEnabled()
                                   ? static_cast<uint64_t>(PHXN_HELLO_F_SURFSHARE)
                                   : 0;
    // LIVEDIAG is granted only together with a SURFSHARE grant from the SAME reply: this build is the one that
    // writes reserved[3] on a reason=1 refusal, and a client that did not also get SURFSHARE is not using it.
    // A client that never asks for it cannot mistake a zeroed reserved block for a live count.
    const uint64_t liveDiag = surfShare && (want & PHXN_HELLO_F_LIVEDIAG)
                                  ? static_cast<uint64_t>(PHXN_HELLO_F_LIVEDIAG)
                                  : 0;
    // VCN is granted only while debug.phx_vcn_vt is on, exactly like SURFSHARE: the bit means "usable now".
    const uint64_t vcn = (want & PHXN_HELLO_F_VCN) && owner_->vcnEnabled() ? static_cast<uint64_t>(PHXN_HELLO_F_VCN)
                                                                          : 0;
    // Dynamic GPUVM BO capability additionally requires debug.phx_vcn_gpuvm (default 0, Stage 1/2).
    const uint64_t vcnGpuVm = (want & PHXN_HELLO_F_VCN_GPUVMB) && owner_->vcnGpuVmEnabled()
                                  ? static_cast<uint64_t>(PHXN_HELLO_F_VCN_GPUVMB)
                                  : 0;
    vcnGranted_ = vcn != 0;
    a->scalarOutput[0] = PHXN_ABI_VERSION | ((want & PHXN_HELLO_F_MINOR) ? static_cast<uint64_t>(PHXN_ABI_MINOR) << 16 : 0) |
                         surfShare | liveDiag | vcn | vcnGpuVm;
    a->scalarOutput[1] = kKextBuild;
    a->scalarOutput[2] = PHXN_MAX_IBS;
    a->scalarOutput[3] = PHXN_VMID;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doQueryInfo(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, 0, sizeof(phxn_info))) return kIOReturnBadArgument;
    const phx::mm::Stats st = table_.stats();
    const phx::mm::Budgets &b = table_.budgets();   // Item 265 P2: the pools this table actually enforces
    const uint64_t visFree = b.visTotal > st.visUsed ? b.visTotal - st.visUsed : 0;
    // tools/build34_uma_stage.py:1104-1140: ask the pool (which re-checks the BAR0/FB alias on demand), then
    // report the combined visible+high heap for mode 2 and the split heaps for mode 1. The GTT cap changes with
    // mode 2 so RADV/NVMTL compute the real ~4 GiB DEVICE_LOCAL heap.
    uint64_t umaHiTotal = 0, umaHiFree = 0;
    int umaMode = 0;
    phxn_info inf;
    bzero(&inf, sizeof(inf));
    inf.abi_version = PHXN_ABI_VERSION;
    inf.kext_build = kKextBuild;
    inf.reserved[2] = PHXN_ABI_MINOR;
    // SURFSHARE is reported only while debug.phx_surfshare is on, matching what HELLO would grant right now. The
    // version is advertised with it; a client that reads 0 falls back to the copy path without probing selector 23.
    const bool ctxHung = owner_->sched().ctxFailClosed() ||
                         (vmid_ != 0 && owner_->sched().isCtxBanned(vmid_));
    const bool devLost = owner_->sched().deviceLostLatch();
    inf.flags = PHXN_INFO_S1B_POSITIVE | PHXN_INFO_NATIVE_BOOT |
                (ctxHung ? PHXN_INFO_HUNG : 0u) |
                (devLost ? PHXN_INFO_DEVICE_LOST : 0u) |
                (owner_->surfShareEnabled() ? PHXN_INFO_SURFSHARE : 0u) |
                (owner_->vcnEnabled() ? PHXN_INFO_VCN : 0u) |
                (owner_->vcnGpuVmEnabled() ? PHXN_INFO_VCN_GPUVMB : 0u);
    // reserved[3] carries the version of whichever additive feature is on. Both SURFSHARE and VCN are version 1,
    // so one word serves both; a client only reads it after the matching PHXN_INFO_* bit.
    inf.reserved[3] = owner_->vcnEnabled() ? PHXN_VCN_ABI
                                           : (owner_->surfShareEnabled() ? PHXN_SURF_SHARE_VERSION : 0u);
    // Phase 2 per-context recovery telemetry in previously unused reserved[4..7] (ABI size 192 B unchanged).
    owner_->sched().ctxTelemetrySummary(vmid_, &inf.reserved[4], &inf.reserved[5],
                                        &inf.reserved[6], &inf.reserved[7]);
    // VCN-TAKEOVER-06: additive VCN pool-bytes exposure in the previously unused reserved[0..1].
    // reserved[1] == PHXN_VCN_POOLS_ABI is the explicit layout/version flag; reserved[0] carries
    // the coherent all-MC arena pool bytes ("phx-vcn-arena-pool-bytes", saturated to uint32).
    // Older userland ignores both words; an older kext leaves them zero so new userland falls back
    // to the ioreg property read. Advertised only while the VCN gate is on.
    if (owner_->vcnEnabled()) {
        const uint64_t coherent = owner_->vcnCoherentPoolBytes();
        inf.reserved[0] = coherent > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(coherent);
        inf.reserved[1] = PHXN_VCN_POOLS_ABI;
    }
    inf.vmid = PHXN_VMID;
    inf.gb_addr_config = 0x00000242u;
    inf.gc_version = (11u << 16) | 1u;
    inf.ring_size_dw = 4096;
    inf.max_ibs = PHXN_MAX_IBS;
    if (owner_->uma().queryHiPool(&umaHiTotal, &umaHiFree, &umaMode)) {
        if (umaMode >= 2) {
            inf.vram_vis_total = b.visTotal + umaHiTotal;
            inf.vram_vis_free = visFree + umaHiFree;
            inf.vram_hi_total = 0;
            inf.vram_hi_free = 0;
            inf.gtt_cap = b.umaFullGttCap;
        } else {
            inf.vram_vis_total = b.visTotal;
            inf.vram_vis_free = visFree;
            inf.vram_hi_total = umaHiTotal;
            inf.vram_hi_free = umaHiFree;
            inf.gtt_cap = b.gttCap;
        }
    } else {
        inf.vram_vis_total = b.visTotal;
        inf.vram_vis_free = visFree;
        inf.vram_hi_total = b.hiTotal;
        inf.vram_hi_free = b.hiTotal > st.hiUsed ? b.hiTotal - st.hiUsed : 0;
        inf.gtt_cap = b.gttCap;
    }
    inf.gtt_used = st.gttUsed;
    inf.gtt_max_bo = b.gttMaxBo;
    inf.pt_cap = phx::vm::kMaxTables;
    inf.pt_used = vmid_ ? owner_->spaceTablesUsed(vmid_) : 0;
    inf.seq_emitted = emitted_;
    inf.seq_retired = owner_->gpuReady() ? owner_->gpuRetired() : emitted_;
    inf.va_low_first = 0x10000;
    inf.va_low_last = 0x7FFFFFFFFFFFull;
    inf.va_high_first = 0xFFFF800000000000ull;
    inf.va_high_last = 0xFFFFFFFFFFFFFFFFull;
    inf.max_bos = PHXN_MAX_BOS;
    inf.fence_slots = PHXN_FENCE_SLOTS;
    bcopy(&inf, a->structureOutput, sizeof(inf));
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doTopology(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, 0, sizeof(phx_topology))) return kIOReturnBadArgument;
    const phx_topology *p = owner_->capturedTopology();
    if (!p) return kIOReturnUnsupported;
    bcopy(p, a->structureOutput, sizeof(*p));
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doReadRegs(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 3 || a->scalarOutputCount != 0 || a->structureInputSize != 0) return kIOReturnBadArgument;
    const uint64_t count = a->scalarInput[1];
    if (count < 1 || count > 16 || a->scalarInput[2] != 0xFFFFFFFFull || a->structureOutputSize != count * 4 ||
        a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    const uint64_t first = a->scalarInput[0];
    const bool tsc = first >= 0x16a2d && first + count <= 0x16a2d + 2;   // SMUIO GOLDEN_TSC: every client
    if (!privileged_ && !tsc) return kIOReturnNotPrivileged;
    // A BAR0 read behind a parked GFX must wake it first (default off: no lock, no traffic).
    PhxBringup::GfxoffGuard hold(owner_);
    if (!hold.ok) return kIOReturnBusy;
    return owner_->readRegs(static_cast<uint32_t>(first), static_cast<uint32_t>(count),
                            static_cast<uint32_t *>(a->structureOutput));
}

IOReturn IOAccelPhxNativeClient::doBoCreate(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 4, sizeof(phxn_gem_create_in), 0)) return kIOReturnBadArgument;
    const phxn_gem_create_in *in = static_cast<const phxn_gem_create_in *>(a->structureInput);
    if (in->bo_size == 0) return kIOReturnBadArgument;
    const uint64_t align = in->alignment;
    if (align && ((align & (align - 1)) || align > (2ull << 20))) return kIOReturnBadArgument;
    const uint64_t d = in->domains, f = in->domain_flags;
    if (d == 0 || (d & ~static_cast<uint64_t>(PHX_AMDGPU_GEM_DOMAIN_GTT | PHX_AMDGPU_GEM_DOMAIN_VRAM)))
        return kIOReturnUnsupported;
    if (f & (PHX_AMDGPU_GEM_CREATE_ENCRYPTED | PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9 | PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE))
        return kIOReturnUnsupported;
    phx::mm::BoCreateIn bcin{in->bo_size, in->alignment, in->domains, in->domain_flags};
    phx::mm::BoHandle h{};
    uint64_t size = 0;
    uint32_t domain = 0, bits = 0;
    const phx::Status r = table_.create(bcin, &h, &size, &domain, &bits);
    if (r != phx::Status::Ok) return statusToIor(r);
    a->scalarOutput[0] = phx::mm::toUserspace(h);
    a->scalarOutput[1] = size;
    a->scalarOutput[2] = domain;
    a->scalarOutput[3] = bits;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doBoFree(IOExternalMethodArguments *a) {
    if (!shape(a, 1, 0, 0, 0)) return kIOReturnBadArgument;
    // Freeing a mapped BO unmaps its PTEs and issues a GCVM TLB flush (GC MMIO) when bound to a HW VMID.
    // Take GfxoffGuard BEFORE BoTable::lock() (both rank Client); default-off fast path is lock-free.
    PhxBringup::GfxoffGuard gfx(owner_);
    if (!gfx.ok) return kIOReturnBusy;
    const phx::Status r = table_.free(static_cast<uint32_t>(a->scalarInput[0]), table_.lastSeq());
    return statusToIor(r);
}

IOReturn IOAccelPhxNativeClient::doBoImportHost(IOExternalMethodArguments *a) {
    if (!shape(a, 4, 4, 0, 0)) return kIOReturnBadArgument;
    const uint64_t va = a->scalarInput[0], size = a->scalarInput[1];
    if (!va || !size || (va & 4095) || (size & 4095) || a->scalarInput[2] || a->scalarInput[3] || !task_)
        return kIOReturnBadArgument;
    phx::mm::BoHandle h{};
    const phx::Status r = table_.importHost(va, size, task_, &h);
    if (r != phx::Status::Ok) return statusToIor(r);
    a->scalarOutput[0] = phx::mm::toUserspace(h);
    a->scalarOutput[1] = size;
    a->scalarOutput[2] = 0;
    a->scalarOutput[3] = 0;
    return kIOReturnSuccess;
}

// Item 265 P1: a rate-limited, bounded refusal line for doGemVa so a future allocation/map refusal names the exact
// sub-reason (op, handle, VA, size, offset, flags, status) instead of vanishing. First 16 and every 1024th after.
static void gemVaRefusedLog(phx_os_ctx *os, const phxn_gem_va *v, IOReturn ior, int32_t status, const char *why) {
    static volatile int32_t logs;
    const int32_t n = __atomic_fetch_add(&logs, 1, __ATOMIC_RELAXED);
    if (n >= 16 && (n & 1023) != 0) return;
    phx_os_log(os, PHX_OS_LOG_ERROR,
               "v2: gemva refused (%s): op=%u handle=%u va=0x%llx size=%llu off=%llu flags=0x%x status=%d ior=0x%x pid=%d",
               why, static_cast<unsigned>(v->operation), static_cast<unsigned>(v->handle),
               static_cast<unsigned long long>(v->va_address), static_cast<unsigned long long>(v->map_size),
               static_cast<unsigned long long>(v->offset_in_bo), static_cast<unsigned>(v->flags), status,
               static_cast<unsigned>(ior), static_cast<int>(proc_selfpid()));
}

IOReturn IOAccelPhxNativeClient::doGemVa(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, sizeof(phxn_gem_va), 0)) return kIOReturnBadArgument;
    const phxn_gem_va *v = static_cast<const phxn_gem_va *>(a->structureInput);
    if (v->_pad || v->vm_timeline_point || v->vm_timeline_syncobj_out || v->num_syncobj_handles ||
        v->input_fence_syncobj_handles)
        return kIOReturnBadArgument;
    if (v->handle == 0 || (v->flags & PHX_AMDGPU_VM_PAGE_PRT)) return kIOReturnUnsupported;
    if (v->operation == PHX_AMDGPU_VA_OP_CLEAR || v->operation == PHX_AMDGPU_VA_OP_REPLACE) return kIOReturnUnsupported;
    if (v->operation != PHX_AMDGPU_VA_OP_MAP && v->operation != PHX_AMDGPU_VA_OP_UNMAP) return kIOReturnBadArgument;
    if (!vaCanonical(v->va_address)) {
        gemVaRefusedLog(owner_->osCtx(), v, kIOReturnBadArgument, -1, "non-canonical VA");
        return kIOReturnBadArgument;
    }
    // RC3: a MAP is refused while the GPU is not ready. The old code skipped ensureVmid/prepareSpace and still
    // fell through to table_.map, recording a VA range with vmid_ == 0 -- no page tables behind it, yet
    // ibCovered() then vouched for the range on a later submit. The live doGemVa has the same hole (it records
    // maps[] and skips vmMap); the v2 shell refuses instead of keeping a mapping the GPU cannot see.
    if (v->operation == PHX_AMDGPU_VA_OP_MAP && !owner_->gpuReady()) {
        gemVaRefusedLog(owner_->osCtx(), v, kIOReturnNotReady, 0, "gpu not ready");
        return kIOReturnNotReady;
    }
    // A MAP also needs the device awake: arming a first frame against page tables built while the mappings were
    // not proven back is exactly the premature first frame the power lifecycle must refuse. UNMAP stays allowed
    // so a client can still tear down.
    if (v->operation == PHX_AMDGPU_VA_OP_MAP && !owner_->powerAwake()) {
        gemVaRefusedLog(owner_->osCtx(), v, kIOReturnNotReady, 0, "device asleep");
        return kIOReturnNotReady;
    }
    if (v->operation == PHX_AMDGPU_VA_OP_MAP && owner_->sched().deviceLostLatch()) {
        gemVaRefusedLog(owner_->osCtx(), v, kIOReturnAborted, 0, "device lost latched");
        return kIOReturnAborted;
    }
    // Count a MAP against a suspend exactly like SUBMIT: without this, a mapping that arrived during the drain
    // could still mutate page tables while the blocks were being parked. Bounded so a terminal ResumeFailed
    // cannot wedge the caller.
    GateGuard mapGate;
    if (v->operation == PHX_AMDGPU_VA_OP_MAP && !mapGate.enter(owner_->pmGate(), kAdmissionWaitNs))
        return kIOReturnNotReady;
    // Serialize the whole page-table mutation of this client (prepare + map/unmap walk), not only the prepare:
    // prepareRange allocates with no mutex held, and a second doGemVa thread walking the same Space would race
    // the chunk/reserved publication (RC4).
    if (!beginGemVa()) return kIOReturnNoResources;
    IOReturn ret = kIOReturnSuccess;
    {
        // MAP/UNMAP on a bound context flushes the GCVM L2/L1 TLB (registers 0x291C/0x292E inside GC):
        // wake GFX before BoTable::lock() (rank Client) so Gfxoff::disallow() never violates lock rank
        // and no TLB invalidation write lands on a parked GC power domain. Default off: lock-free no-op.
        PhxBringup::GfxoffGuard gfx(owner_);
        if (!gfx.ok) {
            ret = kIOReturnBusy;
        } else if (v->operation == PHX_AMDGPU_VA_OP_MAP) {
            if (!ensureVmid()) {
                ret = kIOReturnNoResources;
                gemVaRefusedLog(owner_->osCtx(), v, ret, 0, "no vmid");
            } else {
                const phx::Status pr = owner_->spacePrepare(vmid_, v->va_address & phx::vm::kVaMask, v->map_size);
                const phx::Status mr = pr == phx::Status::Ok
                                           ? table_.map(v->handle, v->va_address, v->offset_in_bo, v->map_size,
                                                        v->flags, v->operation)
                                           : pr;
                ret = statusToIor(mr);
                if (ret != kIOReturnSuccess)
                    gemVaRefusedLog(owner_->osCtx(), v, ret, static_cast<int32_t>(mr),
                                    pr == phx::Status::Ok ? "map refused" : "page tables");
            }
        } else {
            const phx::Status mr = table_.map(v->handle, v->va_address, v->offset_in_bo, v->map_size, v->flags,
                                              v->operation);
            ret = statusToIor(mr);
            if (ret != kIOReturnSuccess)
                gemVaRefusedLog(owner_->osCtx(), v, ret, static_cast<int32_t>(mr), "unmap refused");
        }
    }
    endGemVa();
    return ret;
}

IOReturn IOAccelPhxNativeClient::doCtx(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, sizeof(phxn_ctx), sizeof(phxn_ctx))) return kIOReturnBadArgument;
    phxn_ctx in, out;
    bcopy(a->structureInput, &in, sizeof(in));
    bzero(&out, sizeof(out));
    if (in.op == PHX_AMDGPU_CTX_OP_ALLOC_CTX) {
        uint32_t id = 1;
        while (id <= PHXN_MAX_CTX && ctx_[id]) id++;
        if (id > PHXN_MAX_CTX) return kIOReturnNoResources;
        ctx_[id] = true;
        out.op = id;
    } else if (in.op == PHX_AMDGPU_CTX_OP_FREE_CTX) {
        if (in.ctx_id == 0 || in.ctx_id > PHXN_MAX_CTX || !ctx_[in.ctx_id]) return kIOReturnNotFound;
        ctx_[in.ctx_id] = false;
    } else if (in.op == PHX_AMDGPU_CTX_OP_QUERY_STATE2) {
        if (in.ctx_id != 0 && (in.ctx_id > PHXN_MAX_CTX || !ctx_[in.ctx_id])) return kIOReturnNotFound;
        out.op = PHX_AMDGPU_CTX_OP_QUERY_STATE2;
        out.ctx_id = in.ctx_id;
        out.flags = owner_->sched().ctxQueryState2Flags(vmid_);
        out.priority = static_cast<int32_t>(ctxRole_);
    } else {
        return kIOReturnBadArgument;
    }
    bcopy(&out, a->structureOutput, sizeof(out));
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doSubmit(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureOutputSize != 0 ||
        a->structureInputDescriptor || a->structureInputSize < 64 || a->structureInputSize > 32 + 32 * PHXN_MAX_IBS)
        return kIOReturnBadArgument;
    const uint8_t *in = static_cast<const uint8_t *>(a->structureInput);
    phxn_cs_in h;
    bcopy(in, &h, sizeof(h));
    if (h.abi != PHXN_ABI_VERSION || h.num_ibs < 1 || h.num_ibs > PHXN_MAX_IBS ||
        a->structureInputSize != sizeof(h) + h.num_ibs * sizeof(phxn_cs_ib) || h.reserved != 0 ||
        (h.flags & ~PHXN_CS_HAS_FENCE))
        return kIOReturnBadArgument;
    if (h.ctx_id == 0 || h.ctx_id > PHXN_MAX_CTX || !ctx_[h.ctx_id]) return kIOReturnNotFound;
    // No GPU work is admitted while the device is asleep or a wake did not prove it back. This is checked BEFORE
    // the gpuReady branch so the CPU-simulated path cannot mint a successful sequence for a fenced device either:
    // the first frame after a sleep must be armed against a device whose mappings were actually restored.
    if (!owner_->powerAwake()) return kIOReturnNotReady;

    uint64_t va[PHXN_MAX_IBS];
    uint32_t dw[PHXN_MAX_IBS];
    bool gfx = false;
    for (uint32_t i = 0; i < h.num_ibs; i++) {
        phxn_cs_ib ib;
        bcopy(in + sizeof(h) + i * sizeof(ib), &ib, sizeof(ib));
        if (ib._pad || (ib.ip_type != PHX_AMDGPU_HW_IP_GFX && ib.ip_type != PHX_AMDGPU_HW_IP_COMPUTE) ||
            ib.ip_instance != 0 || ib.ring != 0)
            return kIOReturnBadArgument;
        if (ib.ib_bytes == 0 || (ib.ib_bytes & 3) || ib.ib_bytes > 0xFFFFFu * 4) return kIOReturnBadArgument;
        if (!vaCanonical(ib.va_start) || (ib.va_start & 3)) return kIOReturnBadArgument;
        if (ib.flags & (PHX_AMDGPU_IB_FLAG_CE | PHX_AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID | PHX_AMDGPU_IB_FLAGS_SECURE |
                        PHX_AMDGPU_IB_FLAG_EMIT_MEM_SYNC))
            return kIOReturnUnsupported;
        if (ib.flags & ~static_cast<uint32_t>(PHX_AMDGPU_IB_FLAG_PREAMBLE | PHX_AMDGPU_IB_FLAG_PREEMPT |
                                              PHX_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE))
            return kIOReturnBadArgument;
        table_.lock();
        const bool covered = table_.ibCovered(ib.va_start, ib.ib_bytes);
        table_.unlock();
        if (!covered) return kIOReturnBadArgument;
        va[i] = ib.va_start & phx::vm::kVaMask;
        dw[i] = ib.ib_bytes / 4;
        if (i == 0) gfx = ib.ip_type == PHX_AMDGPU_HW_IP_GFX;
    }

    bool haveFence = false;
    if (h.flags & PHXN_CS_HAS_FENCE) {
        table_.lock();
        const phx::mm::Bo *fb = table_.lookupUserspace(h.fence_handle);
        const bool found = fb != nullptr;
        const bool ok = found && fb->kva && !(h.fence_offset & 7) &&
                        static_cast<uint64_t>(h.fence_offset) + 8 <= fb->size;
        table_.unlock();
        if (!ok) return found ? kIOReturnBadArgument : kIOReturnNotFound;
        haveFence = true;
    } else if (h.fence_handle || h.fence_offset) {
        return kIOReturnBadArgument;
    }

    GateGuard gate;
    if (owner_->gpuReady() && !gate.enter(owner_->pmGate(), kAdmissionWaitNs)) return kIOReturnNotReady;
    flushBos();
    if (owner_->gpuReady()) {
        // Item 265: a latched device-lost refuses new work cleanly (kIOReturnAborted -> DEVICE_LOST in the
        // winsys) instead of enqueueing onto dead hardware; Scheduler::submit enforces the same latch.
        if (owner_->sched().deviceLostLatch()) return kIOReturnAborted;
        if (!ensureVmid()) return kIOReturnNoResources;
        // GFXOFF hold for the ring submission only: the scheduler takes gpuLock (rank Gpu) under it. Released
        // before the BoTable bookkeeping below, whose lock is rank Client (same rank as the controller's).
        phx::sched::Ticket t{};
        phx::Status r = phx::Status::NotReady;
        {
            PhxBringup::GfxoffGuard hold(owner_);
            if (!hold.ok) return kIOReturnBusy;   // fail closed: never emit into a ring behind a parked GFX
            r = owner_->sched().submit(vmid_, gfx, va, dw, h.num_ibs, &t, proc_selfpid());
        }
        if (r != phx::Status::Ok) {
            // Fast-reject of a banned or fail-closed context returns kIOReturnAborted (-EIO in userspace) so
            // RADV / NVMTL immediately observes a hard context ban without touching the ring.
            if (r == phx::Status::Faulted && owner_->sched().isCtxBanned(vmid_))
                return kIOReturnAborted;
            return statusToIor(r);
        }
        emitted_ = t.seq;
        noteTicket(t.seq, t.generation);
        // Bind this exact ticket to the writable shared backing(s) this connection has mapped in this VMID at the
        // moment of submission. ARM later requires the binding, so a ticket from before the import/release (or
        // from another VMID/connection) cannot arm a version of that plane.
        table_.noteSubmitShared(t.seq, vmid_);
        table_.setLastSeq(t.seq);
        owner_->vmidNoteSeq(vmid_, t.seq);
        if (haveFence) {
            pendFenceHandle_ = h.fence_handle;
            pendFenceOffset_ = h.fence_offset;
            pendFenceSeq_ = t.seq;
        }
        a->scalarOutput[0] = t.seq;
        return kIOReturnSuccess;
    }
    const uint64_t seq = ++emitted_;
    if (haveFence) writePendingFence(seq);
    a->scalarOutput[0] = seq;
    return kIOReturnSuccess;
}

// Only a successful Scheduler::submit records a ticket. The CPU-simulated submit path (no GPU) never calls this,
// so an ARM naming its counter value is refused: a version can never be fenced on work that never ran.
void IOAccelPhxNativeClient::noteTicket(uint64_t seq, uint32_t generation) {
    const uint32_t slot = __atomic_fetch_add(&recentPos_, 1u, __ATOMIC_RELAXED) % kRecentTickets;
    __atomic_store_n(&recentSeq_[slot], seq, __ATOMIC_RELAXED);
    __atomic_store_n(&recentGen_[slot], generation, __ATOMIC_RELAXED);
}

bool IOAccelPhxNativeClient::recentTicket(uint64_t seq, uint32_t *generationOut) const {
    if (!seq) return false;
    for (uint32_t i = 0; i < kRecentTickets; i++) {
        if (__atomic_load_n(&recentSeq_[i], __ATOMIC_RELAXED) == seq) {
            if (generationOut) *generationOut = __atomic_load_n(&recentGen_[i], __ATOMIC_RELAXED);
            return true;
        }
    }
    return false;
}

void IOAccelPhxNativeClient::writePendingFence(uint64_t seq) {
    table_.lock();
    phx::mm::Bo *fb = table_.lookupUserspace(pendFenceHandle_);
    if (fb && fb->kva && static_cast<uint64_t>(pendFenceOffset_) + 8 <= fb->size) {
        bcopy(&seq, fb->kva + pendFenceOffset_, 8);
        phx_os_cache_maint(owner_->osCtx(), PHX_OS_CACHE_FLUSH_LINE, fb->kva + pendFenceOffset_, 8);
    }
    pendFenceSeq_ = 0;
    table_.unlock();
}

IOReturn IOAccelPhxNativeClient::doWaitSeq(IOExternalMethodArguments *a) {
    if (!hello_) return kIOReturnNotReady;
    // A wait cannot make progress against a device that is asleep or failed to resume; answer instead of spinning
    // (or reading a retired counter the wake has not restored yet).
    if (!owner_->powerAwake()) return kIOReturnNotReady;
    if (!shape(a, 3, 3, 0, 0)) return kIOReturnBadArgument;
    uint64_t target = a->scalarInput[0];
    const uint64_t em = emitted_;
    if (target == PHXN_SEQ_LAST) target = em;
    if (target > em) return kIOReturnBadArgument;
    if (owner_->gpuReady()) {
        // Item 265: a latched device-lost is reported at once; a wait over dropped work must never read the
        // restarted fence as completion (the 2026-12-23 10:56/13:02 false VK_SUCCESS -> 1 s witness miss path).
        if (owner_->sched().deviceLostLatch()) return kIOReturnAborted;
        uint64_t timeout = a->scalarInput[1];
        if (timeout > PHXN_WAIT_CAP_NS) timeout = PHXN_WAIT_CAP_NS;
        const uint64_t start = phx_os_time_ns(owner_->osCtx());
        uint64_t retired = owner_->gpuRetired();
        bool aborted = false, timedOut = false;
        // The exact ticket this connection submitted for `target`, when the per-connection ticket ring still
        // remembers its generation. Its generation decides whether the ticket was dropped by a reset (Faulted),
        // completed before one (Ok) or is still running (Busy); the shared fence alone cannot tell those apart.
        uint32_t gen = 0;
        const bool haveTicket = recentTicket(target, &gen);
        phx::sched::Ticket tk{};
        tk.seq = target;
        tk.generation = gen;
        for (;;) {
            const uint64_t ep = owner_->sched().progressEpochRead();
            if (owner_->sched().deviceLostLatch()) { aborted = true; break; }
            if (haveTicket) {
                const phx::Status r = owner_->sched().resultLockFree(tk);
                if (r == phx::Status::Ok) { retired = owner_->gpuRetired(); break; }
                if (r == phx::Status::Faulted) { aborted = true; break; }
                if (r == phx::Status::StaleHandle) {
                    // Generation changed (or older than the lock-free horizon): take the exact cold answer.
                    // doWaitSeq holds no lock, and result() only scans the history under gpuLock.
                    const phx::Status c = owner_->sched().result(tk);
                    if (c == phx::Status::Ok) { retired = owner_->gpuRetired(); break; }
                    if (c != phx::Status::Busy) { aborted = true; break; }   // Faulted / StaleHandle: lost or unknown
                }
                // Busy: the submission is genuinely still on the ring.
            } else {
                // Older than the ticket ring: its generation is unknown. A sequence the lost history still names
                // is dropped work; otherwise the monotonic retired watermark is the only remaining evidence.
                if (owner_->sched().lostSeq(target)) { aborted = true; break; }
                retired = owner_->gpuRetired();
                if (retired >= target) break;
            }
            const uint64_t elapsed = phx_os_time_ns(owner_->osCtx()) - start;
            if (timeout == 0 || elapsed >= timeout) { timedOut = timeout != 0; break; }
            (void)owner_->sched().waitForProgress(ep, timeout ? timeout - elapsed : 0);
        }
        if (aborted) return kIOReturnAborted;   // dropped/lost generation: RADV/native transport -> DEVICE_LOST
        if (retired >= target) {
            flushBos();
            if (pendFenceSeq_ && pendFenceSeq_ <= retired) writePendingFence(pendFenceSeq_);
        } else if (timedOut) {
            // A client-observed wait TIMEOUT (the RADV VK_TIMEOUT path): retain it as the first fault, once, if
            // the queue's own fence still says this sequence has not finished. A zero-timeout call is a query,
            // not a failed submission, and never captures. Failure path only, never per submit.
            owner_->noteWaitTimeout(target, proc_selfpid());
        }
        a->scalarOutput[0] = retired < target;
        a->scalarOutput[1] = retired;
        a->scalarOutput[2] = em;
        return kIOReturnSuccess;
    }
    a->scalarOutput[0] = 0;
    a->scalarOutput[1] = em;
    a->scalarOutput[2] = em;
    return kIOReturnSuccess;
}

// ---- selectors 120..125: the non-root VCN 4.0.2 decode path ------------------------------------------------------
// The client never learns the Device's handle, a ring address or an opcode: it names a connection-local handle, and
// the kernel wraps its own GPUVM IB in the MMHUB VM-flush + INDIRECT_BUFFER + FENCE packets. The kernel ring, the
// fence page, the stack/context/fw_shared and the VCN context live in VMID 0 and are never mapped into this client.
uint32_t IOAccelPhxNativeClient::vcnDevOf(uint32_t localHandle) const {
    return (localHandle >= 1 && localHandle <= PHXN_VCN_MAX_CTX) ? vcnHandles_[localHandle] : 0;
}

uint32_t IOAccelPhxNativeClient::vcnLocalAlloc(uint32_t devHandle, bool coherent, bool gpuVmBo) {
    if (!devHandle) return 0;
    for (uint32_t i = 1; i <= PHXN_VCN_MAX_CTX; i++) {
        if (vcnHandles_[i] == 0) {
            vcnHandles_[i] = devHandle;
            vcnCoherent_[i] = coherent;
            vcnGpuVmBo_[i] = gpuVmBo;
            return i;
        }
    }
    return 0;
}

void IOAccelPhxNativeClient::vcnLocalFree(uint32_t devHandle) {
    for (uint32_t i = 1; i <= PHXN_VCN_MAX_CTX; i++)
        if (vcnHandles_[i] == devHandle) {
            vcnHandles_[i] = 0;
            vcnCoherent_[i] = false;
            vcnGpuVmBo_[i] = false;
        }
}

IOReturn IOAccelPhxNativeClient::doVcnCtx(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled()) return kIOReturnUnsupported;
    if (!shape(a, 0, 0, sizeof(phxn_vcn_ctx_in), sizeof(phxn_vcn_ctx_out))) return kIOReturnBadArgument;
    phxn_vcn_ctx_in in;
    bzero(&in, sizeof(in));
    bcopy(a->structureInput, &in, sizeof(in));
    phxn_vcn_ctx_out out;
    bzero(&out, sizeof(out));

    if (in.op == PHXN_VCN_OP_RELEASE) {
        const uint32_t local = in.handle;
        const uint32_t dev = vcnDevOf(local);
        if (!dev) return kIOReturnNotFound;
        in.handle = dev;
        phx::vcn::CtxInfo none{};
        const phx::Status r = owner_->vcn().create(connId_, in, none, privileged_, debugAllowed(), nullptr, &out);
        if (r == phx::Status::Ok) vcnLocalFree(dev);
        out.handle = local;
        bcopy(&out, a->structureOutput, sizeof(out));
        return statusToIor(r);
    }

    // CREATE needs this connection's GPUVM page-directory base: the same Space allocation path GEMVA uses, so a
    // VCN context can only exist for a client whose buffers the GPU can see.
    //
    // The MMHUB 3.0.1 VMIDs 8..15 the VCN engine translates through are a SEPARATE hardware hub from the GCVM
    // VMIDs 8..15 that VmidLender::bind() lends in doSubmit; PhxAMDFB zero-copy uses MMHUB VMIDs 1..4 only and
    // nobody else owns 8..15. A VCN-only client never submits GFX/Compute work, so sp->hw is 0 forever and the old
    // `sp->hw` check made every VCN_CTX CREATE fail with kIOReturnNoResources (0xe00002be). Do not read sp->hw:
    // pass vmid 0 and let the Device assign the context its own MMHUB VMID 8..15.
    //
    // A coherent all-MC context (PHXN_VCN_F_COHERENT_MC) is different: it runs as vmid 0 inside a kernel-owned
    // VRAM arena and has no GPUVM Space at all. It must not bind this connection's GCVM identity or prepare a page
    // table, and CtxInfo stays all-zero -- Device::create() rejects a non-zero pageTableBase in this mode.
    if (!owner_->powerAwake()) return kIOReturnNotReady;
    const bool coherentCtx = (in.flags & PHXN_VCN_F_COHERENT_MC) != 0;
    const bool gpuVmBoCtx = (in.flags & PHXN_VCN_F_GPUVM_BO) != 0;
    phx::vcn::CtxInfo info{};
    info.vmid = 0;   // GPUVM mode: Device-assigned MMHUB VMID 8..15; coherent mode: vmid 0
    info.pid = static_cast<uint32_t>(proc_selfpid());
    if (!coherentCtx) {
        if (gpuVmBoCtx) {
            // Dynamic VCN GPUVM: no client GCVM Space and no arena; the Device supplies the shared kernel VCN
            // page-table root and requires pageTableBase 0 (like coherent). Gate failure is returned by create().
            info.pageTableBase = 0;
        } else {
            if (!ensureVmid()) return kIOReturnNotReady;
            phx::vm::Space *sp = owner_->space(vmid_);
            if (!sp) return kIOReturnNoResources;
            if (!sp->rootPhys) {
                const phx::Status pr = owner_->spacePrepare(vmid_, 0x10000ull, phx::vm::kPageBytes);
                if (pr != phx::Status::Ok) return statusToIor(pr);
            }
            if (!sp->rootPhys) return kIOReturnNoResources;
            info.pageTableBase = sp->rootPhys;
        }
    } else {
        info.pageTableBase = 0;   // coherent all-MC: no page table (the Device rejects a non-zero base)
    }

    // Powering the VCN up (SMU + DPG boot) is device work a suspend must drain, not race.
    GateGuard gate;
    if (!gate.enter(owner_->pmGate(), kAdmissionWaitNs)) return kIOReturnNotReady;
    uint32_t dev = 0;
    const phx::Status r = owner_->vcn().create(connId_, in, info, privileged_, debugAllowed(), &dev, &out);
    if (r != phx::Status::Ok) {
        bcopy(&out, a->structureOutput, sizeof(out));
        return statusToIor(r);
    }
    // The Device reports which address-space mode it actually created. A coherent all-MC context has no GPUVM
    // Space, so doVcnSubmit must skip the VA-side covered check; latch the mode with the local handle.
    const bool coherent = (out.reserved & PHXN_VCN_CTX_F_MC_ARENA) != 0;
    const bool gpuVmBo = (out.reserved & PHXN_VCN_CTX_F_GPUVM_BO) != 0;
    const uint32_t local = vcnLocalAlloc(dev, coherent, gpuVmBo);
    if (!local) {
        (void)owner_->vcn().release(connId_, dev);   // the Device's per-connection cap is 8; never leak the slot
        return kIOReturnNoResources;
    }
    out.handle = local;
    bcopy(&out, a->structureOutput, sizeof(out));
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doVcnCtxRelease(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled()) return kIOReturnUnsupported;
    if (!shape(a, 1, 1, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
    const uint32_t local = static_cast<uint32_t>(a->scalarInput[0]);
    const uint32_t dev = vcnDevOf(local);
    if (!dev) return kIOReturnNotFound;
    const phx::Status r = owner_->vcn().release(connId_, dev);
    if (r == phx::Status::Ok) vcnLocalFree(dev);
    a->scalarOutput[0] = static_cast<uint64_t>(static_cast<uint32_t>(r));
    return statusToIor(r);
}

IOReturn IOAccelPhxNativeClient::doVcnSubmit(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled()) return kIOReturnUnsupported;
    if (!shape(a, 0, 0, sizeof(phxn_vcn_submit_in), sizeof(phxn_vcn_submit_out))) return kIOReturnBadArgument;
    phxn_vcn_submit_in in;
    bzero(&in, sizeof(in));
    bcopy(a->structureInput, &in, sizeof(in));
    const uint32_t dev = vcnDevOf(in.handle);
    if (!dev) return kIOReturnNotFound;
    const bool coherent = vcnCoherent_[in.handle] || vcnGpuVmBo_[in.handle];
    in.handle = dev;
    if (!owner_->powerAwake()) return kIOReturnNotReady;
    // Default GPUVM mode: the IB must be inside an EXEC mapping this connection recorded, exactly like doSubmit.
    // The Device then emits the VM-flush prefix + INDIRECT_BUFFER(vmid, in.ib_va). A coherent all-MC context owns no
    // GPUVM Space: skip the VA-side check and let the Device bounds-check the MC address against its arena; the
    // packet is emitted with vmid 0 and no prefix, the proven vcndecode --live shape.
    bool covered = true;
    if (!coherent) {
        table_.lock();
        covered = table_.ibCovered(in.ib_va & phx::vm::kVaMask, static_cast<uint64_t>(in.ib_dwords) * 4u);
        table_.unlock();
    }
    GateGuard gate;
    if (!gate.enter(owner_->pmGate(), kAdmissionWaitNs)) return kIOReturnNotReady;
    phxn_vcn_submit_out out;
    bzero(&out, sizeof(out));
    const phx::Status r = owner_->vcn().submit(connId_, in, covered, owner_->powerAwake(), &out);
    bcopy(&out, a->structureOutput, sizeof(out));
    return statusToIor(r);
}

IOReturn IOAccelPhxNativeClient::doVcnWait(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled()) return kIOReturnUnsupported;
    if (!shape(a, 0, 0, sizeof(phxn_vcn_wait_in), sizeof(phxn_vcn_wait_out))) return kIOReturnBadArgument;
    phxn_vcn_wait_in in;
    bzero(&in, sizeof(in));
    bcopy(a->structureInput, &in, sizeof(in));
    const uint32_t dev = vcnDevOf(in.handle);
    if (!dev) return kIOReturnNotFound;
    in.handle = dev;
    phxn_vcn_wait_out out;
    bzero(&out, sizeof(out));
    const phx::Status r = owner_->vcn().wait(connId_, in, owner_->powerAwake(), &out);
    bcopy(&out, a->structureOutput, sizeof(out));
    return statusToIor(r);
}

IOReturn IOAccelPhxNativeClient::doVcnStats(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled()) return kIOReturnUnsupported;
    if (!shape(a, 1, 0, 0, sizeof(phxn_vcn_stats_out)) || a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    const uint32_t local = static_cast<uint32_t>(a->scalarInput[0]);
    uint32_t dev = 0;
    if (local) {
        dev = vcnDevOf(local);
        if (!dev) return kIOReturnNotFound;
    }
    phxn_vcn_stats_out out;
    bzero(&out, sizeof(out));
    owner_->vcn().stats(connId_, dev, &out);
    // VCN-TAKEOVER-06: additive dynamic VCN GPUVM pool budget ("phx-vcn-gpuvm-pool-bytes") in the
    // reserved tail (0 = unavailable / older kernel). Only read by a client that saw
    // PHXN_VCN_POOLS_ABI in QUERYINFO reserved[1]; older userland ignores it.
    out.reserved = owner_->vcnGpuVmPoolBytes();
    bcopy(&out, a->structureOutput, sizeof(out));
    return kIOReturnSuccess;
}

// Selector 126: fill or read one coherent all-MC context's VRAM arena. The kernel copies at most one page per call;
// the client issues consecutive offsets. Only a coherent-MC context accepts it (the Device decides), the handle is
// the connection-local one exactly like the other VCN selectors, and no kernel address is exposed. This is the
// unprivileged replacement for the root-only debug VRAM read/write the vcndecode --live tool uses.
IOReturn IOAccelPhxNativeClient::doVcnArena(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled()) return kIOReturnUnsupported;
    if (!shape(a, 0, 0, sizeof(phxn_vcn_arena_io), sizeof(phxn_vcn_arena_io))) return kIOReturnBadArgument;
    // Work in place: a 1056-byte struct cannot sit on a kext stack (-Wframe-larger-than=1024), and the shape check
    // above already guarantees both buffers are a whole struct. Reading the client's input and writing the reply
    // into the caller's structureOutput keeps the copy bounded with no kernel address exposed.
    const phxn_vcn_arena_io *in = static_cast<const phxn_vcn_arena_io *>(a->structureInput);
    phxn_vcn_arena_io *out = static_cast<phxn_vcn_arena_io *>(a->structureOutput);
    for (uint32_t i = 0; i < 4; i++)
        if (in->reserved[i] != 0) return kIOReturnBadArgument;
    if (in->direction > 1 || in->bytes == 0 || in->bytes > PHXN_VCN_ARENA_IO_MAX || (in->offset & 3u))
        return kIOReturnBadArgument;
    const uint32_t dev = vcnDevOf(in->handle);
    if (!dev) return kIOReturnNotFound;
    if (!owner_->powerAwake()) return kIOReturnNotReady;
    const uint32_t handle = in->handle, direction = in->direction, offset = in->offset, bytes = in->bytes;
    const bool toArena = direction != 0;
    bzero(out, sizeof(*out));   // never hand back stale kernel bytes, including for a write-only call
    uint32_t done = 0;
    const phx::Status r =
        owner_->vcn().arenaIo(connId_, dev, offset, toArena ? const_cast<uint8_t *>(in->data) : out->data, bytes,
                              toArena, &done);
    out->handle = handle;
    out->direction = direction;
    out->offset = offset;
    out->bytes = done;
    out->reserved[0] = static_cast<uint32_t>(r);
    return statusToIor(r);
}

// Selector 127: one bulk copy between this connection's own Sys BO and one coherent-MC context's VRAM arena. The BO
// is resolved and PINNED under the BoTable lock only and the lock is dropped before the Device is entered: the
// BoTable lock (rank Client) must never nest with the Device's unranked lock. While pinned the BO cannot be freed,
// so the copy cannot outlive its backing even if another thread of this connection calls BOFREE (it answers Busy).
IOReturn IOAccelPhxNativeClient::doVcnBulk(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled()) return kIOReturnUnsupported;
    if (!shape(a, 0, 0, sizeof(phxn_vcn_bulk_io), sizeof(phxn_vcn_bulk_io))) return kIOReturnBadArgument;
    phxn_vcn_bulk_io in;
    bzero(&in, sizeof(in));
    bcopy(a->structureInput, &in, sizeof(in));
    phxn_vcn_bulk_io out;
    bzero(&out, sizeof(out));
    out.handle = in.handle;
    out.op = in.op;
    out.bo_handle = in.bo_handle;
    out.bytes = in.bytes;
    out.arena_offset = in.arena_offset;
    out.bo_offset = in.bo_offset;
    const auto reply = [&](phx::Status s, uint32_t copied, IOReturn ior) {
        out.status = static_cast<uint32_t>(s);
        out.copied = copied;
        bcopy(&out, a->structureOutput, sizeof(out));
        return ior;
    };
    if ((in.op != PHXN_VCN_BULK_BO_TO_ARENA && in.op != PHXN_VCN_BULK_ARENA_TO_BO) || in.bytes == 0 ||
        in.bytes > PHXN_VCN_BULK_IO_MAX || (in.arena_offset & 3ull) || (in.bo_offset & 3ull))
        return reply(phx::Status::BadArgument, 0, kIOReturnBadArgument);
    const uint32_t dev = vcnDevOf(in.handle);
    if (!dev) return kIOReturnNotFound;
    if (!owner_->powerAwake()) return kIOReturnNotReady;
    phx::mm::BoPin pin{};
    const phx::Status ps = table_.pinSys(in.bo_handle, in.bo_offset, in.bytes, &pin);
    if (ps != phx::Status::Ok) return reply(ps, 0, statusToIor(ps));
    uint32_t copied = 0;
    const phx::Status r = owner_->vcn().arenaBulk(connId_, dev, in.arena_offset, pin.kva + pin.off, in.bytes,
                                                  in.op == PHXN_VCN_BULK_BO_TO_ARENA, &copied);
    table_.unpin(pin);   // the copy has returned: the BO may be freed again
    return reply(r, copied, statusToIor(r));
}

// Selector 130: create/free/query one dynamic VCN GPUVM BO. Fails closed with kIOReturnUnsupported when
// debug.phx_vcn_gpuvm is 0 (the default) or debug.phx_vcn_vt is 0. The context handle is connection-local and
// mapped to the Device handle before entry; the BO handle returned is connection-local and never global.
IOReturn IOAccelPhxNativeClient::doVcnBo(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled() || !owner_->vcnGpuVmEnabled())
        return kIOReturnUnsupported;
    if (!shape(a, 0, 0, sizeof(phxn_vcn_bo), sizeof(phxn_vcn_bo))) return kIOReturnBadArgument;
    phxn_vcn_bo in;
    bzero(&in, sizeof(in));
    bcopy(a->structureInput, &in, sizeof(in));
    const uint32_t local = in.handle;
    if (local == 0 || local > PHXN_VCN_MAX_CTX) return kIOReturnBadArgument;
    const uint32_t dev = vcnDevOf(local);
    if (!dev) return kIOReturnNotFound;
    in.handle = dev;
    phxn_vcn_bo out;
    bzero(&out, sizeof(out));
    const phx::Status r = owner_->vcn().boControl(connId_, in, &out);
    out.handle = local;
    bcopy(&out, a->structureOutput, sizeof(out));
    return statusToIor(r);
}

// Selector 131: bounded copy between one dynamic VCN GPUVM BO and a connection Sys BO staging range. The staging
// BO is pinned under the BoTable lock only and the lock is dropped before Device::boCopy (same discipline as
// selector 127). The VCN BO handle is resolved and bounds-checked under the Device lock.
IOReturn IOAccelPhxNativeClient::doVcnBoIo(IOExternalMethodArguments *a) {
    if (!hello_ || !vcnGranted_ || !owner_->vcnEnabled() || !owner_->vcnGpuVmEnabled())
        return kIOReturnUnsupported;
    if (!shape(a, 0, 0, sizeof(phxn_vcn_bo_io), sizeof(phxn_vcn_bo_io))) return kIOReturnBadArgument;
    phxn_vcn_bo_io in;
    bzero(&in, sizeof(in));
    bcopy(a->structureInput, &in, sizeof(in));
    phxn_vcn_bo_io out;
    bzero(&out, sizeof(out));
    out.handle = in.handle;
    out.op = in.op;
    out.bo_handle = in.bo_handle;
    out.staging_handle = in.staging_handle;
    out.bo_offset = in.bo_offset;
    out.staging_offset = in.staging_offset;
    out.bytes = in.bytes;
    const auto reply = [&](phx::Status s, uint32_t copied, IOReturn ior) {
        out.status = static_cast<uint32_t>(s);
        out.copied = copied;
        bcopy(&out, a->structureOutput, sizeof(out));
        return ior;
    };
    for (uint32_t i = 0; i < 3; i++)
        if (in.reserved[i] != 0) return reply(phx::Status::BadArgument, 0, kIOReturnBadArgument);
    if ((in.op != PHXN_VCN_BO_IO_BO_TO_STAGING && in.op != PHXN_VCN_BO_IO_STAGING_TO_BO) || in.bytes == 0 ||
        in.bytes > PHXN_VCN_BO_IO_MAX || (in.bo_offset & 3ull) || (in.staging_offset & 3ull) ||
        in.bo_handle == 0 || in.staging_handle == 0)
        return reply(phx::Status::BadArgument, 0, kIOReturnBadArgument);
    const uint32_t local = in.handle;
    if (local == 0 || local > PHXN_VCN_MAX_CTX) return reply(phx::Status::BadArgument, 0, kIOReturnBadArgument);
    const uint32_t dev = vcnDevOf(local);
    if (!dev) return reply(phx::Status::NotFound, 0, kIOReturnNotFound);
    if (!owner_->powerAwake()) return reply(phx::Status::NotReady, 0, kIOReturnNotReady);
    phx::mm::BoPin pin{};
    const phx::Status ps = table_.pinSys(in.staging_handle, in.staging_offset, in.bytes, &pin);
    if (ps != phx::Status::Ok) return reply(ps, 0, statusToIor(ps));
    uint32_t copied = 0;
    const bool toVm = in.op == PHXN_VCN_BO_IO_STAGING_TO_BO;
    const phx::Status r = owner_->vcn().boCopy(connId_, dev, in.bo_handle, in.bo_offset, pin.kva + pin.off,
                                               in.bytes, toVm, &copied);
    table_.unpin(pin);
    return reply(r, copied, statusToIor(r));
}

// Root only, and deliberately NOT behind phxdebug: a boot script has to be able to stage vcn_4_0_2.bin before an
// unprivileged client arrives. op 1 stages one <=4 KiB chunk at fw_buf+offset; op 2 issues LOAD_IP_FW type 13 and
// latches the PSP's answer; op 3 reports the latch. Nothing here reads a file or maps a client's memory.
IOReturn IOAccelPhxNativeClient::doVcnStageFw(IOExternalMethodArguments *a) {
    if (!privileged_) return kIOReturnNotPrivileged;
    if (a->scalarInputCount != 3 || a->scalarOutputCount != 4 || a->structureOutputSize != 0)
        return kIOReturnBadArgument;
    if (a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull ||
        a->scalarInput[2] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    const uint32_t op = static_cast<uint32_t>(a->scalarInput[0]);
    const uint32_t offset = static_cast<uint32_t>(a->scalarInput[1]);
    const uint32_t size = static_cast<uint32_t>(a->scalarInput[2]);
    if (a->structureInputDescriptor) return kIOReturnBadArgument;
    if (op == 1) {
        if (!a->structureInput || a->structureInputSize == 0 || a->structureInputSize != size ||
            a->structureInputSize > 4096u)
            return kIOReturnBadArgument;
    } else if (a->structureInputSize != 0) {
        // Only the SIZE is the contract for op != 1. IOKit fills IOExternalMethodArguments::structureInput with a
        // non-NULL pointer into the Mach IPC buffer even when structureInputSize is 0, so requiring it to be NULL
        // made op 2 (LOAD_IP_FW) and op 3 (latch query) fail every call with kIOReturnBadArgument (0xe00002c2).
        return kIOReturnBadArgument;
    }
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = owner_->vcnStageFw(op, offset, size, a->structureInput, out);
    for (int i = 0; i < 4; i++) a->scalarOutput[i] = out[i];
    return r;
}

// Selector 128 (Item #77): root-only, one-shot in-kernel boot bring-up. The shape is fixed at two scalars in and
// eight out with no structure in either direction, so there is no channel for a caller to name an address, an
// offset, an opcode or a payload. Root is checked first, before any shape or op inspection.
IOReturn IOAccelPhxNativeClient::doBootBringup(IOExternalMethodArguments *a) {
    if (!privileged_) return kIOReturnNotPrivileged;
    if (!shape(a, 2, 8, 0, 0)) return kIOReturnBadArgument;
    if (a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull) return kIOReturnBadArgument;
    uint64_t out[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const IOReturn r = owner_->bootBringup(static_cast<uint32_t>(a->scalarInput[0]),
                                           static_cast<uint32_t>(a->scalarInput[1]), out);
    for (int i = 0; i < 8; i++) a->scalarOutput[i] = out[i];
    return r;
}

// Selector 129 (Item #77 Stage 2): bounded, root-only, boot-latched PSP firmware staging. Root is checked first,
// before shape or op inspection. Three scalar inputs (op, arg0, arg1) and eight scalar outputs; only STAGE_CHUNK
// carries a structure input (the <=4 KiB chunk). No address, firmware type or path crosses the boundary.
IOReturn IOAccelPhxNativeClient::doBootFwStage(IOExternalMethodArguments *a) {
    if (!privileged_) return kIOReturnNotPrivileged;
    if (a->scalarInputCount != 3 || a->scalarOutputCount != 8 || a->structureOutputSize != 0 ||
        a->structureInputDescriptor || a->structureOutputDescriptor)
        return kIOReturnBadArgument;
    if (a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull ||
        a->scalarInput[2] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    const uint32_t op = static_cast<uint32_t>(a->scalarInput[0]);
    const uint32_t arg0 = static_cast<uint32_t>(a->scalarInput[1]);
    const uint32_t arg1 = static_cast<uint32_t>(a->scalarInput[2]);
    uint32_t len = 0;
    if (op == PHXN_FWSTAGE_OP_STAGE_CHUNK) {
        if (!a->structureInput || a->structureInputSize == 0 ||
            a->structureInputSize > PHXN_FWSTAGE_CHUNK_MAX)
            return kIOReturnBadArgument;
        len = static_cast<uint32_t>(a->structureInputSize);
    } else {
        // Only the SIZE is the contract for non-stage ops (IOKit may hand a non-NULL pointer with size 0).
        if (a->structureInputSize != 0) return kIOReturnBadArgument;
        if (op == PHXN_FWSTAGE_OP_LOAD_ENTRY) {
            if (arg0 >= PHXN_FWSTAGE_ENTRY_COUNT || arg1 != 0) return kIOReturnBadArgument;
        } else if (op == PHXN_FWSTAGE_OP_PRELUDE || op == PHXN_FWSTAGE_OP_FINALIZE ||
                   op == PHXN_FWSTAGE_OP_STATUS) {
            if (arg0 != 0 || arg1 != 0) return kIOReturnBadArgument;
        } else {
            return kIOReturnBadArgument;
        }
    }
    uint64_t out[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const IOReturn r = owner_->bootFwStage(op, arg0, arg1, a->structureInput, len, out);
    for (int i = 0; i < 8; i++) a->scalarOutput[i] = out[i];
    return r;
}

void IOAccelPhxNativeClient::flushBos() {
    const int mode = owner_->flushMode();
    if (!mode) return;
    uint64_t bytes = 0;
    table_.lock();
    for (uint32_t h = 1; h < PHXN_MAX_BOS; h++) {
        phx::mm::Bo *b = table_.lookupUserspace(h);
        if (!b || !b->kva) continue;
        phx_os_cache_maint(owner_->osCtx(), PHX_OS_CACHE_FLUSH_LINE, b->kva, b->size);
        bytes += b->size;
    }
    table_.unlock();
    if (bytes) owner_->noteFlushBytes(bytes);
}

// prepareRange allocates page-table chunks (phx_os_mem_alloc may sleep), so it must run with NO mutex held. The
// per-client flag + mutex serializes two doGemVa threads of one process without holding the lock across the
// allocation: the winner sets `preparing_`, drops the lock, prepares and walks the tables, then clears the flag
// and wakes the waiters. The gate spans the map itself too, so the prepare's chunk/reserved publication cannot
// race another thread's walk of the same Space.
bool IOAccelPhxNativeClient::beginGemVa() {
    if (!prepareLock_) return true;
    static const uintptr_t kPrepEvent = 0x50524550u;   // 'PREP'
    phx_os_mutex_lock(prepareLock_);
    while (__atomic_load_n(&preparing_, __ATOMIC_ACQUIRE) != 0) {
        if (phx_os_mutex_sleep(prepareLock_, reinterpret_cast<void *>(kPrepEvent), 0) != 0) {
            /* spurious wake: re-check */
        }
    }
    __atomic_store_n(&preparing_, 1, __ATOMIC_RELEASE);
    phx_os_mutex_unlock(prepareLock_);
    return true;
}

void IOAccelPhxNativeClient::endGemVa() {
    if (!prepareLock_) return;
    static const uintptr_t kPrepEvent = 0x50524550u;   // 'PREP'
    phx_os_mutex_lock(prepareLock_);
    __atomic_store_n(&preparing_, 0, __ATOMIC_RELEASE);
    phx_os_mutex_wake(prepareLock_, reinterpret_cast<void *>(kPrepEvent));
    phx_os_mutex_unlock(prepareLock_);
}
