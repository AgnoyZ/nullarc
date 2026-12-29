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
#include "../core/pm/phx_pm_policy.h"
#include "../core/boot/phx_selfstart_policy.h"
#include "../core/ip/gfxoff.h"
#include "../core/ip/sdma6.h"
#include "../core/ip/mes11_bootstrap.h"
#include "../core/ip/fw_stage_bootstrap.h"
#include "../core/ip/boot_fw_embedded.h"
#include "../core/pm_gate.h"
#include "../core/power_transition.h"
#include "../core/power_notify.h"
#include "../core/mm/uma_pool.h"
#include "../core/mm/s4_save_restore.h"
#include "../core/mm/surface_share.h"
#include "../core/mm/wired_budget.h"
#include "../core/sched/surface_ready.h"
#include "../core/vcn/vcn_device.h"
#include "../core/vcn/vcn_arena.h"
#include "../core/vcn/vcn_coherent_pt.h"
#include "../core/vcn/vcn_vm.h"
#include "../core/vcn/phx_vcn_embedded_fw.h"
#include "../../common/phx_hw_profiles.h"
#include "../../common/phx_vram_policy.h"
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
    // The client's admission gate for GPU work and the first frame. Asleep and ResumeFailed both answer false:
    // the device, or the high-UMA mappings, has not been PROVEN back. setPowerState(1) is the only publisher.
    bool     powerAwake() const {
        return __atomic_load_n(&powerStage_, __ATOMIC_ACQUIRE) ==
               static_cast<uint32_t>(phx::mm::PowerStage::Awake);
    }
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

    // Selector 128: the in-kernel one-shot MES/KIQ/GART bring-up (Item #77). Root-only by the caller's privilege,
    // boot-latched here and in core, and independent of phxdebug. op is one of PHXN_BOOT_OP_*; `flags` is read by
    // BOOTSTRAP only and must contain no bit outside PHXN_BOOT_F_KNOWN. No address/offset/payload input exists.
    IOReturn bootBringup(uint32_t op, uint32_t flags, uint64_t out[8], bool fromAutonomous = false);
    // Selector 129 (Item #77 Stage 2): bounded, root-only, boot-latched PSP firmware staging. Root-only by the
    // caller's privilege; the whole firmware sequence and table live in core/ip/fw_stage_bootstrap.*. `op` is
    // one of PHXN_FWSTAGE_OP_*; only STAGE_CHUNK reads `bytes`/`len` (<=4 KiB). Mutating ops are serialized by
    // fwStageBusy_ and closed after Done/Failed; each seam callback takes its own mailbox lock, and delayMs runs
    // with no mutex or GFXOFF hold held.
    IOReturn bootFwStage(uint32_t op, uint32_t arg0, uint32_t arg1, const void *bytes, uint32_t len,
                         uint64_t out[8]);

    // ---- opt-in idle GFXOFF (debug.phx_gfxoff, DEFAULT 0) ------------------------------------------------
    // A refcounted active hold. ok = GFX is proven powered and the caller may touch GC registers; !ok = the wake
    // failed (fail closed). With the gate off ok stays true and nothing was taken (taken == false). taken = a hold
    // exists and is released by the destructor; it is true even for the Failed case, as the controller documents.
    struct GfxoffGuard final {
        PhxBringup *o = nullptr;
        bool taken = false;
        bool ok = true;
        explicit GfxoffGuard(PhxBringup *owner);
        ~GfxoffGuard();
        GfxoffGuard(const GfxoffGuard &) = delete;
        GfxoffGuard &operator=(const GfxoffGuard &) = delete;
    };
    static constexpr uint32_t kGfxoffIdleMs = phx::ip::kGfxoffDefaultIdleMs;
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
    // exactly as PhxAccel's nvrm-accel.cpp does; a bare id from any other task resolves to nothing. Each call
    // below re-resolves the surface for the CALLING task and hands the registry the retained OBJECT, never just
    // the id: a surface id reissued to a new object can never import or consume the old object's backing.
    //
    // surfaceBacking verifies the client's layout against the surface's own geometry and returns a phx_os_mem
    // over the plane window AND the +1 IOSurface reference (identity) that the export transfers to the registry.
    // On failure both outputs are null and nothing is retained. surfaceIdentity is the check-only form (caller
    // releases it with releaseSurfaceIdentity). surfaceComposite is the producer's version-specific consumption
    // handoff; surfacePresentLatched is the DISPLAY path's latch confirmation (kernel platform function only).
    phx::Status surfaceBacking(task_t task, uint32_t surfaceID, const phx::mm::SurfaceLayout &layout,
                               phx_os_mem **memOut, void **identityOut);
    phx::Status surfaceIdentity(task_t task, uint32_t surfaceID, void **identityOut);
    static void releaseSurfaceIdentity(void *user, void *identity);
    phx::Status surfaceComposite(task_t task, uint32_t surfaceID, uint32_t plane, uint64_t seq,
                                 uint32_t actorConnId);
    // The display path's exact-object resolve (kernel platform function phxSurfResolve): given the IOSurface
    // object it is about to scan out, the live registry backing generation and the newest COMPOSITED version
    // bound to it. Ok only when all three exist; the caller then programs the flip and reports the latch.
    phx::Status surfaceResolve(void *identity, uint32_t surfaceID, uint32_t plane, uint32_t *backingRef,
                               uint64_t *seqOut, uint32_t *stateOut);
    // The latch confirmation (phxSurfPresent): the exact object, version and backing the display flipped, plus a
    // nonzero latch token the caller minted only after HUBP's programmed address/VMID matched EARLIEST_INUSE
    // with pending clear. Every link is re-checked here; a reset-revoked entry refuses.
    phx::Status surfacePresentLatched(void *identity, uint32_t surfaceID, uint32_t plane, uint64_t seq,
                                      uint32_t backingRef, uint32_t head, uint64_t latchToken);
    // DCN backing lease (kernel platform functions phxSurfDcnAcquire/phxSurfDcnRelease). Acquire pins the live
    // registry entry, verifies the caller's layout against it, enumerates every 4 KiB physical page and answers
    // the backing generation + newest composited version. The display builds its page table from THESE pages and
    // compares them with its own descriptor's; it releases the pin only after HOME/latch says the pages are no
    // longer scanned. Present2 additionally requires the pin and re-checks the version against it.
    phx::Status surfaceDcnAcquire(void *identity, uint32_t surfaceID, uint32_t plane, uint32_t head,
                                  uint32_t width, uint32_t height, uint32_t pitch, uint32_t fourcc,
                                  uint64_t *pages, uint32_t maxPages, uint32_t *pageCountOut,
                                  uint32_t *backingRefOut, uint64_t *seqOut, uint64_t *leaseOut);
    phx::Status surfaceDcnRelease(uint64_t lease, uint32_t head);
    phx::Status surfacePresentLatched2(void *identity, uint32_t surfaceID, uint32_t plane, uint64_t seq,
                                       uint32_t backingRef, uint32_t head, uint64_t latchToken, uint64_t lease,
                                       uint64_t address, uint32_t vmid);
    bool surfShareEnabled() const { return __atomic_load_n(&surfShareGate_, __ATOMIC_ACQUIRE) != 0; }
    // A unique id for one user-client connection. Two clients of the same process are distinct producers/consumers;
    // a bare pid would let one connection composite or cancel another's version.
    uint32_t nextConnectionId() { return static_cast<uint32_t>(__atomic_add_fetch(&connSeq_, 1, __ATOMIC_RELAXED)); }
    void surfaceTick();     // advances the version state machine (timeouts) from the PM tick
    phx::mm::GpuMapper   *mapper() { return &gpuMapper_; }
    phx::vm::VmidLender  &lender() { return lender_; }
    phx::sched::Scheduler &sched() { return sched_; }

    // ---- VCN 4.0.2 non-root decode (selectors 120..125) -------------------------------------------------------
    // `vcnEnabled` is debug.phx_vcn_vt: it latches the Device's gate from the sysctl on every call (so a runtime
    // write takes effect on the next selector) and is false while the service is stopping. Ring/fence/stack live
    // in kernel-private VMID 0, owned by this service; the client only ever submits its own GPUVM IB.
    bool vcnEnabled();
    // debug.phx_vcn_gpuvm: the dynamic VCN GPUVM BO gate (default 0). Latches the Device gate from the sysctl on
    // every call; false while debug.phx_vcn_vt is off or the service is stopping. Selectors 130/131 and
    // PHXN_VCN_F_GPUVM_BO fail closed (Unsupported) while this is off.
    bool vcnGpuVmEnabled();
    phx::vcn::Device &vcn() { return vcn_; }
    // Root-only firmware staging (selector 125): op 1 stages a <=4 KiB chunk of the payload at fw_buf+offset, op 2
    // issues LOAD_IP_FW type 13 and latches the PSP's answer, op 3 reports the latch. No phxdebug needed.
    IOReturn vcnStageFw(uint32_t op, uint32_t offset, uint32_t size, const void *bytes, uint64_t out[4]);
    IOReturn vcnAutoBringup();
    void publishVcnProps();
    // VCN-TAKEOVER-06: the live VCN pool budgets, exposed over PHXN_SEL_QUERYINFO /
    // PHXN_SEL_VCN_STATS so sandboxed WebKit.GPU never needs an ioreg property read.
    // vcnCoherentPoolBytes() mirrors the "phx-vcn-arena-pool-bytes" value (active pool, else the
    // planned pool); vcnGpuVmPoolBytes() mirrors "phx-vcn-gpuvm-pool-bytes" (0 = unavailable).
    uint64_t vcnCoherentPoolBytes();
    uint64_t vcnGpuVmPoolBytes();

    // A client's context handle is bound to its BoTable; BoTable's mapper resolves the Space by handle.
    bool mapSys(uint32_t ctx, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size);
    // A Shared BO's grant decides the PTE: never executable; writable only when the Bo holds ShareWrite.
    bool mapSharedRange(uint32_t ctx, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size, bool writable);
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
    // A client BoTable's BO create/release delta (core/mm/MemoryObserver): global and per-PID VRAM/GTT/host bytes.
    void telemetryMemory(int32_t pid, int64_t vramDelta, int64_t gttDelta, int64_t hostDelta);
    void telemetrySnapshot(PhxGpuTelemetrySnapshot *out);
    void smuTelemetrySnapshot(PhxGpuSmuTelemetry *out);
    // The retained proc_name for a pid, for the scheduler's first-fault capture (takes telemetryLock_).
    uint32_t telemetryName(int32_t pid, char *out, uint32_t cap);
    void refreshSysctls();     // objects -> values (and the tuning inputs -> objects), the PM tick calls it
    void publishStartup();     // publishes phx-startup when a bit changed (the startup contract's sequence)
    void publishBootState();   // publishes phx-boot-state (selector 128's latch) for the read-only observers
    void publishZcBridgeProps();

    // The scheduler's Ops: they only forward; no algorithm here.
    void schedKillWaves(uint32_t vmid, bool all);
    // Item 265: returns the hardware reset's Status and fills the restarted-ring plan (the GFX11 clear-state
    // preamble prefix) from the GFX11 recovery outcome. Called by Scheduler::softReset with NO lock held.
    phx::Status schedSoftReset(phx::sched::ResetPlan *plan);

    // Registers the 65-row table once, on the first client (the live kext's lazy point).
    void registerSysctlsOnce();
    void registerVcnSysctls();
    void registerVcnGpuVmSysctls();
    void registerGfxoffSysctls();
    void registerPmGfxMinSysctl();
    void registerPmPowerLimitSysctls();
    void registerPmThrottlerDiagSysctls();
    void registerHangTelemetrySysctls();   // Item 265 P1: additive read-only debug.phx_hang_last_* / phx_soft_reset_*
    void latchPmPowerLimit();

