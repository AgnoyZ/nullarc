// SPDX-License-Identifier: MIT
// PhxBringupService.h — the v2 shell's device service: IOKit lifecycle and marshalling ONLY.
//
// The rule this file exists to keep (G1): every algorithm the driver owns lives under core/ — the BO lifecycle,
// GPUVM, the ring scheduler, the UMA pool, the wired budget, S4 and the IP blocks. This class owns exactly what
// core cannot own: the IOService, the PCI provider, the BAR mappings, the IORegistry keys, the sysctl table, the
// timers, the PM gate that counts admission, and the PSP/SMU mailbox marshalling the debug selectors speak.
//
// It is a drop-in replacement for the live 4A5DC6E3: same class name ("PhxBringup"), same user client type
// ('N48N'), same selectors, same IORegistry keys, same debug.phx* sysctls. Only phx-build (35) and phx-stage
// ("V2") differ, on purpose.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "../PhxNativeABI.h"
#include "../PhxTelemetry.h"
#include "../core/os_iface.h"
#include "../core/phx_mm.h"
#include "../core/phx_vm.h"
#include "../core/phx_sched.h"
#include "../core/phx_ip.h"
#include "../core/pm_gate.h"
#include "../core/mm/uma_pool.h"
#include "../core/mm/s4_save_restore.h"
#include "../core/mm/surface_share.h"
#include "../core/mm/wired_budget.h"
#include "../core/sched/surface_ready.h"
#include "PhxV2Tables.h"

class IOAccelPhxNativeClient;

class PhxBringup : public IOService {
    OSDeclareDefaultStructors(PhxBringup)

public:
    bool     start(IOService *provider) override;
    void     stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
    IOReturn setPowerState(unsigned long ordinal, IOService *whichDevice) override;
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;

    // ---- what the user client marshals to (each takes the locks it needs) ---------------------------------------
    bool     debugEnabled() const { return debug_; }
    int      flushMode() const { return ints_[static_cast<uint32_t>(phx::v2::Var::PhxbosFlush)]; }
    uint32_t sessionClaim() { return OSCompareAndSwap(0, 1, &sessionOpen_) ? 1u : 0u; }
    void     sessionRelease() { OSCompareAndSwap(1, 0, &sessionOpen_); }
    const phx_topology *capturedTopology() const { return topology_; }
    phx_os_ctx *osCtx() const { return os_; }
    phx::ip::Device &ipDevice() { return ipDev_; }

    IOReturn readRegs(uint32_t first, uint32_t count, uint32_t *out);
    IOReturn vramRead(uint32_t byteOff, uint32_t count, uint32_t *out);
    IOReturn writeReg(uint32_t reg, uint32_t value, uint32_t *readback);
    IOReturn vramWrite(uint32_t byteOff, uint32_t value);
    IOReturn doorbellWrite(uint64_t byteOff, uint64_t value);
    IOReturn sysMem(uint64_t op, uint64_t a, uint64_t b, uint64_t *out0, uint64_t *out1);

    // The PSP mailbox (debug selectors 101, 103..107). pspLock_ serialises the whole GPCOM command.
    IOReturn pspRing(uint32_t op, uint64_t carveOffset, uint64_t out[4]);
    IOReturn pspSubmit(uint32_t cmdId, uint64_t out[4]);
    IOReturn fwStage(uint32_t dstOffset, const void *bytes, uint32_t len);
    IOReturn loadIpFw(uint32_t fwType, uint32_t fwBufOffset, uint32_t size, uint64_t out[4]);
    IOReturn pspCtl(uint32_t op, uint32_t arg, uint64_t out[4]);
    IOReturn pspRaw(uint32_t cmdId, const uint32_t words[6], uint64_t out[4]);

    // The ONE SMU mailbox (the live smuMessage): ip::Smu13 calls it under ipDev_->smuLock, the debug selector
    // takes the same lock. No lock is taken here.
    IOReturn smuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *argAfter);

    IOReturn adoptQueue(const uint64_t in[6]);
    IOReturn claimAccel();
    // The client's wait for `seq` timed out: let the scheduler retain it as the first fault (capture-once).
    void     noteWaitTimeout(uint64_t seq, int32_t pid);
    // Read-only copy of the retained first-fault snapshot (debug selector 114).
    bool     faultSnapshot(phx::sched::Fault *out);

    // ---- the GPU services core asks for ----------------------------------------------------------------
    bool     gpuReady() const;
    uint64_t gpuRetired() const;
    void     vmidNoteSeq(uint32_t ctx, uint64_t seq);
    uint32_t vmidAlloc();                       // 1..96, 0 when none
    void     vmidFree(uint32_t ctxHandle, uint64_t lastSeq);
    phx::Status spacePrepare(uint32_t ctxHandle, uint64_t va, uint64_t bytes);
    phx::vm::Space *space(uint32_t ctxHandle);

    phx::mm::WiredBudget &budget() { return budget_; }
    phx::mm::UmaPool     &uma()    { return uma_; }
    phx::mm::BoCounters  &boCounters() { return boCounters_; }
    phx::mm::PmGate      &pmGate() { return pmGate_; }
    phx::mm::SurfaceShare &surfaceShare() { return share_; }
    phx::sched::SurfaceReady &surfaceReady() { return surfaces_; }

    // ---- surface sharing (selector 23): the ONLY place an IOSurface id becomes authority --------------------
    // The calling task's own IOSurface reference is looked up through IOSurfaceRoot (lookupSurface(id, task)),
    // exactly as PhxAccel's nvrm-accel.cpp does; a bare id from any other task resolves to nothing. surfaceBacking
    // additionally verifies the client's layout against the surface's own geometry and returns a phx_os_mem over
    // the plane window (owned by the SurfaceShare entry once exported). surfaceAuthorize is the check-only form
    // used by import/arm/present; offset/length 0 skips the range check.
    phx::Status surfaceBacking(task_t task, uint32_t surfaceID, const phx::mm::SurfaceLayout &layout,
                               phx_os_mem **memOut);
    phx::Status surfaceAuthorize(task_t task, uint32_t surfaceID, uint32_t plane, uint64_t offset, uint64_t length);
    // WindowServer's composite mark (selector 22, ready != 0): consumes the newest Ready version for the surface.
    void surfaceMark(uint32_t surfaceID, uint32_t ready);
    void surfaceTick();     // advances the version state machine (timeouts) from the PM tick
    phx::mm::GpuMapper   *mapper() { return &gpuMapper_; }
    phx::vm::VmidLender  &lender() { return lender_; }
    phx::sched::Scheduler &sched() { return sched_; }

    // A client's context handle is bound to its BoTable; BoTable's mapper resolves the Space by handle.
    bool mapSys(uint32_t ctx, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size);
    bool mapUma(uint32_t ctx, uint64_t va, uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t off,
                uint64_t size, bool executable);
    bool unmapRange(uint32_t ctx, uint64_t va, uint64_t size);
    void revokeWindow(uint64_t physLo, uint64_t physHi);

    // The read-only BAR0-vs-phx-fb-phys alias check (tools/build34_uma_stage.py:273-307): 16 MiB of the FB
    // sampled against BAR0, 4096 stride-spaced dwords. Callable again once desktop scanout is live; the pool asks
    // through aliasVerify_ when admission finds aliasMatched false.
    bool     verifyUmaAliasReadOnly(bool publishProps);
    void     publishAliasProps();      // phx-uma-alias-* after an on-demand re-check
    uint32_t spaceTablesUsed(uint32_t ctxHandle);
    void     noteFlushBytes(uint64_t bytes) { phx::atomic_fetch_add_i64(&flushBytes_, static_cast<int64_t>(bytes)); }

    // ---- telemetry (PhxAccel's phxGpuTelemetry) -------------------------------------------------------
    void telemetryOpen(int32_t pid, const char *name);
    void telemetryClose(int32_t pid);
    void telemetrySubmit(int32_t pid, uint64_t submitNs);
    void telemetryGpuTime(int32_t pid, uint64_t gpuNs, bool fromHw);
    void telemetrySnapshot(PhxGpuTelemetrySnapshot *out);
    // The retained proc_name for a pid, for the scheduler's first-fault capture (takes telemetryLock_).
    uint32_t telemetryName(int32_t pid, char *out, uint32_t cap);
    void refreshSysctls();     // objects -> values (and the tuning inputs -> objects), the PM tick calls it
    void publishStartup();     // publishes phx-startup when a bit changed (the startup contract's sequence)

    // The scheduler's Ops: they only forward; no algorithm here.
    void schedKillWaves(uint32_t vmid, bool all);
    void schedSoftReset();

    // Registers the 65-row table once, on the first client (the live kext's lazy point).
    void registerSysctlsOnce();