private:
    // The adapters that hand core/ the device's GPU view. Separate objects: IOService keeps single inheritance.
    struct GpuMapper final : public phx::mm::GpuMapper {
        PhxBringup *d = nullptr;
        bool     gpuReady() const override;
        uint64_t gpuRetired() const override;
        bool     gpuBusy(uint64_t seq) const override;
        bool     mapSys(uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size) override;
        bool     mapShared(uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size,
                           bool writable) override;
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
    // The scheduler's lock-free exact-ticket view for the async version fence (sched/surface_ready.h). It runs
    // under SurfaceReady's RANK_NONE lock, so it must never take gpuLock: resultLockFree answers only a ticket of
    // the live generation, and fails closed (StaleHandle) across a reset. ARM has already proved the ticket is the
    // calling connection's own real submission, so an Ok/Busy answer here is about the right ticket.
    struct SurfaceRetire final : public phx::sched::SurfaceRetire {
        PhxBringup *d = nullptr;
        uint32_t generation() const override { return __atomic_load_n(&d->sched_.generation, __ATOMIC_ACQUIRE); }
        phx::Status result(uint64_t seq, uint32_t generation) const override {
            phx::sched::Ticket t{};
            t.seq = seq;
            t.generation = generation;
            return d->sched_.resultLockFree(t);
        }
        bool supportsEventWait() const override { return true; }
        uint64_t progressEpoch() const override { return d->sched_.progressEpochRead(); }
        phx::Status waitProgress(uint64_t sinceEpoch, uint64_t timeoutNs) override {
            return d->sched_.waitForProgress(sinceEpoch, timeoutNs);
        }
    } surfaceRetire_;

    // The GFXOFF controller's device view: the ONE SMU mailbox (under the Device's smuLock, a leaf, from a
    // rank-Client caller), raw BAR0 dwords, a bounded spin, and the readiness predicate. Ready means the SMU
    // has proven its table/mailbox (PmState::state == 1), the SMU/GFX/MES blocks are Ready and BOTH scheduler
    // queues are adopted. Called by ip::Gfxoff with its own lock held (rank Client: ascending to the SMU leaf).
    struct GfxoffHw final : public phx::ip::GfxoffIo {
        PhxBringup *d = nullptr;
        bool     smu(uint32_t msg, uint32_t arg) override;
        uint32_t rd(uint32_t reg) override { return d && d->os_ ? phx_os_mmio_read(d->os_, reg) : 0; }
        void     wr(uint32_t reg, uint32_t val) override { if (d && d->os_) phx_os_mmio_write(d->os_, reg, val); }
        void     delayUs(uint32_t us) override { if (d && d->os_) phx_os_delay_us(d->os_, us); }
        bool     ready() override;
    } gfxoffHw_;

    // The VCN hardware backend the shell owns: the kernel-private VMID-0 windows, SMU PowerUpVcn/PowerDownVcn, the
    // VCN 4.0.2 DPG SRAM boot, WPTR kick and the fence page. It implements phx::vcn::Backend; every method is
    // called by the Device with NO Device lock held. Nested, so it can reach the shell's private register/VRAM/PSP
    // primitives. No client VA ever reaches it: the Device owns the client's vmid/page-table base.
    struct VcnHw final : public phx::vcn::Backend {
        PhxBringup *d = nullptr;
        phx::Status powerUp() override;
        phx::Status powerDown() override;
        phx::Status kernelRing(uint32_t **ringKvaOut, uint32_t *ringDwordsOut, uint64_t *ringMcOut,
                               uint64_t *fenceGpuVaOut, uint32_t *fenceDwordsOut) override;
        phx::Status kick(uint64_t wptrDw) override;
        phx::Status ringRptr(uint32_t *rptrDw) override;
        phx::Status programVmid(uint32_t vmid, uint64_t pageTableBase) override;
        uint32_t    fenceValue() override;
        void        logTimeoutDiag(uint32_t seq) override;
        // Coherent all-MC arena (PHXN_VCN_F_COHERENT_MC). Stage 10F: ONE contiguous pool, a 128 MiB (else 64 MiB)
        // slice of the high-UMA carve-out when several GB are free, otherwise the remaining BAR0 aperture (58 MiB
        // on the live geometry). The MC VA base is the slice's own offset inside the framebuffer carve-out; the
        // kernel coherent page table maps it as a single kLocalRw span (never kSysPage) and the CPU fills it
        // through one long-lived write-back alias. Every method is called under the Device lock and never sleeps;
        // arenaCopy/arenaCopyBulk are a memcpy plus one cache maintenance op -- no BAR0 read storm, no HDP drain.
        // See core/vcn/vcn_arena.h and Device::create/arenaIo/arenaBulk.
        phx::Status arenaAlloc(uint64_t bytes, uint32_t *idOut, uint64_t *mcBaseOut, uint64_t *bytesOut) override;
        phx::Status arenaFree(uint32_t id) override;
        phx::Status arenaCopy(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toArena) override;
        // Selector 127: the same copy for a whole BO range (up to 32 MiB) in one backend call.
        phx::Status arenaCopyBulk(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toArena) override;
        // The kernel-owned 4-level page table (maps each arena MC VA to its host physical page and the VRAM fence
        // page to its frame-buffer PA), built once off the Device lock by initCoherentIdentity() and shared by every
        // coherent context.
        uint64_t    coherentPtRoot() const override { return coherentPt_.rootPhys(); }
        // Stage 1 dynamic per-BO VCN GPUVM mode (PHXN_VCN_F_GPUVM_BO). The shared mutable 4-level table is the
        // same CoherentPageTable root; these methods own the backing pool (high-UMA primary, SYS_PAGES fallback),
        // the VA allocator, PTE map/unmap and the MMHUB ENG0 invalidation. No Device lock is held by the caller
        // for Map/UnmapPt/FreeBacking/Copy; Invalidate is called with the Device lock held and never sleeps.
        phx::Status gpuVmMap(uint32_t id, uint64_t bytes, uint64_t align, uint32_t flags, uint64_t *vaOut,
                             uint64_t *bytesOut) override;
        phx::Status gpuVmUnmapPt(uint32_t id) override;
        phx::Status gpuVmFreeBacking(uint32_t id, bool quarantine) override;
        phx::Status gpuVmCopy(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toVm) override;
        phx::Status gpuVmInvalidate(uint32_t vmidMask) override;
        uint64_t    vcnVmRoot() const override { return coherentPt_.rootPhys(); }
        // 64 after a successful DPG boot ringtest; the Device starts the client ring exactly where the engine is.
        uint64_t    initialWptr() const override { return bootWptr_; }

        // The MMHUB 3.0.1 seven-register context program (base |3, CNTL, start, end) + ENG0 invalidation. Mirrors
        // core/vm/tlb.cpp's GCVM vmidProgram; never touches ENG16, the display zero-copy engine.
        phx::Status programMmhubVmid(uint32_t vmid, uint64_t rootPhys);

        // ---- private helpers (no lock held by any caller) ----
        bool     windows(uint64_t *endOut);
        bool     rd(uint32_t reg, uint32_t *out);
        bool     wr(uint32_t reg, uint32_t value);
        bool     rmw(uint32_t reg, uint32_t clear, uint32_t set);
        bool     pollReg(uint32_t reg, uint32_t mask, uint32_t expected, uint32_t timeoutUs, uint32_t *last);
        void     zeroWindows();
        bool     fwSharedInit();
        bool     dpgBoot();
        bool     dpgStop();
        bool     sramPair(uint32_t seg1Offset, uint32_t value);
        bool     smuPower(bool up);
        // One coherent-MC arena, a byte range inside the device pool. Ids are unique while live (never 0).
        // `poolOff` is a byte offset into the single contiguous pool -- never a per-chunk index.
        struct Arena { bool used = false; uint32_t id = 0; uint64_t poolOff = 0; uint64_t bytes = 0; };
        static constexpr uint32_t kMaxArenas = 4;
        // Dynamic per-BO VCN GPUVM records (Stage 1). Ids are the Device BO tokens; backing is a high-UMA
        // carve-out range (primary) or a PHX_OS_MEM_SYS_PAGES allocation (fallback). A quarantined BO keeps its
        // PTE and backing and is never freed while the GPU may still reference it.
        struct VcnBo {
            bool used = false;
            bool quarantined = false;
            bool highUma = false;
            uint32_t id = 0;
            uint64_t va = 0;
            uint64_t bytes = 0;
            phx::uma::HighUmaAllocator::Allocation uma{};
            phx_os_mem *mem = nullptr;
        };
        static constexpr uint32_t kMaxGpuBos = PHXN_VCN_MAX_TOTAL_BO;
        static constexpr uint64_t kVcnGpuVmUmaOwnerId = 0x56434E47ull;   // 'VCNG': dynamic VCN GPUVM BO owner
        VcnBo gpuBos_[kMaxGpuBos] = {};
        // Stage 3C-2 Option 1: high-UMA dynamic BOs use MC-identity VA (va = a.mcBase = fbMcBase + a.vramOffset)
        // and remain mapped in coherentPt_ via mapLocal(a.mcBase, a.physBase, bytes); non-high-UMA SYS_PAGES
        // fallback fails closed (Status::NoMemory) so no untranslated VA outside FB MC aperture is ever emitted.
        phx::vcn::TimeoutDiagLatch timeoutDiag_;
        phx_os_mutex *gpuVmGateLock_ = nullptr;   // used only to set/clear vmBusy_ (never held over blocking ops)
        volatile int32_t gpuVmBusy_ = 0;
        VcnBo *findGpuBo(uint32_t id);
        const VcnBo *findGpuBo(uint32_t id) const;
        uint64_t gpuVmPoolBytes() const;
        bool     vcnVmGateBegin();
        void     vcnVmGateEnd();
        // Shared copy path for high-UMA dynamic BOs (same WB/WC alias + cache maintenance as arenaCopySys).
        phx::Status physCopyRange(uint64_t physBase, uint64_t offset, void *buf, uint32_t bytes, bool toBuffer);
        // The high-UMA pool owner id this device registers for its one arena slice ('VCNA'). It is dedicated: no
        // client BO can own it, so destroyCoherentPt() releases exactly this allocation and nothing else.
        static constexpr uint64_t kVcnUmaOwnerId = 0x56434E41ull;
        enum ArenaBacking { kBackingPending = 0, kBackingBar0Chunk = 1, kBackingUmaChunk = 2 };
        bool     initArenaRegion();
        // Pure, allocation-free prediction of the planned pool (used by publishVcnProps before the first bringup).
        bool     plannedArena(uint64_t *offOut, uint64_t *bytesOut) const;
        // The backing the pool ended up with: "bar0-wb-chunk" / "bar0-wc-chunk" / "bar0-aper" / "uma-wb-chunk" / "uma-wc-chunk".
        const char *arenaBackingName() const;
        // Reserves the ONE contiguous pool slice (default: proven 58 MiB BAR0 carve-out off 0x0C600000; opt-in
        // debug.phx_vcn_arena_source=1: 128 MiB / 64 MiB high-UMA slice) and builds the coherent page table over it
        // plus the VRAM fence page. NEVER holds a permanent large IODeviceMemory kernel VA mapping.
        phx::Status initCoherentIdentity();
        void     destroyCoherentPt();
        Arena    *findArena(uint32_t id);
        // The one copy path shared by selectors 126 and 127: bounded <= 4 MiB short-lived kIOMapCopybackCache (WB)
        // or WC chunk maps over fbPhys_ (zero permanent VA map, runs off Device::lock_, explicit pre/post clflush).
        phx::Status arenaCopySys(const Arena &a, uint64_t offset, void *buf, uint32_t bytes, bool toArena);
        // Largest selector-126/127 copy seen so far, microseconds (read-only debug.phx_vcn_copy_us).
        uint32_t *maxCopyUsPtr() const { return const_cast<uint32_t *>(&maxCopyUs_); }
        int32_t  *arenaSourcePtr() const { return const_cast<int32_t *>(&arenaSource_); }
        int32_t  *copyModePtr() const { return const_cast<int32_t *>(&copyMode_); }
        int32_t  *powerDownModePtr() const { return const_cast<int32_t *>(&powerDownMode_); }

        // The fixed bring-up layout (mirrors tools/phxctl/vcnboot.cpp): 4 MiB above the 4 GiB UMA carve-out's TMR.
        uint64_t stackOff_ = 0, contextOff_ = 0, fwSharedOff_ = 0, ringOff_ = 0, fenceOff_ = 0, windowsEnd_ = 0;
        uint32_t ringDwords_ = PHXN_VCN_DEFAULT_RING_DW;
        uint32_t sram_[128] = {};      // DPG SRAM (reg,value) pairs, staged through fwStage
        uint32_t sramDwords_ = 0;
        uint64_t bootWptr_ = 0;        // where the post-boot VCPU ringtest left UVD_RB_RPTR/WPTR (64 after a boot)
        // The one contiguous coherent-MC pool. arenasInit_ / arenaRefused_ are written under the Device lock by
        // initArenaRegion (which never logs or blocks there); publishVcnProps reports the outcome from its unlocked
        // timer context. arenaRegionOff_ is the byte offset inside the framebuffer carve-out (fbMcBase + off is
        // the MC VA, fbPhys_ + off the backing PA), so Allocation.physBase/mcBase land on exactly that pair.
        bool     arenasInit_ = false;
        bool     arenaRefused_ = false;
        bool     arenaReported_ = false;   // timer-owned: the outcome has been logged / published
        uint64_t arenaRegionOff_ = 0;      // MC-VA byte offset of the pool (fbMcBase + off)
        uint64_t arenaRegionBytes_ = 0;    // the active pool length (same as arenaPoolBytes_)
        uint64_t arenaRefuseWindowsEnd_ = 0;
        uint32_t nextArenaId_ = 1;
        Arena    arenas_[kMaxArenas] = {};
        // The backing: one contiguous physical range inside fbPhys_ (ZERO permanent IODeviceMemory VA mapping;
        // CPU copies map short-lived <= 4 MiB chunks and unmap immediately).
        phx::uma::HighUmaAllocator::Allocation umaAlloc_{};
        bool        umaHeld_ = false;
        uint32_t    arenaBacking_ = kBackingPending;
        uint64_t    arenaPoolBytes_ = 0;   // active pool length; 0 until the pool exists
        volatile uint32_t maxCopyUs_ = 0;
        // debug.phx_vcn_arena_source: 0 (default) = proven 58 MiB BAR0 carve-out (0x0C600000); 1 = high-UMA 128 MiB.
        volatile int32_t  arenaSource_ = 0;
        // debug.phx_vcn_copy_mode: 0 (default) = <= 4 MiB WB copyback chunk over fbPhys_; 1 = WC chunk; 2 = BAR0 aper.
        volatile int32_t  copyMode_ = 0;
        // debug.phx_vcn_powerdown_mode: 0 (default) = Linux vcn_v4_0_stop_dpg_mode + SMU PowerDownVcn;
        // 1 = dpgStop only (skip SMU PowerDownVcn); 2 = keep-powered (skip dpgStop and SMU PowerDownVcn).
        volatile int32_t  powerDownMode_ = 0;
        phx_os_mutex *arenaLock_ = nullptr;
        // The MC-VA -> frame-buffer-PA / dynamic-BO-VA -> backing-PA page table the kernel programs into a VCN
        // MMHUB VMID. Freed in teardown(); also owns the dynamic BO mappings and the VA allocator.
        phx::vcn::VcnVmTable coherentPt_;
        bool     up_ = false;
        bool     dpgMode_ = false;
        uint32_t powerUps_ = 0, powerDowns_ = 0;
    } vcnHw_;

    // The boot bring-up's hardware seam (core/ip/mes11_bootstrap.h). Raw BAR0 dwords, the framebuffer aperture and
    // BAR2 doorbells -- the same primitives mesboot reaches through the debug selectors, minus the userspace
    // control. Every offset is the core's own fixed layout, so the adapter only bounds-checks; it never decides
    // where to write. Called with the GFXOFF hold and NO mutex (bootBringup runs off every lock).
    struct BootHw final : public phx::ip::BootIo {
        PhxBringup *d = nullptr;
        uint32_t rd(uint32_t reg) override;
        void     wr(uint32_t reg, uint32_t value) override;
        void     vramWr(uint64_t byteOff, uint32_t value) override;
        uint32_t vramRd(uint64_t byteOff) override;
        void     doorbell(uint64_t byteOff, uint64_t value) override;
        void     delayUs(uint32_t us) override;
        void     sleepUs(uint32_t us) override;
    } bootHw_;
    phx::ip::MesBootstrap mesBoot_;
    // 0 never run, 1 running, 2 succeeded, 3 failed (latched: never a second program of a live GPU).
    volatile UInt32 bootState_ = 0;
    phx::boot::SelfStartPolicy selfStartPolicy_{};
    volatile UInt32 ringFaults_ = 0;
    volatile UInt32 sdmaFaults_ = 0;
    volatile UInt32 surfShareManualOff_ = 0;
    volatile UInt32 surfShareWasEnabled_ = 0;
    uint32_t zcSurfShareProp_ = UINT32_MAX;
    uint32_t zcRingFaultProp_ = UINT32_MAX;
    uint32_t zcSdmaFaultProp_ = UINT32_MAX;
    bool            bootHwBound_ = false;

    // Selector 129's hardware seam: writes into the fixed fw_buf window and drives the PSP/SMU mailboxes through
    // the same primitives the debug selectors use. No caller-supplied address or path reaches it.
    struct FwStageHw final : public phx::ip::FwStageIo {
        PhxBringup *d = nullptr;
        phx::Status writeFwBuf(uint32_t offset, const void *data, uint32_t len) override;
        phx::Status pspDestroy() override;
        phx::Status pspCreate(uint32_t ringSize) override;
        phx::Status pspLoadToc(uint64_t tocMc, uint32_t size) override;
        phx::Status pspSetupTmr(uint64_t tmrMc, uint32_t size, uint64_t tmrPa) override;
        phx::Status pspLoadIpFw(uint32_t fwType, uint64_t mcAddr, uint32_t size) override;
        phx::Status pspAutoloadRlc() override;
        phx::Status smuSend(uint32_t msg, uint32_t param) override;
        void       delayMs(uint32_t ms) override;
    } fwStageHw_;
    phx::ip::FwStageBootstrap fwStage_;
    volatile UInt32 fwStageInit_ = 0;
    volatile UInt32 fwStageBusy_ = 0;
    void *bootFwTimer_ = nullptr;
    volatile UInt32 bootFwAttempted_ = 0;
    volatile UInt32 bootFwFailed_ = 0;
    volatile UInt32 bootFwInProgress_ = 0;
    volatile UInt32 bootFwStageActive_ = 0;

    static void watchdogTick(void *arg);
    static phx::Status bindBlocks(phx::ip::Device *dev, void *ctx);
    static void revokeEntry(void *user, uint64_t physLo, uint64_t physHi) {
        static_cast<PhxBringup *>(user)->revokeWindow(physLo, physHi);
    }
    static void pmTick(void *arg);
    static void bootFwTick(void *arg);
    void bootFwTick();
    bool stageEmbeddedBootFw();
    static int  smuBridge(void *ctx, uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after);

    void readFbLayout();
    void clearRingState();
    void gfxoffTick();       // the PM tick's idle evaluation (a no-op unless debug.phx_gfxoff = 1)
    uint32_t smuPoll() const;
    bool pspWaitTos(uint32_t timeoutMs) const;
    IOReturn pspRunCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]);
    void publishProps();
    void publishUmaProps();
    void publishGfxoffProps();
    void publishCtxRecoveryProps();
    void publishPmTelemetryProps(const phx::ip::PmState &pm);
    void publishHwProfileProps();
    void hdpFlush();
    void applyTuningInputs();
    void refreshHangTelemetry();   // Item 265: scheduler fault/reset/deviceLost -> the phx_hang_last_* cells + log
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
    phx_hw_profile_t    hwProfile_{};
    bool                hwProfileMatched_ = false;
    phx_vram_plan_t     vramPlan_{};
    bool                vramPlanValid_ = false;
    // Cached ctx-recovery telemetry snapshot so publishCtxRecoveryProps() writes IORegistry only on deltas.
    bool                ctxRecPropsPublished_ = false;
    uint32_t            ctxRecPropBanned_ = 0;
    uint32_t            ctxRecPropBansTotal_ = 0;
    uint32_t            ctxRecPropFastRejects_ = 0;
    uint32_t            ctxRecPropInnocentSaves_ = 0;
    uint32_t            ctxRecPropCompGraces_ = 0;
    uint32_t            ctxRecPropFailClosed_ = 0;
    uint32_t            ctxRecPropFailClosedTrips_ = 0;
    bool          debug_ = false;
    // `sleeping_` is the accepted-sleep latch the classifier uses: it stays true across a failed resume so a later
    // DidWake is retried instead of being mistaken for a duplicate. `powerStage_` is what the client reads.
    bool          sleeping_ = false;
    volatile UInt32 powerStage_ = static_cast<UInt32>(phx::mm::PowerStage::Awake);
    // What the accepted sleep managed, and whether a failed restore already failed closed. The restore flag is
    // latched so a retry cannot turn a tripped pool into "awake" by calling restore() a second time (it would
    // find no copies and answer Ok). Written only from setPowerState.
    phx::mm::SleepOutcome sleepOutcome_{};
    bool          restoreFailedClosed_ = false;
    UInt32        drainTimeouts_ = 0;   // LOCAL gate timeouts; not a count of OS sleep cancellations
    UInt32        resumeFails_ = 0;
    // Delivery record: one counter (and last tick) per kind/disposition. It answers "did THIS driver receive a
    // duplicate DidWake?", which the effect counter phx-surf-wakes cannot. See core/power_notify.h.
    phx::pmnotify::Log powerNotify_;
    volatile bool stopped_ = false;
    volatile UInt32 sysctlUp_ = 0;
    volatile UInt32 bringupState_ = 0;   // 0 not tried, 1 in progress, 2 up, 3 failed
    volatile UInt32 startupFlags_ = 0;   // phx-startup: kStartup* bits, monotonically OR-ed
    UInt32        publishedStartup_ = 0; // under stateLock_: the last value written to the registry
    volatile UInt32 claimed_ = 0;        // 1 after claimAccel registered the accelerator match (once per boot)
    volatile SInt32 sessionOpen_ = 0;
    volatile SInt32 surfShareGate_ = 0;  // debug.phx_surfshare: selector 23's mutating ops, DEFAULT OFF
    volatile SInt32 connSeq_ = 0;        // a per-connection id: ARM/COMPOSITE/CANCEL are connection-scoped, not pid
    // Display pins (one per scanning slot). Each holds one SurfaceShare reference over the exact backing the DCN
    // branch programmed, so neither a producer's release nor a reset can free pages that may still be scanned.
    struct DcnLease {
        bool      used = false;
        uint64_t  token = 0;
        phx::mm::SharedRef ref{};
        uint32_t  surfaceID = 0, plane = 0, head = 0, backingRef = 0;
        uint64_t  seq = 0;          // the composited version the pin was taken for (0 = none)
        void     *identity = nullptr;
    };
    static constexpr uint32_t kDcnLeases = 16;
    DcnLease      dcnLeases_[kDcnLeases]{};
    uint64_t      dcnLeaseToken_ = 0;
    phx_os_mutex *dcnLock_ = nullptr;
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
    // debug.phx_gfxoff (RW, DEFAULT 0) and its read-only observables. Gate off = the controller is inert: no lock,
    // no MMIO, no SMU, so boot/runtime register traffic is byte-identical to v0.4.0. The state/ref/counters are
    // copied here by refreshSysctls so the rows stay plain int32 cells.
    phx::ip::Gfxoff        gfxoff_;
    phx::pm::SmuPmPolicy    smuPmPolicy_;
    int32_t                gfxoffGate_ = 0;
    volatile int32_t       gfxoffSdmaUnhalt_ = 0;   // opt-in (default 0): safe SDMA0 unhalt without phxdebug=1
    bool                   gfxoffSdmaUnhaltDone_ = false;
    volatile int32_t       gfxoffMs_ = static_cast<int32_t>(kGfxoffIdleMs);
    volatile int32_t       gfxoffStateSys_ = 0, gfxoffRefSys_ = 0, gfxoffEntriesSys_ = 0;
    volatile int32_t       gfxoffErrorsSys_ = 0, gfxoffSdmaSys_ = -1, gfxoffWakesSys_ = 0;
    volatile int32_t       gfxoffReasonSys_ = 0, gfxoffEntryUsSys_ = 0;
    volatile int64_t       gfxoffSdmaF32Sys_ = -1, gfxoffSdmaCntlSys_ = -1, gfxoffSdmaCgcgSys_ = -1;
    volatile int64_t       gfxoffSdmaStatusSys_ = -1, gfxoffSdmaRbCntlSys_ = -1;
    uint32_t               gfxoffSeenResets_ = 0;
    int32_t                gfxoffPropEnabled_ = -1;
    uint32_t               gfxoffPropEntries_ = 0;
    int32_t                gfxoffPropSdmaHalted_ = -2;
    bool                   gfxoffPropsPublished_ = false;
    // debug.phx_pm_gfx_min: the opt-in floor that debug.phx_pm_mode 1/2 applies (MHz, 0 = the PMFW's own
    // MinGfxClk). Its own additive row, so the pinned 71-row live table stays byte-identical; applyTuningInputs()
    // latches it into PmConfig every tick, and phxpm::clampRange keeps it inside [dpmMin, dpmMax] and <= SoftMax.
    volatile int32_t       pmGfxMin_ = 0;
    // ---- opt-in SMU power-limit leveling (debug.phx_pm_power_limit_mw), its own additive rows ----------------
    // The pinned 71-row live table stays byte-identical. All DEFAULT 0: with the gate at 0 nothing is ever sent.
    // The kernel backend registers variable-backed sysctls only (no proc handler), so the write itself cannot be
    // refused at the sysctl layer; the value is VALIDATED AND LATCHED here on the PM tick instead, and an
    // out-of-range write is logged, counted in pmPowerLimitRejected_, and ignored. A refused write never reaches
    // the firmware and never becomes an EAGAIN, so XNU's sysctl_root() cannot spin on it.
    volatile int32_t       pmPowerLimitMw_ = 0;      // the requested target (mW); 0 = disabled
    volatile int32_t       pmPowerLimitHold_ = 0;    // 0 = one-shot, 1 = re-apply every ~2 s
    volatile int32_t       pmPowerLimitApplied_ = 0; // read-only: the mW a completed sequence accepted
    volatile int32_t       pmPowerLimitErrors_ = 0;  // read-only: refused/failed sequences
    volatile int32_t       pmPowerLimitRejected_ = 0; // read-only: writes refused by the bounds check
    // The SMU's own power limits, read back from SmuMetrics_t every PM tick (read-only telemetry).
    volatile int32_t       pmStapmOpnMw_ = 0, pmStapmCurMw_ = 0;
    // SMU13 ThrottlerStatus diagnostics (read-only rows, updated on the PM tick from PmState::throttlerDiag):
    // mask_seen is the OR of every sample, edc_gfx_* tracks transient vs sustained bit-12 pulses, hard_count
    // counts thermal/TDC/PROCHOT/EDC_CPU/reserved samples.
    volatile int32_t       pmThrottlerMaskSeenSys_ = 0;
    volatile int32_t       pmThrottlerHardCountSys_ = 0;
    volatile int32_t       pmEdcGfxCountSys_ = 0;
    volatile int32_t       pmEdcGfxConsecSys_ = 0;
    volatile int32_t       pmEdcGfxMaxConsecSys_ = 0;
    int32_t                pmPowerLimitLatched_ = 0; // what the core was last asked for (0 = nothing asked)
    uint32_t               lastPmPropUpdates_ = 0;
    uint64_t               lastPmPropNs_ = 0;
    // Wave 8B RC3: last clientWaitTimeouts value whose exact WaitTimeout ticket was copied into the read-only
    // debug.phx_wait_timeout_last_* rows. gpuLock is only taken when this changes (rare), preserving the PM tick's
    // lock-free fast path.
    uint32_t               waitTimeoutSnapCount_ = 0;
    phx::telemetry::PhxTelemetryTracker telemetry_;
    phx::vcn::Device        vcn_;

    // debug.phx_vcn_vt (its own row, outside the pinned 66) and the read-only VCN observables. The sysctl points at
    // vcnGate_ directly; the Device gate is latched from it on every VCN selector, so a runtime write is honoured.
    int32_t  vcnGate_ = 0;
    volatile int32_t vcnGpuVmGate_ = 0;   // debug.phx_vcn_gpuvm: dynamic VCN GPUVM gate, DEFAULT 0
    phx::vcn::AutoBootState vcnAutoState_{};
    bool vcnAutoAllowed_ = false;
    phx::vcn::RescueArgs vcnAutoArgs_{};
    volatile int64_t vcnDecodesSys_ = 0, vcnEncodesSys_ = 0, vcnErrorsSys_ = 0;
    volatile int64_t vcnBulkOpsSys_ = 0, vcnArenaOpsSys_ = 0;   // selector 127 / 126 successful copies
    volatile int64_t vcnGpuVmBosSys_ = 0, vcnGpuVmBytesSys_ = 0;
    volatile int32_t vcnCtxSys_ = 0, vcnPowerRefSys_ = 0, vcnResetsSys_ = 0, vcnGpuVmFaultsSys_ = 0;

    void         *watchdogTimer_ = nullptr;
    void         *pmTimer_ = nullptr;

    // ---- PSP debug state (selector 101), exactly the live kext's offsets --------------------------------
    uint64_t ringMc_ = 0, ringOff_ = 0, cmdOff_ = 0, cmdMc_ = 0, fenceOff_ = 0, fenceMc_ = 0;
    uint32_t fenceCounter_ = 0;
    uint64_t tmrOff_ = 0, tmrMc_ = 0, tmrSize_ = 0;
    uint64_t fwBufOff_ = 0, fwBufMc_ = 0, fwBufSize_ = 0;
    bool     tmrSetUp_ = false;
    IOBufferMemoryDescriptor *sysBuf_ = nullptr;

    // ---- Item 265 P1: durable first-fault / reset / device-lost telemetry ------------------------------------
    // Additive read-only sysctl cells (their own table, registered by registerHangTelemetrySysctls so the pinned
    // 71-row live table stays byte-identical). Updated by refreshHangTelemetry() from the scheduler on every
    // watchdog tick / PM tick and right after a soft reset. Copied here because the sysctl rows point at stable
    // cells, never at the scheduler's lock-protected history.
    volatile int32_t hangLastReason_ = 0, hangLastStage_ = 0, hangLastQueue_ = 0, hangLastGeneration_ = 0;
    volatile int32_t hangLastVmid_ = 0, hangLastPid_ = 0, hangLastCtx_ = 0, hangLastIbDw_ = 0;
    volatile int32_t hangLastWptr_ = 0, hangLastRptr_ = 0, hangLastLaterEvents_ = 0, hangLastResets_ = 0;
    volatile int64_t hangLastSeq_ = 0, hangLastFence_ = 0, hangLastIbVa_ = 0, hangLastVmFaultAddr_ = 0;
    volatile int64_t hangLastGrbmStatus_ = 0, hangLastGrbmStatus2_ = 0, hangLastCpStat_ = 0, hangLastRlcStat_ = 0;
    volatile int64_t hangLastVmFaultStatus_ = 0;
    volatile int32_t softResetAttemptsSys_ = 0, softResetProbeOkSys_ = 0, softResetProbeFailSys_ = 0;
    volatile int32_t softResetFailSys_ = 0, softResetLastMsSys_ = 0, softResetLastStatusSys_ = 0;
    volatile int32_t softResetMesOkSys_ = 0, softResetGrbmUsedSys_ = 0, softResetTlbFailSys_ = 0;
    volatile int32_t softResetRetryCapSys_ = 0, deviceLostSys_ = 0, deviceLostReasonSys_ = 0;
    volatile SInt32 hangSnapDone_ = 0;     // the retained first-fault snapshot has been copied and logged once
    volatile SInt32 deviceLostLogged_ = 0; // the device-lost latch has been reported (log once)

    // ---- the sysctl table's storage: 'i' rows in ints_, 'q' rows in quads_, indexed by Var ---------------
    int32_t  ints_[phx::v2::kVarCount];
    int64_t  quads_[phx::v2::kVarCount];
    struct phx_os_sysctl_def sysctlDefs_[phx::v2::kSysctlCount];
    void *sysctlVar(uint32_t i);
};