private:
    // The adapters that hand core/ the device's GPU view. Separate objects: IOService keeps single inheritance.
    struct GpuMapper final : public phx::mm::GpuMapper {
        PhxBringup *d = nullptr;
        bool     gpuReady() const override;
        uint64_t gpuRetired() const override;
        bool     gpuBusy(uint64_t seq) const override;
        bool     mapSys(uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size) override;
        bool     mapUma(uint32_t vmid, uint64_t va, uint64_t ownerId, uint32_t umaSlot, uint64_t umaSerial,
                        uint64_t off, uint64_t size, bool executable) override;
        bool     unmap(uint32_t vmid, uint64_t va, uint64_t size) override;
    } gpuMapper_;
    struct Retire final : public phx::vm::VmidLender::Retire {
        PhxBringup *d = nullptr;
        uint64_t gpuRetired() const override;
    } retire_;
    struct UmaRetire final : public phx::mm::RetireSource {
        PhxBringup *d = nullptr;
        bool     gpuReady() const override { return d->gpuReady(); }
        uint64_t gpuRetired() const override { return d->gpuRetired(); }
    } umaRetire_;
    struct AliasReverify final : public phx::mm::AliasVerifier {
        PhxBringup *d = nullptr;
        bool verifyAlias(uint32_t *same, uint32_t *total, uint32_t *nonZero) override;
    } aliasVerify_;
    // The scheduler's lock-free retirement/generation view for the async version fence (sched/surface_ready.h).
    struct SurfaceRetire final : public phx::sched::SurfaceRetire {
        PhxBringup *d = nullptr;
        uint64_t retired() const override { return d->sched_.retired(); }
        uint32_t generation() const override { return __atomic_load_n(&d->sched_.generation, __ATOMIC_ACQUIRE); }
    } surfaceRetire_;

    static void watchdogTick(void *arg);
    static phx::Status bindBlocks(phx::ip::Device *dev, void *ctx);
    static void revokeEntry(void *user, uint64_t physLo, uint64_t physHi) {
        static_cast<PhxBringup *>(user)->revokeWindow(physLo, physHi);
    }
    static void pmTick(void *arg);
    static int  smuBridge(void *ctx, uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after);

    void readFbLayout();
    void clearRingState();
    uint32_t smuPoll() const;
    bool pspWaitTos(uint32_t timeoutMs) const;
    IOReturn pspRunCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]);
    void publishProps();
    void publishUmaProps();
    void hdpFlush();
    void applyTuningInputs();
    bool lazyBringup();          // hwInitAll, once, on the first adoptQueue
    void teardown();

    IOPCIDevice  *pci_ = nullptr;
    IOMemoryMap  *mmio_ = nullptr;
    IOMemoryMap  *fbAper_ = nullptr;
    IOMemoryMap  *doorbellMap_ = nullptr;
    phx_os_ctx   *os_ = nullptr;
    phx_os_mutex *stateLock_ = nullptr;
    phx_os_mutex *gpuLock_ = nullptr;
    phx_os_mutex *pspLock_ = nullptr;
    phx_os_mutex *telemetryLock_ = nullptr;
    phx_os_mutex *sysctlLock_ = nullptr;

    const phx_topology *topology_ = nullptr;
    bool          debug_ = false;
    bool          sleeping_ = false;
    volatile bool stopped_ = false;
    volatile UInt32 sysctlUp_ = 0;
    volatile UInt32 bringupState_ = 0;   // 0 not tried, 1 in progress, 2 up, 3 failed
    volatile UInt32 startupFlags_ = 0;   // phx-startup: kStartup* bits, monotonically OR-ed
    UInt32        publishedStartup_ = 0; // under stateLock_: the last value written to the registry
    volatile UInt32 claimed_ = 0;        // 1 after claimAccel registered the accelerator match (once per boot)
    volatile SInt32 sessionOpen_ = 0;
    uint32_t      shareGen_ = 0;         // the scheduler generation the surface registry's epoch matches (PM tick)
    volatile SInt32 softResets_ = 0;
    volatile SInt32 umaAliasMatched_ = 0;
    volatile UInt32 umaAliasSame_ = 0, umaAliasTotal_ = 0, umaAliasNonZero_ = 0;
    SInt32   pubAliasMatched_ = -1;
    UInt32   pubAliasSame_ = 0, pubAliasTotal_ = 0, pubAliasNonZero_ = 0;
    volatile int64_t flushBytes_ = 0;
    bool          smuUsed_ = false;
    bool          ctxInUse_[phx::vm::kMaxCtx] = {};

    uint64_t fbMcBase_ = 0, fbPhys_ = 0, fbSize_ = 0, fbAperPhys_ = 0, fbAperLen_ = 0;
    uint32_t hdpFlushDword_ = 0;
    phx::sched::Aperture aperture_{};

    // The core, one object each. `spaces_` is the fixed 96-context table the lender lends from.
    phx::vm::Space          spaces_[phx::vm::kMaxCtx];
    phx::vm::VmidLender     lender_;
    phx::sched::Scheduler   sched_;
    phx::mm::WiredBudget    budget_;
    phx::mm::UmaPool        uma_;
    phx::mm::BoCounters     boCounters_{};
    phx::mm::S4SaveRestore  s4_;
    phx::mm::PmGate         pmGate_;
    // Device-wide, one each: every client's BoTable shares share_ (so two clients map the same entry), and every
    // arm/present goes through surfaces_ (so a version is Ready only under the generation it was armed in).
    phx::mm::SurfaceShare   share_;
    phx::sched::SurfaceReady surfaces_;
    phx::ip::Device         ipDev_;
    phx::telemetry::PhxTelemetryTracker telemetry_;

    void         *watchdogTimer_ = nullptr;
    void         *pmTimer_ = nullptr;

    // ---- PSP debug state (selector 101), exactly the live kext's offsets --------------------------------
    uint64_t ringMc_ = 0, ringOff_ = 0, cmdOff_ = 0, cmdMc_ = 0, fenceOff_ = 0, fenceMc_ = 0;
    uint32_t fenceCounter_ = 0;
    uint64_t tmrOff_ = 0, tmrMc_ = 0, tmrSize_ = 0;
    uint64_t fwBufOff_ = 0, fwBufMc_ = 0, fwBufSize_ = 0;
    bool     tmrSetUp_ = false;
    IOBufferMemoryDescriptor *sysBuf_ = nullptr;

    // ---- the sysctl table's storage: 'i' rows in ints_, 'q' rows in quads_, indexed by Var ---------------
    int32_t  ints_[phx::v2::kVarCount];
    int64_t  quads_[phx::v2::kVarCount];
    struct phx_os_sysctl_def sysctlDefs_[phx::v2::kSysctlCount];
    void *sysctlVar(uint32_t i);
};
