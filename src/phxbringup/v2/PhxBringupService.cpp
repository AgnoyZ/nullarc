// SPDX-License-Identifier: MIT
// PhxBringupService.cpp — IOKit lifecycle, IORegistry/sysctls, BAR mapping, and the PSP/SMU debug mailbox.
//
// Nothing in this file decides what a BO is, where a page table goes, when a ring has space, or whether the UMA
// pool may hand out a slot: those are core/'s (phx_mm.h, phx_vm.h, phx_sched.h, phx_ip.h). What is here is the
// part that must be here -- the IOService, the provider's BARs, the identity the live scripts read, the two
// timers, the PM gate around them, and the byte-level mailbox the debug selectors speak.
#include "PhxBringupService.h"
#include "PhxV2Backend.h"
#include "PhxNativeClient.h"
#include "../amd/phx_vcn40.h"
#include "../core/phx_atomic.h"
#include "../core/vcn/vcn_ring.h"
#include "../core/vcn/vcn_arena.h"
#include "../core/vcn/phx_vcn_embedded_fw.h"
#include "../core/ip/boot_fw_embedded.h"
#include "../core/pm/phx_pm_policy.cpp"
#ifndef PHX_VCN_FW_EMBEDDED
#include "../core/vcn/phx_vcn_fw_stub.h"
#endif

#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/random.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/OSAtomic.h>
#include <string.h>

using namespace phx::v2;
namespace ip = phx::ip;
namespace sched = phx::sched;
namespace vm = phx::vm;
namespace mm = phx::mm;

// ---- the PSP ring frame (64 B), the live kext's PhxGfxRbFrame ------------------------------------------------
struct PhxGfxRbFrame {
    uint32_t cmd_buf_addr_lo, cmd_buf_addr_hi, cmd_buf_size;
    uint32_t fence_addr_lo, fence_addr_hi, fence_value;
    uint32_t sid_lo, sid_hi;
    uint8_t vmid, frame_type, reserved1[2];
    uint32_t reserved2[7];
} __attribute__((packed));
static_assert(sizeof(PhxGfxRbFrame) == 64, "PhxGfxRbFrame must be 64 B");

// The core's interfaces carry virtual destructors, so every class deriving from one gets a deleting destructor in
// its vtable -- and that slot references the global operator delete even though nothing in the shell ever deletes
// such an object (the pools, the gate, the scheduler and the spaces are members of the service, not heap objects).
// The kernel's operator delete would be a C++ runtime import, which gate K2 forbids in a kext image. Defining it
// here keeps the image free of the runtime, and makes a mistaken delete a log line instead of a silent free of a
// pointer IOFree was never given.
void operator delete(void *p) noexcept {
    if (p) IOLog("PhxBringup: operator delete(%p): a plain C++ object was deleted\n", p);
}
void operator delete(void *p, size_t) noexcept { operator delete(p); }

OSDefineMetaClassAndStructors(PhxBringup, IOService)

// The schema row is a variable-backed sysctl; 1 names the layout p0_snapshot.py/p0_verdict.py parse.
static int32_t gPmNotifySchema = static_cast<int32_t>(phx::pmnotify::kVersion);

// The one entropy source the surface registry's cookie key is allowed to use. read_random() is the kernel CSPRNG
// (sys/random.h); it fills exactly `len` bytes, and a zero draw is still rejected by phx::secureU64. The callback
// shape (phx_random_bytes_fn) exists so the same registry is testable on the host with an injected source.
static bool phxKernelRandomBytes(void *ctx, void *buf, size_t len) {
    (void)ctx;
    if (!buf || len == 0 || len > static_cast<size_t>(UINT32_MAX)) return false;
    read_random(buf, static_cast<u_int>(len));
    return true;
}

// ---- the adapters ----------------------------------------------------------------------------------------------
bool PhxBringup::GpuMapper::gpuReady() const { return d->gpuReady(); }
uint64_t PhxBringup::GpuMapper::gpuRetired() const { return d->gpuRetired(); }
bool PhxBringup::GpuMapper::gpuBusy(uint64_t seq) const { return seq != 0 && d->gpuReady() && d->gpuRetired() < seq; }
bool PhxBringup::GpuMapper::mapSys(uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size) {
    return d->mapSys(vmid, va, mem, off, size);
}
bool PhxBringup::GpuMapper::mapShared(uint32_t vmid, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size,
                                      bool writable) {
    return d->mapSharedRange(vmid, va, mem, off, size, writable);
}
bool PhxBringup::GpuMapper::mapUma(uint32_t vmid, uint64_t va, uint64_t ownerId, uint32_t umaSlot, uint64_t umaSerial,
                                   uint64_t off, uint64_t size, bool executable) {
    return d->mapUma(vmid, va, ownerId, umaSlot, umaSerial, off, size, executable);
}
bool PhxBringup::GpuMapper::unmap(uint32_t vmid, uint64_t va, uint64_t size) { return d->unmapRange(vmid, va, size); }
uint64_t PhxBringup::Retire::gpuRetired() const { return d->gpuRetired(); }

bool PhxBringup::AliasReverify::verifyAlias(uint32_t *same, uint32_t *total, uint32_t *nonZero) {
    const bool matched = d->verifyUmaAliasReadOnly(false);
    if (same) *same = __atomic_load_n(&d->umaAliasSame_, __ATOMIC_ACQUIRE);
    if (total) *total = __atomic_load_n(&d->umaAliasTotal_, __ATOMIC_ACQUIRE);
    if (nonZero) *nonZero = __atomic_load_n(&d->umaAliasNonZero_, __ATOMIC_ACQUIRE);
    return matched;
}

// tools/build34_uma_stage.py:273-307, line for line: map 16 MiB of phx-fb-phys write-combined and sample 4096
// stride-spaced dwords against BAR0. The first sample can be all black before desktop scanout, hence the
// re-callable form: the UMA pool calls it again on admission (publishProps=false; the PM tick republishes).
bool PhxBringup::verifyUmaAliasReadOnly(bool publishProps) {
    if (!fbAper_ || fbAperLen_ < (16ull << 20) || !fbPhys_) {
        __atomic_store_n(&umaAliasMatched_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&umaAliasSame_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&umaAliasTotal_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&umaAliasNonZero_, 0, __ATOMIC_RELEASE);
        return false;
    }
    const uint64_t probeBytes = 16ull << 20;
    IODeviceMemory *dm = IODeviceMemory::withRange(fbPhys_, probeBytes);
    if (!dm) return false;
    IOMemoryMap *alias = dm->map(kIOMapWriteCombineCache);
    dm->release();
    if (!alias) return false;
    const volatile uint32_t *a = reinterpret_cast<const volatile uint32_t *>(alias->getVirtualAddress());
    const volatile uint32_t *b = reinterpret_cast<const volatile uint32_t *>(fbAper_->getVirtualAddress());
    const uint64_t words = probeBytes / 4;
    const uint64_t step = words / 4096u;
    uint32_t same = 0, total = 0, nonZero = 0;
    for (uint64_t w = 0; w < words && total < 4096u; w += step, ++total) {
        const uint32_t va = a[w], vb = b[w];
        same += (va == vb) ? 1u : 0u;
        nonZero += (vb != 0) ? 1u : 0u;
    }
    alias->release();
    const bool matched = phx::uma::aliasVerificationMatches(same, total, nonZero);
    __atomic_store_n(&umaAliasSame_, same, __ATOMIC_RELEASE);
    __atomic_store_n(&umaAliasTotal_, total, __ATOMIC_RELEASE);
    __atomic_store_n(&umaAliasNonZero_, nonZero, __ATOMIC_RELEASE);
    __atomic_store_n(&umaAliasMatched_, matched ? 1 : 0, __ATOMIC_RELEASE);
    if (publishProps) {
        setProperty("phx-uma-alias-matched", matched);
        setProperty("phx-uma-alias-same", static_cast<unsigned long long>(same), 32);
        setProperty("phx-uma-alias-total", static_cast<unsigned long long>(total), 32);
        setProperty("phx-uma-alias-nonzero", static_cast<unsigned long long>(nonZero), 32);
        pubAliasMatched_ = matched ? 1 : 0;
        pubAliasSame_ = same; pubAliasTotal_ = total; pubAliasNonZero_ = nonZero;
    }
    return matched;
}

void PhxBringup::publishAliasProps() {
    const int32_t matched = __atomic_load_n(&umaAliasMatched_, __ATOMIC_ACQUIRE);
    const uint32_t same = __atomic_load_n(&umaAliasSame_, __ATOMIC_ACQUIRE);
    const uint32_t total = __atomic_load_n(&umaAliasTotal_, __ATOMIC_ACQUIRE);
    const uint32_t nonZero = __atomic_load_n(&umaAliasNonZero_, __ATOMIC_ACQUIRE);
    if (matched == pubAliasMatched_ && same == pubAliasSame_ && total == pubAliasTotal_ &&
        nonZero == pubAliasNonZero_)
        return;
    setProperty("phx-uma-alias-matched", matched != 0);
    setProperty("phx-uma-alias-same", static_cast<unsigned long long>(same), 32);
    setProperty("phx-uma-alias-total", static_cast<unsigned long long>(total), 32);
    setProperty("phx-uma-alias-nonzero", static_cast<unsigned long long>(nonZero), 32);
    pubAliasMatched_ = matched; pubAliasSame_ = same; pubAliasTotal_ = total; pubAliasNonZero_ = nonZero;
}

// ---- start -----------------------------------------------------------------------------------------------------
bool PhxBringup::start(IOService *provider) {
    // First durable marker: every step below is a stage boundary, so the next boot's kernel log names the first
    // step that failed even when the failure happens before registerService() and no service node exists.
    IOLog("PhxBringup: v2 start entry (build %u)\n", kKextBuild);
    int dummy = 0;
    char policyArgs[128] = {};
    if (PE_parse_boot_argn("-phxoff", &dummy, sizeof(dummy))) strlcat(policyArgs, "-phxoff ", sizeof(policyArgs));
    if (PE_parse_boot_argn("-phxbringupoff", &dummy, sizeof(dummy))) strlcat(policyArgs, "-phxbringupoff ", sizeof(policyArgs));
    if (PE_parse_boot_argn("-phxselfstart_off", &dummy, sizeof(dummy))) strlcat(policyArgs, "-phxselfstart_off ", sizeof(policyArgs));
    if (PE_parse_boot_argn("-phxzc_off", &dummy, sizeof(dummy))) strlcat(policyArgs, "-phxzc_off ", sizeof(policyArgs));
    selfStartPolicy_ = phx::boot::SelfStartPolicy::fromBootArgs(policyArgs);
    if (PE_parse_boot_argn("-phxoff", &dummy, sizeof(dummy)) || PE_parse_boot_argn("-phxbringupoff", &dummy, sizeof(dummy))) {
        IOLog("PhxBringup: v2 start skipped by global/rescue boot argument\n");
        return false;
    }
    if (!IOService::start(provider)) {
        IOLog("PhxBringup: v2 IOService::start failed\n");
        return false;
    }
    stopped_ = false;
    pci_ = OSDynamicCast(IOPCIDevice, provider);
    if (!pci_) {
        IOLog("PhxBringup: v2 provider is not an IOPCIDevice\n");
        return false;
    }
    pci_->retain();

    // Identity first: "which GPU is this?" is answered from the PCI ids, before anything touches a register.
    {
        const uint16_t v = pci_->configRead16(0), dv = pci_->configRead16(2);
        const uint8_t rev = pci_->configRead8(8);
        const uint16_t sv = pci_->configRead16(0x2c), sd = pci_->configRead16(0x2e);
        IOLog("PhxBringup: v2 provider %04x:%04x rev %02x\n", v, dv, rev);
        topology_ = phx_find_topology(v, dv, rev, sv, sd);
        const uint16_t cuHint = topology_ ? static_cast<uint16_t>(topology_->cu_active_number) : PHX_CU_COUNT_UNKNOWN;
        hwProfileMatched_ = phx_hw_profile_lookup(v, dv, rev, cuHint, &hwProfile_);
        if (topology_) {
            setProperty("phx-topology-cu", static_cast<unsigned long long>(topology_->cu_active_number), 32);
            setProperty("phx-topology-rb", static_cast<unsigned long long>(topology_->num_rb_pipes), 32);
            IOLog("PhxBringup: topology matched: %u active CUs, %u RBs for device 0x%04x:0x%04x\n",
                  topology_->cu_active_number, topology_->num_rb_pipes, v, dv);
        }
        publishHwProfileProps();
    }

    PMinit();
    provider->joinPMtree(this);
    static IOPMPowerState pmStates[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, IOPMDeviceUsable, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}
    };
    // A new service instance gets a new nonce; the userspace side binds it to kern.bootsessionuuid and the
    // kext UUID. Must precede registerPowerDriver(): the platform may call setPowerState immediately after.
    powerNotify_.reset(phx::pmnotify::sessionFrom(mach_continuous_time(), pci_->getRegistryEntryID(),
                                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this))));
    registerPowerDriver(this, pmStates, 2);

    {
        const uint16_t cmd = pci_->configRead16(kIOPCIConfigCommand);
        setProperty("phx-pci-cmd-before", static_cast<unsigned long long>(cmd), 16);
        pci_->setBusMasterEnable(true);
        pci_->setMemoryEnable(true);
        setProperty("phx-pci-cmd-after", static_cast<unsigned long long>(pci_->configRead16(kIOPCIConfigCommand)), 16);
    }

    mmio_ = pci_->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    fbAper_ = pci_->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    doorbellMap_ = pci_->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    if (!mmio_ || !fbAper_) {
        IOLog("PhxBringup: BAR5 or BAR0 did not map\n");
        teardown();
        return false;
    }
    fbAperLen_ = fbAper_->getLength();
    fbAperPhys_ = fbAper_->getPhysicalAddress();

    uint32_t dbg = 0;
    debug_ = PE_parse_boot_argn("phxdebug", &dbg, sizeof(dbg)) && dbg == 1;

    struct phx_os_pci_info info;
    memset(&info, 0, sizeof(info));
    info.vendor = pci_->configRead16(0);
    info.device = pci_->configRead16(2);
    info.revision = pci_->configRead8(8);
    info.subsys_v = pci_->configRead16(0x2c);
    info.subsys_d = pci_->configRead16(0x2e);
    info.bar0_phys = fbAperPhys_;
    info.bar0_len = fbAperLen_;
    info.bar2_len = doorbellMap_ ? doorbellMap_->getLength() : 0;
    info.bar5_len = mmio_->getLength();
    os_ = phx_os_ctx_create(&info);
    if (!os_) {
        IOLog("PhxBringup: v2 phx_os_ctx_create failed\n");
        teardown();
        return false;
    }

    // HDP flush window: the NBIO remap register holds the BAR5 byte offset where writing 0 drains the host data
    // path. Accept it only if it is a plausible dword offset inside the aperture (the live start()).
    {
        volatile uint32_t *m = reinterpret_cast<volatile uint32_t *>(mmio_->getVirtualAddress());
        const uint32_t remap = m[PHX_NBIO_REMAP_HDP_MEM_FLUSH_CNTL];
        if (remap && remap != 0xFFFFFFFFu && (remap & 3) == 0 && static_cast<uint64_t>(remap) + 4 <= mmio_->getLength())
            hdpFlushDword_ = remap >> 2;
    }
    phx_os_iokit_attach(os_, reinterpret_cast<volatile uint32_t *>(mmio_->getVirtualAddress()),
                        mmio_->getLength() / 4, hdpFlushDword_);
    setProperty("phx-hdp-flush-dword", static_cast<unsigned long long>(hdpFlushDword_), 32);

    readFbLayout();
    aperture_.fb = reinterpret_cast<uint8_t *>(fbAper_->getVirtualAddress());
    aperture_.fbBytes = fbAperLen_;
    if (doorbellMap_) {
        aperture_.doorbell = reinterpret_cast<uint8_t *>(doorbellMap_->getVirtualAddress());
        aperture_.doorbellBytes = doorbellMap_->getLength();
    }

    stateLock_ = phx_os_mutex_alloc(os_, "v2-state", PHX_OS_RANK_NONE);
    gpuLock_ = phx_os_mutex_alloc(os_, "v2-gpu", PHX_OS_RANK_GPU);
    pspLock_ = phx_os_mutex_alloc(os_, "v2-psp", PHX_OS_RANK_SMU);
    telemetryLock_ = phx_os_mutex_alloc(os_, "v2-telemetry", PHX_OS_RANK_TELEMETRY);
    sysctlLock_ = phx_os_mutex_alloc(os_, "v2-sysctl", PHX_OS_RANK_NONE);
    dcnLock_ = phx_os_mutex_alloc(os_, "v2-dcn-lease", PHX_OS_RANK_NONE);
    if (!stateLock_ || !gpuLock_ || !pspLock_ || !telemetryLock_ || !sysctlLock_) {
        IOLog("PhxBringup: v2 lock allocation failed\n");
        teardown();
        return false;
    }

    for (uint32_t i = 0; i < kSysctlCount; i++) {
        ints_[i] = static_cast<int32_t>(kSysctls[i].def);
        quads_[i] = kSysctls[i].def;
    }
    budget_.init(os_);
    for (uint32_t i = 0; i < phx::vm::kMaxCtx; i++) {
        spaces_[i].init(os_);
        spaces_[i].budget = &budget_;   // Item 268: page-table refusals count in debug.phx_mem_ref_pt / _alloc
        ctxInUse_[i] = false;
    }
    retire_.d = this;
    umaRetire_.d = this;
    gpuMapper_.d = this;
    lender_.init(os_, spaces_, &retire_);
    budget_.setCapMb(ints_[static_cast<uint32_t>(Var::MemCapMb)]);

    phx::sched::Ops ops{};
    ops.ctx = this;
    ops.killWaves = [](void *c, uint32_t vmid, bool all) {
        static_cast<PhxBringup *>(c)->schedKillWaves(vmid, all);
    };
    ops.softReset = [](void *c, phx::sched::ResetPlan *plan) -> phx::Status {
        return static_cast<PhxBringup *>(c)->schedSoftReset(plan);
    };
    ops.gpuTime = [](void *c, int32_t pid, uint64_t ns, bool hw) {
        static_cast<PhxBringup *>(c)->telemetryGpuTime(pid, ns, hw);
    };
    ops.noteSubmit = [](void *c, int32_t pid, uint64_t ns) { static_cast<PhxBringup *>(c)->telemetrySubmit(pid, ns); };
    // The first-fault snapshot resolves the process name once, at capture time (Gpu -> Telemetry ascending).
    ops.procName = [](void *c, int32_t pid, char *out, uint32_t cap) -> uint32_t {
        return static_cast<PhxBringup *>(c)->telemetryName(pid, out, cap);
    };
    if (sched_.init(os_, &aperture_, fbMcBase_, gpuLock_, &lender_, ops) != phx::Status::Ok) {
        IOLog("PhxBringup: v2 scheduler init failed\n");
        teardown();
        return false;
    }
    sched_.hangMs = ints_[static_cast<uint32_t>(Var::HangMs)];
    sched_.tsEnable = ints_[static_cast<uint32_t>(Var::GpuTs)];

    // Surface sharing (selector 23) and the async version fence: one device-wide registry and one state machine,
    // shared by every client's BoTable. The cookie KEY is drawn from the kernel CSPRNG (read_random) at start, not
    // derived from framebuffer geometry: geometry is stable across boots and visible to every local process, which
    // made the old 32-bit tag forgeable. A failed entropy draw fails closed (the registry does not initialise, so
    // selector 23 reports NotReady). The registry's epoch is moved by surfaceTick() whenever the scheduler's
    // GENERATION changes (a GPU soft reset), so a cookie minted before a reset never imports after it. An accepted
    // system sleep is a separate event: it fails the async versions through SurfaceReady::deviceSlept() (see
    // setPowerState) and deliberately leaves the cookie epoch alone, because an IOSurface backing is system memory
    // that the sleep preserves. Existing references are NOT yanked: a client that is still draining keeps its
    // mapping until it releases.
    surfaceRetire_.d = this;
    shareGen_ = __atomic_load_n(&sched_.generation, __ATOMIC_ACQUIRE);
    // The identity-release callback gives the registry a way to hand every retained IOSurface reference back when
    // an entry is released, joined redundantly, or drained at service stop. The registry never dereferences it.
    if (share_.init(os_, nullptr, fbPhys_ ^ (fbSize_ >> 12) ^ 0x50485353ull, &PhxBringup::releaseSurfaceIdentity,
                    nullptr, &phxKernelRandomBytes, nullptr) != phx::Status::Ok ||
        surfaces_.init(os_, nullptr, &surfaceRetire_, phx::sched::kSrMaxWaitNs) != phx::Status::Ok) {
        IOLog("PhxBringup: v2 surface registry init failed\n");
        teardown();
        return false;
    }

    // The UMA pool: probe only. probe() reads registers and the boot-args map; it never waits for firmware.
    // The read-only alias check runs once here, after BAR0 is mapped. A black boot screen can make it miss; the
    // pool will ask for it again (aliasVerify_) when a client's queryHiPool/alloc tries to admit high-UMA.
    verifyUmaAliasReadOnly(true);
    phx::mm::FbGeometry fb{};
    fb.physBase = fbPhys_;
    fb.mcBase = fbMcBase_;
    fb.fbBytes = fbSize_;
    fb.bar0Bytes = fbAperLen_;
    fb.aliasMatched = __atomic_load_n(&umaAliasMatched_, __ATOMIC_ACQUIRE) != 0;
    fb.aliasSame = __atomic_load_n(&umaAliasSame_, __ATOMIC_ACQUIRE);
    fb.aliasTotal = __atomic_load_n(&umaAliasTotal_, __ATOMIC_ACQUIRE);
    fb.aliasNonZero = __atomic_load_n(&umaAliasNonZero_, __ATOMIC_ACQUIRE);
    uma_.init(os_, &umaRetire_);
    aliasVerify_.d = this;
    uma_.setAliasVerifier(&aliasVerify_);
    phx::mm::UmaPool::Probe probe{};
    uma_.probe(fb, &probe);
    // Phase 2 hardware generalization: evaluate phx_vram_policy against the live framebuffer + BAR0 geometry.
    // On the 4 GiB Phoenix1/Hawk Point 780M baseline this validates bit-for-bit parity with the existing safe layout
    // (64 MiB pilot at 0x10000000, 64 MiB top reserve, low-BAR0 console/cursor/FW/TMR/VCN windows) and publishes
    // read-only IORegistry diagnostics without altering the live UmaPool window admission path.
    {
        const bool isApu = hwProfileMatched_ ? hwProfile_.is_apu : true;
        const phx_hw_profile_t *profPtr = hwProfileMatched_ ? &hwProfile_ : nullptr;
        vramPlanValid_ = (phx_vram_plan_compute_ex(isApu, fbSize_, fbAperLen_, 0ull, profPtr, &vramPlan_) == PHX_VRAM_OK)
                         && phx_vram_plan_verify_invariants(&vramPlan_);
    }
    uma_.setMode(ints_[static_cast<uint32_t>(Var::UmaVram)]);
    s4_.init(os_, &uma_, &PhxBringup::revokeEntry, this);
    uma_.setObserver(&s4_);
    if (pmGate_.init(os_) != phx::Status::Ok) {
        IOLog("PhxBringup: v2 PM gate init failed\n");
        teardown();
        return false;
    }

    // The IP DAG. early_init only: a cold boot must not wait for firmware here. hwInitAll runs on the first
    // adoptQueue (the point at which userspace says the GPU is to be driven).
    phx::ip::PmConfig pm{};
    pm.periodMs = 0;   // one timer: the shell's, behind the counted gate
    phx::pm::PolicyArgs parsedPmArgs{};
    int pmArg = 0;
    parsedPmArgs.bringupOff = PE_parse_boot_argn("-phxoff", &pmArg, sizeof(pmArg)) ||
                              PE_parse_boot_argn("-phxbringupoff", &pmArg, sizeof(pmArg));
    parsedPmArgs.pmOff = PE_parse_boot_argn("-phxpm_off", &pmArg, sizeof(pmArg));
    parsedPmArgs.cgOff = PE_parse_boot_argn("-phxpm_cg_off", &pmArg, sizeof(pmArg));
    if (PE_parse_boot_argn("-phxpm_mode", &pmArg, sizeof(pmArg)) || PE_parse_boot_argn("phxpm_mode", &pmArg, sizeof(pmArg))) {
        parsedPmArgs.modePresent = true;
        if (pmArg < 0 || pmArg > 2) parsedPmArgs.invalid = true; else parsedPmArgs.mode = pmArg;
    }
    if (PE_parse_boot_argn("-phxpm_gfx_min", &pmArg, sizeof(pmArg)) || PE_parse_boot_argn("phxpm_gfx_min", &pmArg, sizeof(pmArg))) {
        parsedPmArgs.gfxMinPresent = true;
        if (pmArg < 0 || pmArg > 4000) parsedPmArgs.invalid = true; else parsedPmArgs.gfxMin = pmArg;
    }
    const phx::pm::PolicyConfig pmPolicy = phx::pm::SmuPmPolicy::resolve(parsedPmArgs);
    smuPmPolicy_.initialize(pmPolicy);
    if (pmPolicy.enabled) {
        pm.mode = pmPolicy.mode;
        pm.gfxMin = pmPolicy.gfxMin;
        pm.cg = pmPolicy.cg;
        ints_[static_cast<uint32_t>(Var::PmMs)] = 250;
        ints_[static_cast<uint32_t>(Var::PmMode)] = pm.mode;
        ints_[static_cast<uint32_t>(Var::PmCg)] = pm.cg;
        pmGfxMin_ = pm.gfxMin;
    }
    ip::PmConfig &slots = ip::smu13Config();
    slots = pm;
    ipDev_.count = 0;
    const phx::Status ipr = ipDev_.init(os_, this, &PhxBringup::smuBridge, &PhxBringup::bindBlocks, this);
    if (ipr != phx::Status::Ok) {
        IOLog("PhxBringup: v2 IP block init failed (%d)\n", static_cast<int>(ipr));
        teardown();
        return false;
    }
    IOLog("PhxBringup: v2 IP blocks bound (%u)\n", ipDev_.count);
    ipDev_.earlyInitAll();

    // Sysctl registration is LAZY, from the first user client (newUserClient), exactly as the live kext does: a
    // boot-collection kext starts before BSD, where the debug node may not exist yet, so registering here would
    // silently depend on start() ordering. The startup tool's first HELLO/QUERYINFO is what brings the table up
    // (see registerSysctlsOnce), and the startup contract makes the tool READ BACK debug.phx_wait_timeouts so the
    // registration is verified as a startup step rather than assumed.

    publishProps();
    publishUmaProps();

    watchdogTimer_ = nullptr;
    pmTimer_ = nullptr;
    // DPG gating, i.e. release the VCN before the SMU goes away
    vcnHw_.d = this;
    vcnHw_.arenaLock_ = phx_os_mutex_alloc(os_, "v2-vcn-arena", PHX_OS_RANK_NONE);
    vcnHw_.gpuVmGateLock_ = phx_os_mutex_alloc(os_, "v2-vcn-gpuvm", PHX_OS_RANK_NONE);
    if (!vcnHw_.arenaLock_ || !vcnHw_.gpuVmGateLock_ || vcn_.init(os_, &vcnHw_) != phx::Status::Ok) {
        IOLog("PhxBringup: v2 VCN device init failed\n");
        teardown();
        return false;
    }
    // debug.phx_vcn_vt is DEFAULT OFF, and this boot arg only seeds the default: a root script may still write it.
    // The gate is latched into the Device on every VCN selector, so a later write is honoured without a reload.
    int32_t vcnVt = 0;
    if (PE_parse_boot_argn("phxvcnvt", &vcnVt, sizeof(vcnVt)) && vcnVt != 0) vcnGate_ = 1;
    int gpuVmOff = 0;
    int bar0 = 0;
    const bool globalOff = PE_parse_boot_argn("-phxoff", &dummy, sizeof(dummy)) ||
                           PE_parse_boot_argn("-phxbringupoff", &dummy, sizeof(dummy));
    const bool vcnOff = PE_parse_boot_argn("-phxvcn_off", &dummy, sizeof(dummy));
    gpuVmOff = PE_parse_boot_argn("-phxvcn_gpuvm_off", &dummy, sizeof(dummy));
    bar0 = PE_parse_boot_argn("-phxvcn_bar0", &dummy, sizeof(dummy));
    vcnAutoArgs_ = {globalOff, globalOff, vcnOff, gpuVmOff != 0, bar0 != 0};
    vcnAutoState_.useBar0 = bar0 != 0;
    vcn_.setGate(vcnGate_ != 0);
    // debug.phx_vcn_gpuvm is DEFAULT 0 in Stage 1/2: the dynamic BO mode (selectors 130/131, F_GPUVM_BO) fails
    // closed with Unsupported until a root writes the sysctl (Stage 3 only, with explicit owner approval).
    vcn_.setGpuVmGate(false);
    // Opt-in idle GFXOFF (Item #67). DEFAULT 0 and the boot arg only seeds the default, exactly like phxvcnvt; a
    // root script may still turn it on at runtime. init() allocates one rank-Client mutex and touches nothing.
    int32_t gfxOff = 0;
    if (PE_parse_boot_argn("phxgfxoff", &gfxOff, sizeof(gfxOff)) && gfxOff != 0) gfxoffGate_ = 1;
    gfxoffHw_.d = this;
    {
        const phx::Status gr = gfxoff_.init(os_, &gfxoffHw_, gfxoffGate_ != 0,
                                            static_cast<uint32_t>(gfxoffMs_));
        if (gr != phx::Status::Ok) {
            // Optional feature: a failed init leaves the controller inert (tick answers NotReady, holds fail
            // closed). It must not fail the service that the live baseline depends on.
            phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: gfxoff init failed (%d); GFXOFF stays inert",
                       static_cast<int>(gr));
        }
    }
    // Fail-closed SDMA6 recovery hook: any SDMA0 stop/resume/recovery fault immediately latches
    // debug.phx_gfxoff=0 and disarms GFXOFF so GC never parks behind a faulted SDMA0 engine.
    phx::ip::sdma6SetFaultHook(
        [](void *ctx, phx::ip::Sdma6Fault fault) {
            PhxBringup *self = static_cast<PhxBringup *>(ctx);
            if (!self) return;
            __atomic_store_n(&self->gfxoffGate_, 0, __ATOMIC_RELEASE);
            (void)self->gfxoff_.faultDisable();
            phx::ip::smu13SetGfxParked(self->gfxoff_.parked());
            if (self->os_) {
                phx_os_log(self->os_, PHX_OS_LOG_ERROR,
                           "v2: sdma6 fault (%u); GFXOFF force-disabled (fail-closed)",
                           static_cast<unsigned>(fault));
            }
        },
        this);
    if (phx_os_timer_periodic(os_, 500, &PhxBringup::watchdogTick, this, &watchdogTimer_) != 0) {
        watchdogTimer_ = nullptr;
    }
    // the live pmTick(): phx_pm_ms = 0 keeps the timer alive at 1 s so a later sysctl write takes effect (the
    // gate below only runs the SMU step while phx_pm_ms > 0), and anything under 50 ms runs at 50.
    int period = ints_[static_cast<uint32_t>(Var::PmMs)];
    if (period <= 0) period = 1000;
    else if (period < 50) period = 50;
    if (phx_os_timer_periodic(os_, static_cast<uint32_t>(period), &PhxBringup::pmTick, this, &pmTimer_) != 0)
        pmTimer_ = nullptr;

    IOLog("PhxBringup: v2 service up (build %u, mmio %llu KiB, bar0 %llu MiB, uma mode %d, debug %d)\n", kKextBuild,
          (unsigned long long)(info.bar5_len >> 10), (unsigned long long)(fbAperLen_ >> 20), uma_.mode(), debug_ ? 1 : 0);
    // SERVICE is the first observable phase of the startup contract; the property exists before the service is
    // registered, so a reader that finds the node always sees at least this bit.
    __atomic_or_fetch(&startupFlags_, kStartupService, __ATOMIC_ACQ_REL);
    publishStartup();
    registerService();
    ip::BootFwView embeddedFw{};
    if (phx_boot_fw_view(&embeddedFw) && embeddedFw.available && !selfStartPolicy_.suppressed()) {
        (void)phx_os_timer_periodic(os_, 100, &PhxBringup::bootFwTick, this, &bootFwTimer_);
    }
    return true;
}

void PhxBringup::teardown() {
    if (bootFwTimer_) {
        phx_os_timer_periodic(os_, 0, nullptr, nullptr, &bootFwTimer_);
    }
    if (watchdogTimer_) {
        phx_os_timer_periodic(os_, 0, nullptr, nullptr, &watchdogTimer_);
        watchdogTimer_ = nullptr;
    }
    if (pmTimer_) {
        phx_os_timer_periodic(os_, 0, nullptr, nullptr, &pmTimer_);
        pmTimer_ = nullptr;
    }
    // The VCN is powered down first, while the SMU/PSP block it depends on is still alive; destroy() fails the
    // remaining contexts and drops the kernel ring.
    vcn_.destroy();
    // With every client gone and the Device torn down, free the shared VCN page table (and any non-quarantined
    // dynamic BO backings) before the os context goes. Quarantined BOs keep their backing until pool teardown.
    vcnHw_.destroyCoherentPt();
    if (vcnHw_.arenaLock_) { phx_os_mutex_free(vcnHw_.arenaLock_); vcnHw_.arenaLock_ = nullptr; }
    if (vcnHw_.gpuVmGateLock_) { phx_os_mutex_free(vcnHw_.gpuVmGateLock_); vcnHw_.gpuVmGateLock_ = nullptr; }
    // GFX must never be left parked behind a torn-down driver: shutdown() sends DisallowGfxOff while the SMU/PSP
    // are still alive, then the controller's lock is released. Runs after the VCN (whose power-down may wake GFX).
    phx::ip::sdma6SetFaultHook(nullptr, nullptr);
    gfxoff_.shutdown();
    ip::smu13SetGfxParked(gfxoff_.parked());
    gfxoff_.destroy();
    ipDev_.hwFiniAll();
    ipDev_.destroy();
    for (uint32_t i = 0; i < phx::vm::kMaxCtx; i++) spaces_[i].releaseChunks();
    // Only reached with every client gone (stop() after clientClose); a backing a holder still references is not
    // freed here -- destroy() drops the records, and the owners' releases already ran.
    surfaces_.destroy();
    share_.destroy();
    s4_.destroy();
    uma_.destroy();
    pmGate_.destroy();
    if (sysBuf_) {
        sysBuf_->release();
        sysBuf_ = nullptr;
    }
    if (doorbellMap_) {
        doorbellMap_->release();
        doorbellMap_ = nullptr;
    }
    if (fbAper_) {
        fbAper_->release();
        fbAper_ = nullptr;
    }
    if (mmio_) {
        mmio_->release();
        mmio_ = nullptr;
    }
    if (stateLock_) { phx_os_mutex_free(stateLock_); stateLock_ = nullptr; }
    if (gpuLock_) { phx_os_mutex_free(gpuLock_); gpuLock_ = nullptr; }
    if (pspLock_) { phx_os_mutex_free(pspLock_); pspLock_ = nullptr; }
    if (telemetryLock_) { phx_os_mutex_free(telemetryLock_); telemetryLock_ = nullptr; }
    if (sysctlLock_) { phx_os_mutex_free(sysctlLock_); sysctlLock_ = nullptr; }
    if (dcnLock_) { phx_os_mutex_free(dcnLock_); dcnLock_ = nullptr; }
    if (os_) {
        phx_os_ctx_destroy(os_);
        os_ = nullptr;
    }
    if (pci_) {
        pci_->release();
        pci_ = nullptr;
    }
}

void PhxBringup::stop(IOService *provider) {
    stopped_ = true;
    teardown();
    PMstop();
    IOService::stop(provider);
}

// ---- power -------------------------------------------------------------------------------------------------------
IOReturn PhxBringup::setPowerState(unsigned long ordinal, IOService *whichDevice) {
    (void)whichDevice;
    // Five distinct outcomes, not one: accept, local drain timeout, resume, and two duplicate notifications.
    // They are classified by a pure function so tests/core drives exactly this branch selection (see
    // core/power_transition.h). Only an ACCEPTED sleep invalidates async versions; a drain timeout must not, and
    // neither path may move the scheduler generation (a sleep is not a soft reset). The wake is failure-aware:
    // the stage becomes Awake only when the sleep quiesced AND this wake restored AND the blocks came back.
    const mm::PowerRequest req = ordinal == 0 ? mm::PowerRequest::WillSleep : mm::PowerRequest::DidWake;
    // Both clock domains at callback entry: continuous advances across sleep (the userspace observer uses the
    // same timebase), absolute does not (so the pair exposes the sleep gap). Order only; no wall clock here.
    const uint64_t tickc = mach_continuous_time();
    const uint64_t ticka = mach_absolute_time();
    bool drained = true;
    if (req == mm::PowerRequest::WillSleep && !sleeping_) {
        drained = pmGate_.suspend_begin(2000ull * 1000000ull);
        // The moment the drain completes, admission is closed to everything, not just gate users: the mapping
        // path and the first-frame ARM check powerAwake(). Publishing here leaves no window in which a client
        // can still see Awake while the blocks and the S4 mirror are being parked.
        if (drained) __atomic_store_n(&powerStage_, static_cast<uint32_t>(mm::PowerStage::Asleep), __ATOMIC_RELEASE);
    }
    const mm::PowerDisposition disposition = mm::classifyPowerRequest(req, sleeping_, drained);
    switch (disposition) {
    case mm::PowerDisposition::AcceptSleep: {
        // Admission is closed and every in-flight API caller has left: the suspend can no longer be run over a
        // live submission. Fail the versions that have not reached the display and KEEP the last Presented frame;
        // then park the blocks and mirror the high-UMA pool. The scheduler generation stays where it is.
        //
        // The sleep is accepted whether or not our own quiesce succeeds: the platform is not asking permission.
        // A failed suspend or save is recorded, not hidden -- it keeps a later wake from claiming Awake.
        uint32_t fenced = 0;
        // Wake GFX before any block is parked or any register is touched. The sysctl gate keeps its value, so the
        // PM tick re-arms GFXOFF after the wake once the device is quiet again (the idle window restarts).
        gfxoff_.shutdown();
        // If the shutdown wake failed GFX may still be parked: keep the SMU suspend path off GC registers too.
        ip::smu13SetGfxParked(gfxoff_.parked());
        // The drain published Asleep above; this is the accepted sleep's device work.
        surfaces_.deviceSlept(&fenced);
        // Fail every live VCN context and power the block down BEFORE the IP DAG's own suspend order runs, so the
        // VCN never tries to use the SMU after the SMU has been parked.
        vcn_.suspendAll();
        sleepOutcome_.suspendOk = ipDev_.suspendAll() == phx::Status::Ok;
        sleepOutcome_.saveOk = s4_.save() == phx::Status::Ok;
        restoreFailedClosed_ = false;
        uma_.setSuspended(true);
        sleeping_ = true;
        const bool quiesced = sleepOutcome_.suspendOk && sleepOutcome_.saveOk;
        setProperty("phx-power", quiesced ? "sleep" : "sleep-degraded");
        setProperty("phx-surf-sleeps", static_cast<unsigned long long>(surfaces_.stats().sleepTransitions), 64);
        setProperty("phx-surf-sleep-failed", static_cast<unsigned long long>(fenced), 32);
        IOLog("PhxBringup: powerStateWillChange to sleep (S4 mirror %d slots, %u version(s) failed, suspend %s, "
              "save %s)\n",
              s4_.heldSlots(), fenced, sleepOutcome_.suspendOk ? "ok" : "FAILED",
              sleepOutcome_.saveOk ? "ok" : "FAILED");
        break;
    }
    case mm::PowerDisposition::DrainTimeout:
        // LOCAL gate decision only. suspend_begin() ran out with a caller still inside, so nothing was suspended
        // or saved and nothing is failed or invalidated. Reopening the gate keeps the device usable and a later
        // sleep retryable. IOPMAckImplied is NOT a veto: the platform may still remove power. If it does, the
        // following DidWake looks exactly like a duplicate here; the fence's own timeout fails the stale records
        // and a re-init is the recovery. Do not read this branch as "the system sleep was cancelled".
        drainTimeouts_++;
        pmGate_.resume_complete();
        setProperty("phx-power", "drain-timeout");
        setProperty("phx-drain-timeouts", static_cast<unsigned long long>(drainTimeouts_), 32);
        IOLog("PhxBringup: local drain timeout: a submission did not drain; gate reopened (OS sleep not vetoed)\n");
        break;
    case mm::PowerDisposition::ResumeDevice: {
        // Always release the hold: restore() drops the copies and clears the pool's suspended flag. It cannot
        // heal a save that already failed closed (a second restore() would find no copies and answer Ok), so that
        // answer is latched and not trusted. The blocks are only resumed after a trusted restore.
        const phx::Status restore = s4_.restore();
        if (restore != phx::Status::Ok) restoreFailedClosed_ = true;
        const bool restoreOk = restore == phx::Status::Ok && !restoreFailedClosed_;
        bool resumeOk = false;
        if (restoreOk && sleepOutcome_.suspendOk && sleepOutcome_.saveOk)
            resumeOk = ipDev_.resumeAll() == phx::Status::Ok;
        const mm::WakeOutcome wake{restoreOk, resumeOk};
        const mm::PowerStage next =
            mm::afterWake(static_cast<mm::PowerStage>(__atomic_load_n(&powerStage_, __ATOMIC_ACQUIRE)),
                          sleepOutcome_, wake);
        if (next == mm::PowerStage::Awake) {
            uma_.setSuspended(false);
            // Clear the fence's asleep admission BEFORE the stage turns Awake and the gate releases a blocked
            // submitter, so the first frame after the wake is armed against an awake device. Presented untouched.
            surfaces_.deviceWoke();
            // Contexts that existed across the sleep stay faulted: their GPU state has to be re-created, and the
            // next VCN_CTX create re-runs the SMU power-up + DPG boot.
            vcn_.resumeAll();
            __atomic_store_n(&powerStage_, static_cast<uint32_t>(mm::PowerStage::Awake), __ATOMIC_RELEASE);
            pmGate_.resume_complete();
            sleeping_ = false;
            setProperty("phx-power", "awake");
            setProperty("phx-surf-wakes", static_cast<unsigned long long>(surfaces_.stats().wakeTransitions), 64);
            IOLog("PhxBringup: powerStateDidChange from sleep\n");
        } else {
            // The GPU or its high-UMA mappings were not proven back. Keep the gate closed and the fence asleep,
            // and keep the last Presented frame: no first frame may be admitted against a half-restored device.
            // sleeping_ stays true, so a later DidWake retries restore/resumeAll; a latched restore failure needs
            // a reload/re-init (see docs), which is the recoverable path.
            resumeFails_++;
            __atomic_store_n(&powerStage_, static_cast<uint32_t>(mm::PowerStage::ResumeFailed), __ATOMIC_RELEASE);
            setProperty("phx-power", "resume-failed");
            setProperty("phx-resume-fails", static_cast<unsigned long long>(resumeFails_), 32);
            IOLog("PhxBringup: wake did not complete (suspend %s, save %s, restore %s, resume %s): device stays "
                  "fenced, retry on the next wake\n",
                  sleepOutcome_.suspendOk ? "ok" : "FAILED", sleepOutcome_.saveOk ? "ok" : "FAILED",
                  restoreOk ? "ok" : "FAILED", resumeOk ? "ok" : "FAILED");
        }
        break;
    }
    case mm::PowerDisposition::DuplicateSleep:
    case mm::PowerDisposition::DuplicateWake:
        // A repeated notification is not a second transition: no second save, no second invalidation, and no
        // restore of something that was never saved.
        break;
    }
    // Record AFTER the branch, so the disposition and the effect come from this same call. This is the delivery
    // evidence: a second DidWake callback increments didwake_duplicate even though phx-surf-wakes stays +1. A
    // ResumeDevice that ended ResumeFailed is a retry, not a transition, so it is counted separately: two DidWakes
    // are then a failed attempt + a retry, not a deduped duplicate.
    const uint32_t stageAfter = __atomic_load_n(&powerStage_, __ATOMIC_ACQUIRE);
    const bool resumeFailed = disposition == mm::PowerDisposition::ResumeDevice &&
                              stageAfter == static_cast<uint32_t>(mm::PowerStage::ResumeFailed);
    powerNotify_.record(req == mm::PowerRequest::WillSleep ? phx::pmnotify::kWillSleep
                                                            : phx::pmnotify::kDidWake,
                        static_cast<uint32_t>(disposition), tickc, ticka, resumeFailed);
    return IOPMAckImplied;
}

// ---- timers ------------------------------------------------------------------------------------------------------
void PhxBringup::watchdogTick(void *arg) {
    PhxBringup *d = static_cast<PhxBringup *>(arg);
    if (!d || d->stopped_ || d->sleeping_) return;
    if (!d->pmGate_.try_enter()) return;   // never blocks: the watchdog must not wait behind a suspend
    d->sched_.tick(phx_os_time_ns(d->os_));
    d->refreshHangTelemetry();   // Item 265: surface the first-fault snapshot / reset / deviceLost promptly
    d->pmGate_.exit();
}

void PhxBringup::pmTick(void *arg) {
    PhxBringup *d = static_cast<PhxBringup *>(arg);
    if (!d || d->stopped_ || d->sleeping_) return;
    if (!d->pmGate_.try_enter()) return;
    d->applyTuningInputs();
    // Opt-in and default-off: validates debug.phx_pm_power_limit_mw and asks the core for it only on a change.
    d->latchPmPowerLimit();
    // Tell the SMU block whether opt-in GFXOFF currently has GFX parked, so its clock-gating step does not touch
    // raw GC registers while the block is powered down. Lock-free and false on the default-off path.
    ip::smu13SetGfxParked(d->gfxoff_.parked());
    // the live pmTick(): phx_pm_ms = 0 is telemetry OFF, not a faster tick
    if (d->ints_[static_cast<uint32_t>(Var::PmMs)] > 0) {
        const bool applyingPolicy = d->smuPmPolicy_.begin(ip::smu13State().state == 1);
        const uint32_t errorsBefore = ip::smu13State().errors;
        const phx::Status tick = ip::smu13Tick();
        if (applyingPolicy)
            d->smuPmPolicy_.complete(tick == phx::Status::Ok && ip::smu13State().errors == errorsBefore);
    }
    d->refreshSysctls();
    d->surfaceTick();
    d->gfxoffTick();   // default off: returns before it takes any lock or reads the clock
    d->pmGate_.exit();
}

// The idle evaluation for opt-in GFXOFF. Default off: enabled() is a lock-free atomic read, so with
// debug.phx_gfxoff = 0 this returns before it reads the clock or the scheduler. When on, GFXOFF is offered to the
// controller only if BOTH queues are adopted and every published sequence has retired; VCN activity (powerRef)
// and a just-seen soft reset restart the idle window instead. A hold (submission, reset, debug MMIO) wins over
// this tick because the controller refuses to arm while its refcount is non-zero.
void PhxBringup::gfxoffTick() {
    if (!gfxoff_.enabled() || !os_) return;
    const uint32_t resets = static_cast<uint32_t>(__atomic_load_n(&sched_.softResets, __ATOMIC_ACQUIRE));
    const bool resetting = resets != gfxoffSeenResets_;
    gfxoffSeenResets_ = resets;
    const bool both = phx::sched::isReady(sched_.q[0]) && phx::sched::isReady(sched_.q[1]);
    // retired() is the monotonic "everything up to here finished" watermark: at the newest published sequence both
    // rings are drained. A queue adopted empty (gSeq 0) is idle by definition.
    const bool idle = both && sched_.retired() >= __atomic_load_n(&sched_.gSeq, __ATOMIC_ACQUIRE);
    (void)gfxoff_.tick(phx_os_time_ns(os_), idle, vcn_.powerRef() > 0, resetting);
}

// The GFXOFF device view. smu() runs under the Gfxoff lock (rank Client) and takes the SMU leaf alone, exactly as
// the debug selector does; PMFW answers 0x01 on success. ready() is the fail-closed readiness gate: power awake,
// both queues adopted, the SMU's own table/mailbox view at state 1, and the SMU/GFX/MES blocks Ready.
bool PhxBringup::GfxoffHw::smu(uint32_t msg, uint32_t arg) {
    if (!d || !d->os_ || !d->ipDev_.smuLock) return false;
    uint32_t resp = 0, after = 0;
    phx_os_mutex_lock(d->ipDev_.smuLock);
    const IOReturn r = d->smuMessage(msg, arg, &resp, &after);
    phx_os_mutex_unlock(d->ipDev_.smuLock);
    return r == kIOReturnSuccess && resp == phx::ip::kGfxoffSmuResultOk;
}

bool PhxBringup::GfxoffHw::ready() {
    if (!d || !d->os_ || !d->powerAwake()) return false;
    if (!phx::sched::isReady(d->sched_.q[0]) || !phx::sched::isReady(d->sched_.q[1])) return false;
    if (phx::ip::smu13State().state != 1) return false;
    const phx::ip::Block *smu = d->ipDev_.find(phx::ip::IdSmu);
    const phx::ip::Block *gfx = d->ipDev_.find(phx::ip::IdGfx);
    const phx::ip::Block *mes = d->ipDev_.find(phx::ip::IdMes);
    return smu && gfx && mes && smu->state == phx::ip::State::Ready && gfx->state == phx::ip::State::Ready &&
           mes->state == phx::ip::State::Ready;
}

PhxBringup::GfxoffGuard::GfxoffGuard(PhxBringup *owner) : o(owner) {
    if (!o) { ok = false; return; }
    const phx::ip::Gfxoff::Hold h = o->gfxoff_.disallow();
    taken = h != phx::ip::Gfxoff::Hold::NotNeeded;   // Failed still took the hold: it must be released
    ok = h != phx::ip::Gfxoff::Hold::Failed;         // fail closed: the caller must not touch GC registers
}

PhxBringup::GfxoffGuard::~GfxoffGuard() {
    if (taken && o) o->gfxoff_.allow();
}

// The async version fence's device-level transitions. A scheduler GENERATION change (a GPU soft reset) revokes
// every shared cookie in one step; the fence itself detects the same change and fails everything short of the last
// Presented frame, so a consumer keeps a valid picture across the reset. An accepted system sleep is NOT a
// generation change: setPowerState calls SurfaceReady::deviceSlept() explicitly, which fails the same records
// without touching the scheduler generation or the cookie epoch (see the comment in start()).
void PhxBringup::surfaceTick() {
    if (!os_) return;
    const uint32_t gen = __atomic_load_n(&sched_.generation, __ATOMIC_ACQUIRE);
    if (gen != shareGen_) {
        shareGen_ = gen;
        share_.invalidate(share_.epoch() + 1);
    }
    surfaces_.advance(phx_os_time_ns(os_));
}

// surfaceMark() (the selector-22 mark consuming the newest Ready version) was removed on purpose: an id-only
// mark cannot name a version, so it may not advance the async fence. Selector 22 keeps its original behaviour
// (forward the accelerator's mark and report its status); the version-specific COMPOSITE op of selector 23 is
// the only Ready->Composited transition, and Presented comes only from the display path's latch confirmation.

int PhxBringup::smuBridge(void *ctx, uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after) {
    PhxBringup *d = static_cast<PhxBringup *>(ctx);
    return d && d->smuMessage(msg, arg, resp, after) == kIOReturnSuccess ? 0 : 1;
}

// ---- register access ---------------------------------------------------------------------------------------------
void PhxBringup::readFbLayout() {
    const uint32_t base = phx_os_mmio_read(os_, PHX_MMMC_VM_FB_LOCATION_BASE) & 0x00FFFFFFu;
    const uint32_t top = phx_os_mmio_read(os_, PHX_MMMC_VM_FB_LOCATION_TOP) & 0x00FFFFFFu;
    fbMcBase_ = static_cast<uint64_t>(base) << 24;
    fbSize_ = top >= base ? (static_cast<uint64_t>(top - base) + 1) << 24 : 0;
    fbPhys_ = static_cast<uint64_t>(phx_os_mmio_read(os_, PHX_MMMC_VM_FB_OFFSET)) << 24;
    setProperty("phx-fb-mc-base", static_cast<unsigned long long>(fbMcBase_), 64);
    setProperty("phx-fb-size", static_cast<unsigned long long>(fbSize_), 64);
    setProperty("phx-fb-phys", static_cast<unsigned long long>(fbPhys_), 64);
    static const char kModel780[] = "AMD Radeon 780M";
    static const char kModel760[] = "AMD Radeon 760M";
    static const char kModel740[] = "AMD Radeon 740M";
    const char *model = kModel780;
    unsigned modelSize = sizeof(kModel780);
    if (topology_) {
        if (topology_->cu_active_number <= 4) { model = kModel740; modelSize = sizeof(kModel740); }
        else if (topology_->cu_active_number <= 8) { model = kModel760; modelSize = sizeof(kModel760); }
    }
    if (OSData *m = OSData::withBytes(model, modelSize)) {
        pci_->setProperty("model", m);
        m->release();
    }
    if (fbSize_) pci_->setProperty("VRAM,totalMB", static_cast<unsigned long long>(fbSize_ >> 20), 32);
}

void PhxBringup::hdpFlush() { phx_os_cache_maint(os_, PHX_OS_CACHE_WC_DRAIN, nullptr, 0); }

IOReturn PhxBringup::readRegs(uint32_t first, uint32_t count, uint32_t *out) {
    if (!os_) return kIOReturnNotReady;
    if ((static_cast<uint64_t>(first) + count) * 4 > mmio_->getLength()) return kIOReturnBadArgument;
    for (uint32_t i = 0; i < count; i++) out[i] = phx_os_mmio_read(os_, first + i);
    return kIOReturnSuccess;
}

IOReturn PhxBringup::writeReg(uint32_t reg, uint32_t value, uint32_t *readback) {
    if (!os_) return kIOReturnNotReady;
    if ((static_cast<uint64_t>(reg) + 1) * 4 > mmio_->getLength()) return kIOReturnBadArgument;
    phx_os_mmio_write(os_, reg, value);
    __asm__ __volatile__("mfence" ::: "memory");
    if (readback) *readback = phx_os_mmio_read(os_, reg);
    return kIOReturnSuccess;
}

IOReturn PhxBringup::vramRead(uint32_t byteOff, uint32_t count, uint32_t *out) {
    if (!fbAper_) return kIOReturnNotReady;
    if ((byteOff & 3) || static_cast<uint64_t>(byteOff) + static_cast<uint64_t>(count) * 4 > fbAperLen_)
        return kIOReturnBadArgument;
    volatile uint32_t *v = reinterpret_cast<volatile uint32_t *>(aperture_.fb + byteOff);
    for (uint32_t i = 0; i < count; i++) out[i] = v[i];
    return kIOReturnSuccess;
}

IOReturn PhxBringup::vramWrite(uint32_t byteOff, uint32_t value) {
    if (!fbAper_) return kIOReturnNotReady;
    if ((byteOff & 3) || static_cast<uint64_t>(byteOff) + 4 > fbAperLen_) return kIOReturnBadArgument;
    *reinterpret_cast<volatile uint32_t *>(aperture_.fb + byteOff) = value;
    __asm__ __volatile__("sfence" ::: "memory");
    return kIOReturnSuccess;
}

IOReturn PhxBringup::doorbellWrite(uint64_t byteOff, uint64_t value) {
    if (!doorbellMap_) return kIOReturnNotReady;
    if ((byteOff & 7) || byteOff + 8 > doorbellMap_->getLength()) return kIOReturnBadArgument;
    *reinterpret_cast<volatile uint64_t *>(aperture_.doorbell + byteOff) = value;
    return kIOReturnSuccess;
}

IOReturn PhxBringup::sysMem(uint64_t op, uint64_t a, uint64_t b, uint64_t *out0, uint64_t *out1) {
    *out0 = *out1 = 0;
    if (op == 1) {
        if (sysBuf_) { sysBuf_->release(); sysBuf_ = nullptr; }
        if (a == 0 || a > (64ull << 20)) return kIOReturnBadArgument;
        sysBuf_ = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, a, 0x00007FFFFFFFF000ull);
        if (!sysBuf_) return kIOReturnNoMemory;
        bzero(sysBuf_->getBytesNoCopy(), a);
        *out0 = sysBuf_->getPhysicalAddress();
        *out1 = sysBuf_->getLength();
        return kIOReturnSuccess;
    }
    if (!sysBuf_) return kIOReturnNotReady;
    if (op == 4) { sysBuf_->release(); sysBuf_ = nullptr; return kIOReturnSuccess; }
    if ((a & 3) || a + 4 > sysBuf_->getLength()) return kIOReturnBadArgument;
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(sysBuf_->getBytesNoCopy()) + a);
    if (op == 2) {
        __asm__ __volatile__("clflush (%0)\n\tmfence" ::"r"(p) : "memory");
        *out1 = *p;
        *out0 = sysBuf_->getPhysicalAddress();
        return kIOReturnSuccess;
    }
    if (op == 3) {
        *p = static_cast<uint32_t>(b);
        __asm__ __volatile__("clflush (%0)\n\tmfence" ::"r"(p) : "memory");
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

// ---- PSP mailbox (debug selectors 101, 103..107) ---------------------------------------------------------------
bool PhxBringup::pspWaitTos(uint32_t timeoutMs) const {
    for (uint32_t i = 0; i < timeoutMs * 10; i++) {
        if ((phx_os_mmio_read(os_, PHX_PSP_C2PMSG_64) & PHX_MBOX_TOS_MASK) == PHX_MBOX_TOS_READY) return true;
        phx_os_delay_us(os_, 100);
    }
    return false;
}

void PhxBringup::clearRingState() {
    ringMc_ = ringOff_ = cmdOff_ = cmdMc_ = fenceOff_ = fenceMc_ = 0;
    fenceCounter_ = 0;
    tmrOff_ = tmrMc_ = tmrSize_ = 0;
    fwBufOff_ = fwBufMc_ = fwBufSize_ = 0;
    tmrSetUp_ = false;
}

IOReturn PhxBringup::pspRing(uint32_t op, uint64_t carveOffset, uint64_t out[4]) {
    if (!os_ || !fbAper_ || !fbMcBase_) return kIOReturnNotReady;
    IOReturn r = kIOReturnSuccess;
    phx_os_mutex_lock(pspLock_);
    if (op == 1) {
        if (ringMc_) {
            r = kIOReturnExclusiveAccess;
        } else if ((carveOffset & 0xFFF) || carveOffset + PHX_PSP_FENCE_REL + 0x1000 > PHX_VRAM_TMR_OFF ||
                   PHX_VRAM_FWBUF_OFF + PHX_VRAM_FWBUF_SIZE > fbAperLen_) {
            r = kIOReturnBadArgument;
        } else {
            volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(aperture_.fb + carveOffset);
            uint32_t nonzero = 0;
            for (uint32_t i = 0; i < PHX_PSP_RING_BUF_SIZE / 4; i++) nonzero |= ring[i];
            out[2] = nonzero == 0;
            for (uint32_t i = 0; i < PHX_PSP_RING_BUF_SIZE / 4; i++) ring[i] = 0;
            if (!pspWaitTos(2000)) {
                r = kIOReturnNotReady;
            } else {
                ringMc_ = fbMcBase_ + carveOffset;
                phx_os_mmio_write(os_, PHX_PSP_C2PMSG_69, static_cast<uint32_t>(ringMc_));
                phx_os_mmio_write(os_, PHX_PSP_C2PMSG_70, static_cast<uint32_t>(ringMc_ >> 32));
                phx_os_mmio_write(os_, PHX_PSP_C2PMSG_71, PHX_PSP_RING_SIZE);
                phx_os_mmio_write(os_, PHX_PSP_C2PMSG_64, PHX_PSP_RING_TYPE_KM << 16);
                phx_os_sleep_us(os_, 20 * 1000);
                if (!pspWaitTos(2000)) {
                    r = kIOReturnTimeout;
                    ringMc_ = 0;
                } else {
                    ringOff_ = carveOffset;
                    cmdOff_ = carveOffset + PHX_PSP_CMD_REL;
                    fenceOff_ = carveOffset + PHX_PSP_FENCE_REL;
                    cmdMc_ = fbMcBase_ + cmdOff_;
                    fenceMc_ = fbMcBase_ + fenceOff_;
                    fenceCounter_ = 0;
                    tmrOff_ = PHX_VRAM_TMR_OFF;
                    tmrMc_ = fbMcBase_ + tmrOff_;
                    tmrSize_ = 0;
                    tmrSetUp_ = false;
                    fwBufOff_ = PHX_VRAM_FWBUF_OFF;
                    fwBufMc_ = fbMcBase_ + fwBufOff_;
                    fwBufSize_ = PHX_VRAM_FWBUF_SIZE;
                    volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(aperture_.fb + cmdOff_);
                    volatile uint32_t *fen = reinterpret_cast<volatile uint32_t *>(aperture_.fb + fenceOff_);
                    for (uint32_t i = 0; i < 0x1000 / 4; i++) { cmd[i] = 0; fen[i] = 0; }
                    phx_os_mmio_write(os_, PHX_PSP_C2PMSG_67, 0);
                }
            }
        }
    } else if (op == 2) {
        phx_os_mmio_write(os_, PHX_PSP_C2PMSG_64, PHX_GFX_CTRL_CMD_ID_DESTROY_RINGS);
        phx_os_sleep_us(os_, 20 * 1000);
        if (!pspWaitTos(2000)) r = kIOReturnTimeout;
        clearRingState();
    } else if (op != 3) {
        r = kIOReturnBadArgument;
    }
    out[0] = phx_os_mmio_read(os_, PHX_PSP_C2PMSG_64);
    out[1] = ringMc_;
    out[3] = phx_os_mmio_read(os_, PHX_PSP_C2PMSG_67);
    phx_os_mutex_unlock(pspLock_);
    return r;
}

IOReturn PhxBringup::pspRunCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]) {
    volatile uint8_t *base = aperture_.fb;
    volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(base + cmdOff_);
    volatile uint32_t *fen = reinterpret_cast<volatile uint32_t *>(base + fenceOff_);
    for (uint32_t i = 0; i < PHX_PSP_CMD_BUF_SIZE / 4; i++) cmd[i] = 0;
    cmd[PHX_PSP_CMD_HDR_CMD_ID_OFFSET / 4] = cmdId;
    for (uint32_t i = 0; i < nWords && i < 14; i++) cmd[PHX_PSP_GFX_CMD_UNION_OFFSET / 4 + i] = unionWords[i];
    const uint32_t fence = ++fenceCounter_;
    fen[0] = 0;

    uint32_t wptr = phx_os_mmio_read(os_, PHX_PSP_C2PMSG_67);
    const uint32_t ringSizeDw = PHX_PSP_RING_SIZE / 4, frameSizeDw = PHX_PSP_GFX_FRAME_SIZE / 4;
    const uint32_t slot = (wptr % ringSizeDw == 0) ? 0 : wptr / frameSizeDw;
    if (slot >= PHX_PSP_RING_SIZE / PHX_PSP_GFX_FRAME_SIZE) return kIOReturnInternalError;
    PhxGfxRbFrame frame;
    bzero(&frame, sizeof(frame));
    frame.cmd_buf_addr_lo = static_cast<uint32_t>(cmdMc_);
    frame.cmd_buf_addr_hi = static_cast<uint32_t>(cmdMc_ >> 32);
    frame.fence_addr_lo = static_cast<uint32_t>(fenceMc_);
    frame.fence_addr_hi = static_cast<uint32_t>(fenceMc_ >> 32);
    frame.fence_value = fence;
    volatile uint32_t *slotp = reinterpret_cast<volatile uint32_t *>(base + ringOff_ +
                                                                     static_cast<uint64_t>(slot) * PHX_PSP_GFX_FRAME_SIZE);
    // PhxGfxRbFrame is a packed object with uint8_t members: reading it through `const uint32_t *` is the same
    // strict-aliasing hazard the SMU transfer() had. Go through bytes + memcpy, one dword at a time.
    const uint8_t *src = reinterpret_cast<const uint8_t *>(&frame);
    for (uint32_t i = 0; i < PHX_PSP_GFX_FRAME_SIZE / 4; i++) {
        uint32_t w;
        memcpy(&w, src + i * 4, 4);
        slotp[i] = w;
    }

    __asm__ __volatile__("sfence" ::: "memory");
    hdpFlush();
    wptr = (wptr + frameSizeDw) % ringSizeDw;
    phx_os_mmio_write(os_, PHX_PSP_C2PMSG_67, wptr);

    uint32_t observed = 0, us = 0;
    const uint32_t budgetUs = 5000000;
    while (us < budgetUs) {
        observed = fen[0];
        if (observed == fence) break;
        phx_os_sleep_us(os_, 1000);
        us += 1000;
    }
    out[0] = (observed == fence) ? cmd[PHX_PSP_GFX_RESP_OFFSET / 4] : 0xFFFFFFFFu;
    out[1] = us;
    out[2] = cmd[(PHX_PSP_GFX_RESP_OFFSET + 8) / 4];
    out[3] = cmd[(PHX_PSP_GFX_RESP_OFFSET + 12) / 4];
    return kIOReturnSuccess;
}

IOReturn PhxBringup::pspSubmit(uint32_t cmdId, uint64_t out[4]) {
    if (!os_ || !fbAper_) return kIOReturnNotReady;
    if (cmdId != PHX_PSP_GFX_CMD_FB_FW_RESERV_ADDR && cmdId != PHX_PSP_GFX_CMD_FB_FW_RESERV_EXT_ADDR)
        return kIOReturnNotPermitted;
    phx_os_mutex_lock(pspLock_);
    const IOReturn r = ringMc_ ? pspRunCmd(cmdId, nullptr, 0, out) : kIOReturnNotReady;
    phx_os_mutex_unlock(pspLock_);
    return r;
}

IOReturn PhxBringup::fwStage(uint32_t dstOffset, const void *bytes, uint32_t len) {
    if (!fbAper_ || !fwBufSize_) return kIOReturnNotReady;
    if ((dstOffset & 3) || static_cast<uint64_t>(dstOffset) + len > fwBufSize_) return kIOReturnBadArgument;
    phx_os_mutex_lock(pspLock_);
    volatile uint8_t *dst = aperture_.fb + fwBufOff_ + dstOffset;
    const uint8_t *s = static_cast<const uint8_t *>(bytes);
    uint32_t i = 0;
    for (; i + 4 <= len; i += 4) {
        uint32_t v;
        memcpy(&v, s + i, 4);
        *reinterpret_cast<volatile uint32_t *>(dst + i) = v;
    }
    if (i < len) {
        uint32_t v = 0;
        memcpy(&v, s + i, len - i);
        *reinterpret_cast<volatile uint32_t *>(dst + i) = v;
    }
    __asm__ __volatile__("sfence" ::: "memory");
    phx_os_mutex_unlock(pspLock_);
    return kIOReturnSuccess;
}

IOReturn PhxBringup::loadIpFw(uint32_t fwType, uint32_t fwBufOffset, uint32_t size, uint64_t out[4]) {
    if (!os_ || !fbAper_) return kIOReturnNotReady;
    if ((fwBufOffset & 3) || size == 0 || static_cast<uint64_t>(fwBufOffset) + size > fwBufSize_)
        return kIOReturnBadArgument;
    phx_os_mutex_lock(pspLock_);
    IOReturn r;
    if (!ringMc_) {
        r = kIOReturnNotReady;
    } else {
        const uint64_t mc = fwBufMc_ + fwBufOffset;
        uint32_t u[4] = {static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), size, fwType};
        r = pspRunCmd(PHX_PSP_GFX_CMD_LOAD_IP_FW, u, 4, out);
    }
    phx_os_mutex_unlock(pspLock_);
    // D2: one latch, both entry points. A successful LOAD_IP_FW for GFX_FW_TYPE_VCN (13) — the debug selector 105
    // path and the root-only selector 125 path both land here — is what lets an unprivileged VCN_CTX create run.
    // The DPG SRAM load (type 49) is not this: it boots the VCPU, it is not the firmware image.
    if (r == kIOReturnSuccess && fwType == phx_vcn40::kPspFwTypeVcn && out[0] == 0) {
        const uint64_t mc = (out[3] << 32) | out[2];
        if (mc) vcn_.noteFirmwareLoaded(mc, size);
    }
    return r;
}

IOReturn PhxBringup::pspCtl(uint32_t op, uint32_t arg, uint64_t out[4]) {
    if (!os_ || !fbAper_) return kIOReturnNotReady;
    phx_os_mutex_lock(pspLock_);
    IOReturn r;
    if (!ringMc_) {
        r = kIOReturnNotReady;
    } else if (op == 1) {
        uint32_t size = arg ? arg : 0x400000u;
        if (size > PHX_VRAM_TMR_CAP) size = PHX_VRAM_TMR_CAP;
        tmrSize_ = size;
        const uint64_t tmrPa = fbPhys_ + tmrOff_;
        uint32_t u[6] = {static_cast<uint32_t>(tmrMc_), static_cast<uint32_t>(tmrMc_ >> 32), size, 0x2u,
                         static_cast<uint32_t>(tmrPa), static_cast<uint32_t>(tmrPa >> 32)};
        r = pspRunCmd(PHX_PSP_GFX_CMD_SETUP_TMR, u, 6, out);
        if (r == kIOReturnSuccess) tmrSetUp_ = true;
    } else if (op == 2) {
        r = pspRunCmd(PHX_PSP_GFX_CMD_AUTOLOAD_RLC, nullptr, 0, out);
    } else {
        r = kIOReturnBadArgument;
    }
    phx_os_mutex_unlock(pspLock_);
    return r;
}

IOReturn PhxBringup::pspRaw(uint32_t cmdId, const uint32_t words[6], uint64_t out[4]) {
    if (!os_ || !fbAper_) return kIOReturnNotReady;
    phx_os_mutex_lock(pspLock_);
    const IOReturn r = ringMc_ ? pspRunCmd(cmdId, words, 6, out) : kIOReturnNotReady;
    phx_os_mutex_unlock(pspLock_);
    return r;
}

// ---- SMU mailbox (no lock here: the Device's smuLock or the debug selector holds it) -----------------------------
uint32_t PhxBringup::smuPoll() const {
    for (uint32_t i = 0; i < 200000; i++) {
        const uint32_t r = phx_os_mmio_read(os_, PHX_SMU_RESP_REG);
        if (r) return r;
        phx_os_delay_us(os_, 10);
    }
    return 0;
}

IOReturn PhxBringup::smuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *argAfter) {
    if (!os_) return kIOReturnNotReady;
    if (smuUsed_ && smuPoll() == 0) return kIOReturnBusy;
    smuUsed_ = true;
    phx_os_mmio_write(os_, PHX_SMU_RESP_REG, 0);
    phx_os_mmio_write(os_, PHX_SMU_ARG_REG, arg);
    phx_os_mmio_write(os_, PHX_SMU_MSG_REG, msg);
    const uint32_t r = smuPoll();
    *resp = r;
    *argAfter = phx_os_mmio_read(os_, PHX_SMU_ARG_REG);
    return r ? kIOReturnSuccess : kIOReturnTimeout;
}

// ---- the GPU services core asks for ------------------------------------------------------------------------------
bool PhxBringup::gpuReady() const {
    return sched::isReady(sched_.q[0]) || sched::isReady(sched_.q[1]);
}
uint64_t PhxBringup::gpuRetired() const { return sched_.retired(); }
void PhxBringup::vmidNoteSeq(uint32_t ctx, uint64_t seq) {
    if (ctx == 0 || ctx > phx::vm::kMaxCtx) return;
    // The Space's busy/hw are written under gpuLock (mapSys/mapUma/vmidFree); lender_.noteSeq walks the hw[]
    // table those writers also move. Read and update them together under the same lock the walk uses.
    phx_os_mutex_lock(gpuLock_);
    if (spaces_[ctx - 1].busy && spaces_[ctx - 1].hw) lender_.noteSeq(spaces_[ctx - 1].hw, seq);
    phx_os_mutex_unlock(gpuLock_);
}

uint32_t PhxBringup::spaceTablesUsed(uint32_t ctxHandle) {
    phx::vm::Space *s = space(ctxHandle);
    // `used` is written by walk() under gpuLock with an atomic store; usedTables() is the acquire load a lock-free
    // reader uses (RC4), so no lock is needed here.
    return s ? s->usedTables() : 0;
}
phx::vm::Space *PhxBringup::space(uint32_t ctxHandle) {
    return (ctxHandle && ctxHandle <= phx::vm::kMaxCtx) ? &spaces_[ctxHandle - 1] : nullptr;
}

uint32_t PhxBringup::vmidAlloc() {
    if (!gpuReady()) return 0;
    uint32_t pick = 0;
    phx_os_mutex_lock(stateLock_);
    for (uint32_t i = 0; i < phx::vm::kMaxCtx; i++) {
        if (!ctxInUse_[i]) { ctxInUse_[i] = true; pick = i + 1; break; }
    }
    phx_os_mutex_unlock(stateLock_);
    if (!pick) return 0;
    phx::vm::Space &s = spaces_[pick - 1];
    if (s.acquire(os_, 0) != phx::Status::Ok) {
        phx_os_mutex_lock(stateLock_);
        ctxInUse_[pick - 1] = false;
        phx_os_mutex_unlock(stateLock_);
        return 0;
    }
    return pick;
}

void PhxBringup::vmidFree(uint32_t ctxHandle, uint64_t lastSeq) {
    if (ctxHandle == 0 || ctxHandle > phx::vm::kMaxCtx) return;
    for (uint32_t i = 0; i < 2000 && gpuRetired() < lastSeq; i++) phx_os_sleep_us(os_, 1000);
    {
        // The TLB flush below writes GC registers: wake GFX for it. Scoped so the guard is gone before the
        // unranked state lock (a rank-Client lock may not be held across it).
        GfxoffGuard gfx(this);
        phx_os_mutex_lock(gpuLock_);
        // RC2: the hardware VMID must be invalidated BEFORE its tables are cleared (release() drops c.hw, so it is
        // captured first). The live vmidFree's vmFlushTlb(c.hw) is the same order.
        const uint32_t hw = spaces_[ctxHandle - 1].hw;
        lender_.release(ctxHandle);
        if (hw) (void)phx::vm::tlbFlush(os_, hw);
        spaces_[ctxHandle - 1].resetTables();
        phx_os_mutex_unlock(gpuLock_);
    }
    phx_os_mutex_lock(stateLock_);
    ctxInUse_[ctxHandle - 1] = false;
    phx_os_mutex_unlock(stateLock_);
}

phx::Status PhxBringup::spacePrepare(uint32_t ctxHandle, uint64_t va, uint64_t bytes) {
    phx::vm::Space *s = space(ctxHandle);
    if (!s || !s->busy) return phx::Status::NoResources;
    // RC4: walk() advances `used` under gpuLock_, so the reservation computation must not read it lock-free.
    // Snapshot it under gpuLock_, then reserve from the snapshot: prepareRange's allocation stays outside every
    // mutex (phx_os_mem_alloc may sleep), and a concurrent walk can only make the reservation conservative --
    // if it uses more tables than the snapshot covered, that walk answers NoResources, never corruption.
    phx_os_mutex_lock(gpuLock_);
    const uint32_t usedNow = s->usedTables();
    phx_os_mutex_unlock(gpuLock_);
    return s->prepareRange(va & phx::vm::kVaMask, bytes, usedNow);
}

bool PhxBringup::mapSharedRange(uint32_t ctx, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size,
                                bool writable) {
    phx::vm::Space *s = space(ctx);
    if (!s || !s->busy || !mem) return false;
    phx_os_mutex_lock(gpuLock_);
    // The grant, not the caller's flags, decides the PTE: read-only importers get no write bit at all, and a
    // shared plane is never executable. Same lock scope and TLB flush as mapSys.
    const phx::Status r = s->mapPages(va, mem, off, size,
                                      writable ? phx::vm::kSharedWrite : phx::vm::kSharedRead);
    if (s->hw) (void)phx::vm::tlbFlush(os_, s->hw);
    phx_os_mutex_unlock(gpuLock_);
    return r == phx::Status::Ok;
}

bool PhxBringup::mapSys(uint32_t ctx, uint64_t va, phx_os_mem *mem, uint64_t off, uint64_t size) {
    phx::vm::Space *s = space(ctx);
    if (!s || !s->busy || !mem) return false;
    phx_os_mutex_lock(gpuLock_);
    const phx::Status r = s->mapPages(va, mem, off, size, phx::vm::kSysPage);
    // RC2: a bound context's translations are stale the moment a PTE changes; flush unconditionally (also on the
    // rollback path of a failed map). The live vmMap does exactly this under the same lock.
    if (s->hw) (void)phx::vm::tlbFlush(os_, s->hw);
    phx_os_mutex_unlock(gpuLock_);
    return r == phx::Status::Ok;
}

struct V2UmaEnc { phx::mm::UmaPool *pool; uint64_t ownerId; uint32_t slot; uint64_t serial; bool exec; };
static uint64_t v2UmaEncodePage(void *ctx, uint64_t off) {
    V2UmaEnc *e = static_cast<V2UmaEnc *>(ctx);
    uint64_t pte = 0;
    return e->pool->encodePagePte(e->ownerId, e->slot, e->serial, off, e->exec, &pte) ? pte : 0;
}

bool PhxBringup::mapUma(uint32_t ctx, uint64_t va, uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t off,
                        uint64_t size, bool executable) {
    phx::vm::Space *s = space(ctx);
    if (!s || !s->busy) return false;
    V2UmaEnc e{&uma_, ownerId, slot, serial, executable};
    phx_os_mutex_lock(gpuLock_);
    const phx::Status r = s->mapEncoded(va, off, size, &v2UmaEncodePage, &e);
    if (s->hw) (void)phx::vm::tlbFlush(os_, s->hw);   // RC2, as mapSys
    phx_os_mutex_unlock(gpuLock_);
    return r == phx::Status::Ok;
}

bool PhxBringup::unmapRange(uint32_t ctx, uint64_t va, uint64_t size) {
    phx::vm::Space *s = space(ctx);
    if (!s || !s->busy) return false;
    phx_os_mutex_lock(gpuLock_);
    const phx::Status r = s->unmap(va, size);
    if (s->hw) (void)phx::vm::tlbFlush(os_, s->hw);   // RC2, as mapSys
    phx_os_mutex_unlock(gpuLock_);
    return r == phx::Status::Ok;
}

void PhxBringup::revokeWindow(uint64_t physLo, uint64_t physHi) {
    // A revoked window rewrites live page tables and flushes the TLB (GC registers): wake GFX for the duration.
    GfxoffGuard gfx(this);
    phx_os_mutex_lock(gpuLock_);
    for (uint32_t i = 0; i < phx::vm::kMaxCtx; i++) {
        if (!spaces_[i].busy) continue;
        if (spaces_[i].revokePhys(physLo, physHi) && spaces_[i].hw) phx::vm::tlbFlush(os_, spaces_[i].hw);
    }
    phx_os_mutex_unlock(gpuLock_);
}

// ---- adopt / claim -----------------------------------------------------------------------------------------------
bool PhxBringup::lazyBringup() {
    uint32_t s = bringupState_;
    if (s == 2) return true;
    if (s == 3) return true;   // an earlier attempt finished: adoption never depends on optional IP status
    if (OSCompareAndSwap(0, 1, &bringupState_)) {
        // The first userspace ask is the point at which the GPU is to be driven: only now does the IP DAG run its
        // hw_init. A failure here is REPORTED, never fatal: psp13 records the TOS flag without refusing, vcn4
        // stays power-gated, and smu13Tick() retries setup() on later PM ticks. adoptQueue must always proceed
        // (live 4A5DC6E3 behaviour): refusing it would brick mesboot and WindowServer/Metal.
        const phx::Status r = ipDev_.hwInitAll();
        if (r != phx::Status::Ok)
            phx_os_log(os_, PHX_OS_LOG_ERROR,
                       "v2: optional IP blocks not ready (%d); adoption continues, smu13 retries on the PM tick",
                       static_cast<int>(r));
        __atomic_store_n(&bringupState_, 2u, __ATOMIC_RELEASE);
    }
    while (__atomic_load_n(&bringupState_, __ATOMIC_ACQUIRE) == 1) phx_os_delay_us(os_, 100);
    return true;
}

IOReturn PhxBringup::adoptQueue(const uint64_t in[6]) {
    // Re-adoption is the first thing a waking client does. It must not run against an asleep or half-resumed
    // device: the caller retries and the next DidWake either completes or leaves the device fenced.
    if (!powerAwake()) return kIOReturnNotReady;
    if (!fbAper_ || !doorbellMap_ || !os_) return kIOReturnNotReady;
    // Adoption runs hwInitAll and programs a ring: GFX must be proven powered first. EBUSY (never a retry loop) if
    // the wake failed; with the gate off this is a no-op that takes no lock. Scoped so the guard (rank Client) is
    // released before publishStartup takes the unranked state lock.
    const uint32_t qi = static_cast<uint32_t>(in[5] & 1);
    phx::Status r = phx::Status::NotReady;
    {
        GfxoffGuard gfx(this);
        if (!gfx.ok) return kIOReturnBusy;
        if (!lazyBringup()) return kIOReturnNotReady;
        r = sched_.adopt(qi, in[0], in[1], in[2], in[3], in[4], in[5] & ~1ull);
    }
    if (r == phx::Status::Busy) {
        // Adoption is once per boot per queue: a retry that names a different geometry must never reinitialize a
        // queue the GPU may already be driving (Scheduler::adopt keeps the first geometry and refuses this one).
        IOLog("PhxBringup: v2 %s queue already adopted with a different geometry; refused\n", qi ? "gfx" : "compute");
        return statusToIor(r);
    }
    if (r != phx::Status::Ok) return statusToIor(r);
    phx_os_iokit_set_ring(os_, reinterpret_cast<volatile uint32_t *>(aperture_.fb + in[0]));
    __atomic_or_fetch(&startupFlags_, qi ? kStartupGfxQueue : kStartupComputeQueue, __ATOMIC_ACQ_REL);
    publishStartup();
    IOLog("PhxBringup: v2 %s queue ready ring=+0x%llx (%llu dw) wptr=%llu doorbell=+0x%llx\n", qi ? "gfx" : "compute",
          static_cast<unsigned long long>(in[0]), static_cast<unsigned long long>(in[1]),
          static_cast<unsigned long long>(in[4]), static_cast<unsigned long long>(in[3]));
    return kIOReturnSuccess;
}

IOReturn PhxBringup::claimAccel() {
    if (!pci_ || !gpuReady()) return kIOReturnNotReady;
    if (__atomic_load_n(&bootState_, __ATOMIC_ACQUIRE) == 2u && __atomic_load_n(&claimed_, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
    // Once per boot: a retried claim (the startup tool after a partial run, a second script) is a no-op that
    // reports success, so a stale retry can neither re-run matching over a live accelerator nor flip the flag.
    if (!OSCompareAndSwap(0, 1, &claimed_)) return kIOReturnSuccess;
    pci_->setProperty("nmxgpu-claimed", kOSBooleanTrue);
    // registerService() is void in this SDK: whether matching actually ran is observed by the startup tool through
    // the NMXAccel service and the kStartupClaimed bit, with a bounded deadline. A failed verification closes the
    // boot rather than silently retrying the claim.
    pci_->registerService();
    __atomic_or_fetch(&startupFlags_, kStartupClaimed, __ATOMIC_ACQ_REL);
    publishStartup();
    IOLog("PhxBringup: GPU claimed for PhxAccel, matching re-run\n");
    return kIOReturnSuccess;
}

void PhxBringup::noteWaitTimeout(uint64_t seq, int32_t pid) { sched_.noteWaitTimeout(seq, pid); }

// ---- selector 128: the in-kernel one-shot boot bring-up (Item #77, B-35 / KI-05) ------------------------------------
//
// The hardware sequence lives in core/ip/mes11_bootstrap.cpp (pure, unit-tested under ASan+UBSan). This section owns
// only what core cannot: the BAR apertures behind the BootIo seam, the adopt-into-Scheduler step and the startup
// bits. It is the in-kernel replacement for tools/phxctl/mesboot + full.sh, which could only run through the
// root-only DEBUG selectors and therefore kept phxdebug=1 in boot-args for the life of every boot.
//
// No caller-supplied address, offset, opcode or payload reaches the hardware: `flags` is a bounded word (0 or the
// audited SDMA opt-in), and the layout comes from the live framebuffer registers, checked by
// MesBootstrap::geometryValid before the first write.

uint32_t PhxBringup::BootHw::rd(uint32_t reg) { return d && d->os_ ? phx_os_mmio_read(d->os_, reg) : 0; }
void PhxBringup::BootHw::wr(uint32_t reg, uint32_t value) {
    if (d && d->os_) phx_os_mmio_write(d->os_, reg, value);
}

uint32_t PhxBringup::BootHw::vramRd(uint64_t byteOff) {
    if (!d || !d->aperture_.fb || (byteOff & 3) || byteOff + 4 > d->aperture_.fbBytes) return 0xFFFFFFFFu;
    return *reinterpret_cast<volatile uint32_t *>(d->aperture_.fb + byteOff);
}

void PhxBringup::BootHw::vramWr(uint64_t byteOff, uint32_t value) {
    if (!d || !d->aperture_.fb || (byteOff & 3) || byteOff + 4 > d->aperture_.fbBytes) return;
    *reinterpret_cast<volatile uint32_t *>(d->aperture_.fb + byteOff) = value;
    __asm__ __volatile__("sfence" ::: "memory");
}

void PhxBringup::BootHw::doorbell(uint64_t byteOff, uint64_t value) {
    if (!d || !d->aperture_.doorbell || (byteOff & 7) || byteOff + 8 > d->aperture_.doorbellBytes) return;
    *reinterpret_cast<volatile uint64_t *>(d->aperture_.doorbell + byteOff) = value;
}

void PhxBringup::BootHw::delayUs(uint32_t us) { if (d && d->os_) phx_os_delay_us(d->os_, us); }
void PhxBringup::BootHw::sleepUs(uint32_t us) { if (d && d->os_) phx_os_sleep_us(d->os_, us); }

// ---- selector 129: bounded in-kernel PSP firmware staging (Item #77 Stage 2) ---------------------------------------
//
// The state machine and the 17-entry table live in core/ip/fw_stage_bootstrap.cpp. This adapter owns only the
// BAR0 writes and the PSP/SMU mailbox primitives. TOC and TMR are sent with the geometry-derived addresses the
// core validated (the bringup5.sh raw 0x20 and raw 0x5 words), never through pspCtl's legacy TMR offset. Every
// mailbox primitive takes its own lock; the 2 s settle in finalize() runs in FwStageHw::delayMs with no lock or
// GFXOFF hold held. fwStageBusy_ serializes mutating selector calls.

static phx::Status fwIorStatus(IOReturn r) {
    if (r == kIOReturnSuccess) return phx::Status::Ok;
    if (r == kIOReturnTimeout) return phx::Status::Timeout;
    if (r == kIOReturnBadArgument) return phx::Status::BadArgument;
    if (r == kIOReturnNotReady) return phx::Status::NotReady;
    if (r == kIOReturnUnsupported) return phx::Status::Unsupported;
    return phx::Status::Faulted;
}

static phx::Status fwPspResp(IOReturn r, uint64_t out0) {
    if (r != kIOReturnSuccess) return fwIorStatus(r);
    if (out0 == 0) return phx::Status::Ok;
    return out0 == 0xFFFFFFFFu ? phx::Status::Timeout : phx::Status::Faulted;
}

phx::Status PhxBringup::FwStageHw::writeFwBuf(uint32_t offset, const void *data, uint32_t len) {
    if (!d || !d->os_ || !d->aperture_.fb || !d->fbAper_ || !d->pspLock_) return phx::Status::NotReady;
    if (!data || len == 0 || len > phx::ip::kFwChunkMax) return phx::Status::BadArgument;
    const uint64_t end = static_cast<uint64_t>(offset) + len;
    if (end > phx::ip::kFwBufSize || phx::ip::kFwBufOffset + end > d->fbAperLen_)
        return phx::Status::BadArgument;
    phx_os_mutex_lock(d->pspLock_);
    const uint8_t *src = static_cast<const uint8_t *>(data);
    volatile uint8_t *dst = d->aperture_.fb + phx::ip::kFwBufOffset + offset;
    uint32_t i = 0;
    while (i < len && ((offset + i) & 3u) != 0u) { dst[i] = src[i]; i++; }
    for (; i + 4u <= len; i += 4u) {
        uint32_t v;
        memcpy(&v, src + i, 4);
        *reinterpret_cast<volatile uint32_t *>(d->aperture_.fb + phx::ip::kFwBufOffset + offset + i) = v;
    }
    for (; i < len; i++) dst[i] = src[i];
    __asm__ __volatile__("sfence" ::: "memory");
    phx_os_mutex_unlock(d->pspLock_);
    return phx::Status::Ok;
}

phx::Status PhxBringup::FwStageHw::pspDestroy() {
    uint64_t out[4] = {0, 0, 0, 0};
    return fwIorStatus(d->pspRing(2u, 0, out));
}

phx::Status PhxBringup::FwStageHw::pspCreate(uint32_t ringSize) {
    if (ringSize != phx::ip::kFwRingSize) return phx::Status::BadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    return fwIorStatus(d->pspRing(1u, ringSize, out));
}

phx::Status PhxBringup::FwStageHw::pspLoadToc(uint64_t tocMc, uint32_t size) {
    if (!d || tocMc != d->fbMcBase_ + phx::ip::kFwTocOffset || size != phx::ip::kFwTocBytes)
        return phx::Status::BadArgument;
    const uint32_t w[6] = {static_cast<uint32_t>(tocMc), static_cast<uint32_t>(tocMc >> 32), size, 0u, 0u, 0u};
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = d->pspRaw(0x20u, w, out);
    return fwPspResp(r, out[0]);
}

phx::Status PhxBringup::FwStageHw::pspSetupTmr(uint64_t tmrMc, uint32_t size, uint64_t tmrPa) {
    if (!d || tmrMc != d->fbMcBase_ + phx::ip::kFwTmrOffset || tmrPa != d->fbPhys_ + phx::ip::kFwTmrOffset ||
        size != static_cast<uint32_t>(phx::ip::kFwTmrBytes))
        return phx::Status::BadArgument;
    const uint32_t w[6] = {static_cast<uint32_t>(tmrMc), static_cast<uint32_t>(tmrMc >> 32), size, 0x2u,
                           static_cast<uint32_t>(tmrPa), static_cast<uint32_t>(tmrPa >> 32)};
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = d->pspRaw(0x5u, w, out);
    return fwPspResp(r, out[0]);
}

phx::Status PhxBringup::FwStageHw::pspLoadIpFw(uint32_t fwType, uint64_t mcAddr, uint32_t size) {
    if (!d || !d->os_ || !d->fbAper_) return phx::Status::NotReady;
    const uint64_t fwBase = d->fbMcBase_ + phx::ip::kFwBufOffset;
    if (mcAddr < fwBase || size == 0) return phx::Status::BadArgument;
    const uint64_t off = mcAddr - fwBase;
    if (off > phx::ip::kFwBufSize || size > phx::ip::kFwBufSize - off) return phx::Status::BadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = d->loadIpFw(fwType, static_cast<uint32_t>(off), size, out);
    return fwPspResp(r, out[0]);
}

phx::Status PhxBringup::FwStageHw::pspAutoloadRlc() {
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = d->pspCtl(2u, 0u, out);
    return fwPspResp(r, out[0]);
}

phx::Status PhxBringup::FwStageHw::smuSend(uint32_t msg, uint32_t param) {
    if (!d || !d->os_ || !d->ipDev_.smuLock) return phx::Status::NotReady;
    GfxoffGuard hold(d);
    if (!hold.ok) return phx::Status::Busy;
    uint32_t resp = 0, after = 0;
    phx_os_mutex_lock(d->ipDev_.smuLock);
    const IOReturn r = d->smuMessage(msg, param, &resp, &after);
    phx_os_mutex_unlock(d->ipDev_.smuLock);
    if (r != kIOReturnSuccess) return fwIorStatus(r);
    return resp == 1u ? phx::Status::Ok : phx::Status::Faulted;   // phxctl requires response 1 for all three
}

void PhxBringup::FwStageHw::delayMs(uint32_t ms) {
    if (!d || !d->os_) return;
    const uint32_t us = ms > 4294967u ? 4294967295u : ms * 1000u;
    phx_os_sleep_us(d->os_, us);
}

IOReturn PhxBringup::bootFwStage(uint32_t op, uint32_t arg0, uint32_t arg1, const void *bytes, uint32_t len,
                                 uint64_t out[8]) {
    for (uint32_t i = 0; i < 8; i++) out[i] = 0;
    if (!os_ || !fbAper_ || !pspLock_) return kIOReturnNotReady;
    if (__atomic_load_n(&bootFwInProgress_, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&bootFwStageActive_, __ATOMIC_ACQUIRE)) return kIOReturnBusy;
    if (__atomic_load_n(&bootState_, __ATOMIC_ACQUIRE) == 2u) return kIOReturnSuccess;
    if (!__atomic_load_n(&fwStageInit_, __ATOMIC_ACQUIRE)) {
        phx_os_mutex_lock(pspLock_);
        if (!__atomic_load_n(&fwStageInit_, __ATOMIC_ACQUIRE)) {
            fwStageHw_.d = this;
            phx::ip::FwStageGeometry live{};
            live.mcBase = fbMcBase_;
            live.fbPhys = fbPhys_;
            live.fbBytes = fbSize_;
            live.apertureBytes = fbAperLen_;
            (void)fwStage_.init(&fwStageHw_, live);
            __atomic_store_n(&fwStageInit_, 1u, __ATOMIC_RELEASE);
        }
        phx_os_mutex_unlock(pspLock_);
    }
    auto fill = [&]() {
        out[0] = static_cast<uint64_t>(fwStage_.phase());
        out[1] = fwStage_.loadedMask();
        out[2] = fwStage_.geometryValid() ? 1u : 0u;
        out[3] = fwStage_.lastStep();
        out[4] = static_cast<uint64_t>(fwStage_.lastError());
        out[5] = fwStage_.tocStaged();
        out[6] = fwStage_.loadedEntries();
        out[7] = 0;
    };
    if (op == PHXN_FWSTAGE_OP_STATUS) {
        fill();
        return kIOReturnSuccess;
    }
    if (!fwStage_.geometryValid()) {
        fill();
        return kIOReturnUnsupported;
    }
    const uint32_t bootState = __atomic_load_n(&bootState_, __ATOMIC_ACQUIRE);
    if (bootState == 2u) { fill(); return kIOReturnSuccess; }
    if (bootState == 1u) { fill(); return kIOReturnBusy; }
    if (bootState == 3u) { fill(); return kIOReturnExclusiveAccess; }
    if (!OSCompareAndSwap(0u, 1u, &fwStageBusy_)) {
        fill();
        return kIOReturnBusy;
    }
    phx::Status s = phx::Status::BadArgument;
    if (op == PHXN_FWSTAGE_OP_STAGE_CHUNK) s = fwStage_.stageChunk(arg0, arg1, bytes, len);
    else if (op == PHXN_FWSTAGE_OP_PRELUDE) s = fwStage_.prelude();
    else if (op == PHXN_FWSTAGE_OP_LOAD_ENTRY) s = fwStage_.loadEntry(arg0);
    else if (op == PHXN_FWSTAGE_OP_FINALIZE) s = fwStage_.finalize();
    __atomic_store_n(&fwStageBusy_, 0u, __ATOMIC_RELEASE);
    fill();
    if (s == phx::Status::Ok) return kIOReturnSuccess;
    if (s == phx::Status::Busy) return kIOReturnExclusiveAccess;   // latched or duplicate LOAD_ENTRY
    return statusToIor(s);
}

void PhxBringup::bootFwTick(void *arg) {
    PhxBringup *self = static_cast<PhxBringup *>(arg);
    if (self) self->bootFwTick();
}

bool PhxBringup::stageEmbeddedBootFw() {
    ip::BootFwView view{};
    if (!phx_boot_fw_view(&view) || !view.available || !os_ || !fbAper_ || !pspLock_) return false;
    if (!__atomic_load_n(&fwStageInit_, __ATOMIC_ACQUIRE)) {
        phx_os_mutex_lock(pspLock_);
        if (!__atomic_load_n(&fwStageInit_, __ATOMIC_ACQUIRE)) {
            fwStageHw_.d = this;
            phx::ip::FwStageGeometry live{};
            live.mcBase = fbMcBase_; live.fbPhys = fbPhys_; live.fbBytes = fbSize_; live.apertureBytes = fbAperLen_;
            (void)fwStage_.init(&fwStageHw_, live);
            __atomic_store_n(&fwStageInit_, 1u, __ATOMIC_RELEASE);
        }
        phx_os_mutex_unlock(pspLock_);
    }
    __atomic_store_n(&bootFwStageActive_, 1u, __ATOMIC_RELEASE);
    if (!OSCompareAndSwap(0u, 1u, &fwStageBusy_)) {
        __atomic_store_n(&bootFwStageActive_, 0u, __ATOMIC_RELEASE);
        return false;
    }
    struct StageContext { PhxBringup *self; bool ok; } context{this, true};
    auto stage = [](void *opaque, uint32_t slot, const uint8_t *data, uint32_t size) -> bool {
        StageContext *ctx = static_cast<StageContext *>(opaque);
        for (uint32_t offset = 0; offset < size;) {
            const uint32_t chunk = size - offset > phx::ip::kFwChunkMax ? phx::ip::kFwChunkMax : size - offset;
            const phx::Status result = ctx->self->fwStage_.stageChunk(slot, offset, data + offset, chunk);
            if (result != phx::Status::Ok) return false;
            offset += chunk;
        }
        if (slot == phx::ip::kFwTocSlot) return ctx->self->fwStage_.prelude() == phx::Status::Ok;
        const uint32_t index = slot - 1u;
        return ctx->self->fwStage_.loadEntry(index) == phx::Status::Ok;
    };
    size_t peak = 0;
    phx::ip::BootFwResult result = phx::ip::phx_boot_fw_unpack(view, stage, &context, &peak);
    if (result == phx::ip::BootFwResult::Ok) result = fwStage_.finalize() == phx::Status::Ok
        ? phx::ip::BootFwResult::Ok : phx::ip::BootFwResult::Stage;
    __atomic_store_n(&bootFwStageActive_, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fwStageBusy_, 0u, __ATOMIC_RELEASE);
    return result == phx::ip::BootFwResult::Ok;
}

void PhxBringup::bootFwTick() {
    if (stopped_ || sleeping_ || __atomic_load_n(&bootFwAttempted_, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&bootState_, __ATOMIC_ACQUIRE) == 2u) {
        if (OSCompareAndSwap(0u, 1u, &bootFwAttempted_)) setProperty("phx-boot-fw-status", "already-booted");
        return;
    }
    ip::BootFwView view{}; (void)ip::phx_boot_fw_view(&view);
    phx::boot::SelfStartInputs inputs{};
    inputs.embeddedBootFwAvailable = view.available; inputs.barsMapped = mmio_ && fbAper_ && doorbellMap_;
    inputs.geometryValid = fbSize_ != 0 && fbMcBase_ != 0 && fbAperLen_ != 0; inputs.powerAwake = powerAwake();
    inputs.firmwareReady = true;
    if (!selfStartPolicy_.autonomousEnabled(inputs, __atomic_load_n(&bootState_, __ATOMIC_ACQUIRE),
                                            __atomic_load_n(&bootFwFailed_, __ATOMIC_ACQUIRE) != 0)) return;
    if (!OSCompareAndSwap(0u, 1u, &bootFwAttempted_)) return;
    __atomic_store_n(&bootFwInProgress_, 1u, __ATOMIC_RELEASE);
    const bool staged = stageEmbeddedBootFw();
    if (!staged) {
        __atomic_store_n(&bootFwFailed_, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&bootFwInProgress_, 0u, __ATOMIC_RELEASE);
        setProperty("phx-boot-fw-status", "stage-failed");
        return;
    }
    uint64_t out[8]{};
    const IOReturn boot = bootBringup(PHXN_BOOT_OP_BOOTSTRAP, PHXN_BOOT_F_UNHALT_SDMA, out, true);
    if (boot != kIOReturnSuccess || __atomic_load_n(&bootState_, __ATOMIC_ACQUIRE) != 2u) {
        __atomic_store_n(&bootFwFailed_, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&bootFwInProgress_, 0u, __ATOMIC_RELEASE);
        setProperty("phx-boot-fw-status", "boot-failed");
        return;
    }
    const IOReturn claim = claimAccel();
    if (claim != kIOReturnSuccess) {
        __atomic_store_n(&bootFwFailed_, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&bootFwInProgress_, 0u, __ATOMIC_RELEASE);
        setProperty("phx-boot-fw-status", "claim-failed");
        return;
    }
    __atomic_store_n(&bootFwInProgress_, 0u, __ATOMIC_RELEASE);
    setProperty("phx-boot-fw-status", "claimed");
}

IOReturn PhxBringup::bootBringup(uint32_t op, uint32_t flags, uint64_t out[8], bool fromAutonomous) {
    for (uint32_t i = 0; i < 8; i++) out[i] = 0;
    if (!os_ || !fbAper_ || !doorbellMap_) return kIOReturnNotReady;
    if (op == PHXN_BOOT_OP_BOOTSTRAP && !fromAutonomous &&
        __atomic_load_n(&bootFwInProgress_, __ATOMIC_ACQUIRE))
        return kIOReturnBusy;
    if (!bootHwBound_) { bootHw_.d = this; bootHwBound_ = true; }

    phx::ip::BootGeometry live{};
    live.mcBase = fbMcBase_;
    live.fbPhys = fbPhys_;
    live.fbBytes = fbSize_;
    live.apertureBytes = fbAperLen_;
    const phx::ip::BootGeometry geom = phx::ip::MesBootstrap::derive(live);
    const bool geomOk = phx::ip::MesBootstrap::geometryValid(geom);

    // The status words shared by op 1's reply and op 3.
    auto fill = [&](void) {
        out[0] = __atomic_load_n(&bootState_, __ATOMIC_ACQUIRE);
        out[1] = static_cast<uint64_t>(mesBoot_.phase());
        out[2] = mesBoot_.writes();
        out[3] = mesBoot_.vramWrites();
        out[4] = mesBoot_.doorbells();
        out[5] = __atomic_load_n(&startupFlags_, __ATOMIC_ACQUIRE);
        out[6] = mesBoot_.mesFence();
        out[7] = geomOk ? 1u : 0u;
    };

    if (op == PHXN_BOOT_OP_LAYOUT) {
        out[0] = geom.mcBase; out[1] = geom.fbPhys; out[2] = geom.fbBytes; out[3] = geom.apertureBytes;
        out[4] = geom.tablePhysical; out[5] = geom.defaultPhysical; out[6] = geom.tmrPhysical;
        out[7] = geomOk ? 1u : 0u;
        return geomOk ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    if (op == PHXN_BOOT_OP_STATUS) { fill(); return kIOReturnSuccess; }
    if (op == PHXN_BOOT_OP_CLAIM) {
        if (__atomic_load_n(&bootState_, __ATOMIC_ACQUIRE) == 2u && __atomic_load_n(&claimed_, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
        return claimAccel();
    }
    if (op != PHXN_BOOT_OP_BOOTSTRAP) return kIOReturnBadArgument;
    const uint32_t completedState = __atomic_load_n(&bootState_, __ATOMIC_ACQUIRE);
    if (completedState == 2u) { fill(); return kIOReturnSuccess; }
    if (completedState == 1u) { fill(); return kIOReturnBusy; }
    if (completedState == 3u) { fill(); return kIOReturnExclusiveAccess; }

    // A geometry that is not the proven layout is refused BEFORE the run is counted: nothing was written and a
    // corrected boot can still try once.
    if (!geomOk) return kIOReturnUnsupported;
    if (flags & ~static_cast<uint32_t>(PHXN_BOOT_F_KNOWN)) return kIOReturnBadArgument;
    if (!powerAwake()) return kIOReturnNotReady;
    // One-shot, and the latch is taken here rather than in core so two clients cannot race into the sequence.
    if (!OSCompareAndSwap(0, 1, &bootState_)) {
        return __atomic_load_n(&bootState_, __ATOMIC_ACQUIRE) == 1 ? kIOReturnBusy : kIOReturnExclusiveAccess;
    }
    publishBootState();

    IOReturn result = kIOReturnSuccess;
    bool adopted[2] = {false, false};
    {
        GfxoffGuard gfx(this);
        if (!gfx.ok) {
            result = kIOReturnBusy;
        } else {
            // The IP DAG first (PSP TOS, SMU): the live first adoptQueue ran hwInitAll before mesboot touched a
            // ring, and the MES needs the PSP's bring-up to have run.
            lazyBringup();
            const phx::Status i = mesBoot_.init(&bootHw_, geom);
            const phx::Status b = (i == phx::Status::Ok) ? mesBoot_.bootstrap(flags, true) : i;
            if (b != phx::Status::Ok) {
                result = statusToIor(b);
            } else {
                if ((flags & PHXN_BOOT_F_UNHALT_SDMA) != 0 && mesBoot_.sdmaVerified()) {
                    // Wave 3 in-kernel boot unhalted SDMA0 and verified readback; publish status immediately.
                    gfxoffSdmaSys_ = 1;
                }
                const phx::ip::BootQueue qc = mesBoot_.computeQueue();
                const phx::ip::BootQueue qg = mesBoot_.gfxQueue();
                const phx::Status r0 = sched_.adopt(0, qc.ringOff, qc.ringDw, qc.wbOff, qc.dbByte, qc.wptr,
                                                   qc.fenceOff);
                const phx::Status r1 = sched_.adopt(1, qg.ringOff, qg.ringDw, qg.wbOff, qg.dbByte, qg.wptr,
                                                   qg.fenceOff);
                adopted[0] = r0 == phx::Status::Ok;
                adopted[1] = r1 == phx::Status::Ok;
                if (r0 != phx::Status::Ok) result = statusToIor(r0);
                else if (r1 != phx::Status::Ok) result = statusToIor(r1);
            }
        }
    }
    // The startup bits and the publish happen outside the GFXOFF hold, exactly like adoptQueue's own path.
    if (adopted[0]) {
        phx_os_iokit_set_ring(os_, reinterpret_cast<volatile uint32_t *>(aperture_.fb + mesBoot_.computeQueue().ringOff));
        __atomic_or_fetch(&startupFlags_, kStartupComputeQueue, __ATOMIC_ACQ_REL);
    }
    if (adopted[1]) {
        phx_os_iokit_set_ring(os_, reinterpret_cast<volatile uint32_t *>(aperture_.fb + mesBoot_.gfxQueue().ringOff));
        __atomic_or_fetch(&startupFlags_, kStartupGfxQueue, __ATOMIC_ACQ_REL);
    }
    if (adopted[0] || adopted[1]) publishStartup();
    publishGfxoffProps();

    selfStartPolicy_.recordExternalComplete(result == kIOReturnSuccess);
    __atomic_store_n(&bootState_, result == kIOReturnSuccess ? 2u : 3u, __ATOMIC_RELEASE);
    int rescueArg = 0;
    const bool rescueZcOff = PE_parse_boot_argn("-phxzc_off", &rescueArg, sizeof(rescueArg));
    if (result == kIOReturnSuccess && !rescueZcOff && selfStartPolicy_.surfaceShareMayEnable(
            __atomic_load_n(&surfShareManualOff_, __ATOMIC_ACQUIRE) != 0u)) {
        __atomic_store_n(&surfShareGate_, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&surfShareWasEnabled_, 1u, __ATOMIC_RELEASE);
    }
    if (result == kIOReturnSuccess && PHX_VCN_FW_EMBEDDED) {
        const phx::vcn::BootAction action =
            phx::vcn::PhxVcnAutoBootPolicy{}.begin(true, vcnAutoArgs_, &vcnAutoState_);
        if (action == phx::vcn::BootAction::Stage) {
            (void)vcnAutoBringup();
        } else {
            phx_os_log(os_, PHX_OS_LOG_INFO, "v2: VCN autonomous stage skipped by policy (action=%u)",
                       static_cast<unsigned>(action));
        }
    }
    publishBootState();
    if (result == kIOReturnSuccess) {
        IOLog("PhxBringup: v2 boot bring-up complete: %u reg writes, %u VRAM writes, %u doorbells, MES fence %u\n",
              mesBoot_.writes(), mesBoot_.vramWrites(), mesBoot_.doorbells(), mesBoot_.mesFence());
    } else {
        IOLog("PhxBringup: v2 boot bring-up failed at phase %u (0x%x); latched, no second attempt this boot\n",
              static_cast<unsigned>(mesBoot_.phase()), static_cast<unsigned>(result));
    }
    fill();
    return result;
}

void PhxBringup::publishBootState() {
    if (!stateLock_) return;
    phx_os_mutex_lock(stateLock_);
    setProperty("phx-boot-state", static_cast<unsigned long long>(__atomic_load_n(&bootState_, __ATOMIC_ACQUIRE)), 32);
    phx_os_mutex_unlock(stateLock_);
    publishZcBridgeProps();
}

void PhxBringup::publishZcBridgeProps() {
    if (__atomic_load_n(&surfShareWasEnabled_, __ATOMIC_ACQUIRE) != 0u &&
        __atomic_load_n(&surfShareGate_, __ATOMIC_ACQUIRE) == 0)
        __atomic_store_n(&surfShareManualOff_, 1u, __ATOMIC_RELEASE);
    const uint32_t resets = static_cast<uint32_t>(__atomic_load_n(&sched_.softResets, __ATOMIC_ACQUIRE));
    const phx::ip::Sdma6Stats sdmaStats = phx::ip::sdma6Stats();
    __atomic_store_n(&sdmaFaults_, sdmaStats.faults, __ATOMIC_RELEASE);
    const uint32_t boot = __atomic_load_n(&bootState_, __ATOMIC_ACQUIRE);
    const bool ready = boot == 2u && __atomic_load_n(&surfShareGate_, __ATOMIC_ACQUIRE) != 0;
    const uint32_t surf = ready ? 1u : 0u;
    const uint32_t sdma = __atomic_load_n(&sdmaFaults_, __ATOMIC_ACQUIRE);
    if (surf != zcSurfShareProp_) { setProperty("phx-surfshare-ready", static_cast<unsigned long long>(surf), 32); zcSurfShareProp_ = surf; }
    if (resets != zcRingFaultProp_) { setProperty("phx-ring-faults", static_cast<unsigned long long>(resets), 32); zcRingFaultProp_ = resets; }
    if (sdma != zcSdmaFaultProp_) { setProperty("phx-sdma-faults", static_cast<unsigned long long>(sdma), 32); zcSdmaFaultProp_ = sdma; }
}


bool PhxBringup::faultSnapshot(phx::sched::Fault *out) { return sched_.faultSnapshot(out); }

void PhxBringup::schedKillWaves(uint32_t vmid, bool all) {
    // Recovery path: immediately force GFXOFF fail-closed (gate 0) and wake GFX so a faulted/hung
    // GPU can never re-enter GFXOFF during or after wave-kill recovery. Proceed even if the wake
    // failed: the kill is the watchdog's stage 1/2 and the next stage (soft reset) is escalation.
    __atomic_store_n(&gfxoffGate_, 0, __ATOMIC_RELEASE);
    (void)gfxoff_.faultDisable();
    ip::smu13SetGfxParked(gfxoff_.parked());
    phx::ip::Block *b = ipDev_.find(phx::ip::IdGfx);
    if (b && b->ctx) ip::gfxKillWavesLocked(b->ctx, vmid, all);
}
phx::Status PhxBringup::schedSoftReset(phx::sched::ResetPlan *plan) {
    // Last-resort reset: force GFXOFF fail-closed (gate 0) and wake GFX first, then run the IP reset even if
    // DisallowGfxOff did not answer, because nothing else can free a wedged ring.
    __atomic_store_n(&gfxoffGate_, 0, __ATOMIC_RELEASE);
    (void)gfxoff_.faultDisable();
    ip::smu13SetGfxParked(gfxoff_.parked());
    // Item 265: the IP walk now runs the real GFX11 recovery (MES legacy-queue reset / GRBM CP+GFX soft reset,
    // GCVM fault clear, TLB flush, clear-state preamble) and returns its Status. The scheduler's liveness probe
    // then PROVES the restarted ring; a non-Ok status latches deviceLost there instead of looping.
    const phx::Status r = ipDev_.softReset();
    ip::Gfx11ResetOutcome o{};
    const bool have = ip::gfx11LastReset(&o);
    if (have) {
        __atomic_store_n(&softResetMesOkSys_, static_cast<int32_t>(o.mesResetOk), __ATOMIC_RELAXED);
        __atomic_store_n(&softResetGrbmUsedSys_, static_cast<int32_t>(o.grbmResetUsed), __ATOMIC_RELAXED);
        __atomic_store_n(&softResetTlbFailSys_, static_cast<int32_t>(o.tlbFailures), __ATOMIC_RELAXED);
    }
    // A gfx-ring prefix the hardware reset wrote (the clear-state preamble) is kept by the scheduler, which
    // continues the restarted ring at the outcome's write pointer.
    if (r == phx::Status::Ok && have && o.gfxPreambleDwords > 0 && plan) {
        plan->q[1].keepPrefixDw = o.gfxPreambleDwords;
        plan->q[1].wptr = o.gfxWptrAfter;
    }
    refreshHangTelemetry();
    if (r == phx::Status::Ok) phx::atomic_fetch_add_i32(&softResets_, 1);
    return r;
}

// ---- the IP DAG's block state ------------------------------------------------------------------------------------
phx::Status PhxBringup::bindBlocks(phx::ip::Device *dev, void *ctx) {
    PhxBringup *d = static_cast<PhxBringup *>(ctx);
    // The block list lives in core (bind780m): the shell supplies its context, the leaf lock the Device allocated,
    // the BAR0 aperture and the PM knobs, and core binds EVERY block the table registers. A shell-local copy of
    // this list is how SDMA was missed and start() died before publishing the service.
    phx::ip::BindParams p{};
    p.os = d->os_;
    p.rlcLock = dev->rlcLock;
    p.aperture = &d->aperture_;
    p.mcBase = d->fbMcBase_;
    p.pm.mode = d->ints_[static_cast<uint32_t>(Var::PmMode)];
    p.pm.gfxMax = d->ints_[static_cast<uint32_t>(Var::PmGfxMax)];
    p.pm.up = d->ints_[static_cast<uint32_t>(Var::PmUp)];
    p.pm.target = d->ints_[static_cast<uint32_t>(Var::PmTarget)];
    p.pm.stepDown = d->ints_[static_cast<uint32_t>(Var::PmStepDown)];
    p.pm.cg = d->ints_[static_cast<uint32_t>(Var::PmCg)];
    p.pm.periodMs = 0;   // one timer: the shell's, behind the counted gate
    const int tickMs = d->ints_[static_cast<uint32_t>(Var::PmMs)];
    p.pm.tickMs = tickMs > 50 ? tickMs : 50;   // the period the shell's PM timer runs at
    p.pm.pciDeviceId = d->pci_->configRead16(2);   // the live pmSetup's SMU 13.0.4 device gate
    // Item 265: the GFX11 recovery sequence's hardware seam is the same BootIo the in-kernel bring-up uses
    // (MMIO + BAR0 VRAM + BAR2 doorbell); bind it before bind780m installs the gfx11 block so a stage-3 reset
    // can program the MES scheduler ring, GRBM_SOFT_RESET and the clear-state preamble.
    if (d->bootHw_.d == nullptr) { d->bootHw_.d = d; d->bootHwBound_ = true; }
    p.bootIo = &d->bootHw_;
    return phx::ip::bind780m(dev, p);
}

void PhxBringup::applyTuningInputs() {
    sched_.hangMs = ints_[static_cast<uint32_t>(Var::HangMs)];
    sched_.tsEnable = ints_[static_cast<uint32_t>(Var::GpuTs)];
    budget_.setCapMb(ints_[static_cast<uint32_t>(Var::MemCapMb)]);
    uma_.setMode(ints_[static_cast<uint32_t>(Var::UmaVram)]);
    ip::PmConfig &pm = ip::smu13Config();
    const phx::pm::PolicySnapshot policy = smuPmPolicy_.snapshot();
    if (policy.enabled && !policy.applied) {
        pm.mode = policy.config.mode;
        pm.cg = policy.config.cg;
        pm.gfxMin = policy.config.gfxMin;
    }
    pm.mode = ints_[static_cast<uint32_t>(Var::PmMode)];
    pm.gfxMax = ints_[static_cast<uint32_t>(Var::PmGfxMax)];
    // The opt-in floor lives outside the pinned table (see registerPmGfxMinSysctl). Negative is "unset"; the
    // range clamp in phxpm::clampRange then keeps it inside the PMFW's own DPM range and at or below SoftMax.
    const int32_t gfxMin = __atomic_load_n(&pmGfxMin_, __ATOMIC_RELAXED);
    pm.gfxMin = gfxMin > 0 ? gfxMin : 0;
    pm.up = ints_[static_cast<uint32_t>(Var::PmUp)];
    pm.target = ints_[static_cast<uint32_t>(Var::PmTarget)];
    pm.stepDown = ints_[static_cast<uint32_t>(Var::PmStepDown)];
    pm.cg = ints_[static_cast<uint32_t>(Var::PmCg)];
    pm.periodMs = 0;
    const int tickMs = ints_[static_cast<uint32_t>(Var::PmMs)];
    pm.tickMs = tickMs > 50 ? tickMs : 50;   // mode 1's re-assert cadence follows the shell's timer
    // The GFXOFF gate and idle window are re-latched every tick, so a runtime sysctl write takes effect without a
    // reload. With the gate at 0 setEnabled is the no-op fast path (the controller does nothing at all).
    const int32_t offMs = __atomic_load_n(&gfxoffMs_, __ATOMIC_RELAXED);
    gfxoff_.setIdleMs(offMs > 0 ? static_cast<uint32_t>(offMs) : 0u);
    const int32_t unhaltReq = __atomic_load_n(&gfxoffSdmaUnhalt_, __ATOMIC_RELAXED);
    if (unhaltReq == 0) {
        gfxoffSdmaUnhaltDone_ = false;
    } else if (!gfxoffSdmaUnhaltDone_) {
        // Opt-in runtime SDMA0 unhalt (Wave 3 no-phxdebug path): runs once per 0->1 edge when ready,
        // readback-verified and fail-closed. Resetting debug.phx_gfxoff_sdma_unhalt=0 re-arms a retry.
        const phx::Status ur = gfxoff_.unhaltSdma();
        if (ur == phx::Status::Ok) {
            gfxoffSdmaUnhaltDone_ = true;
            phx_os_log(os_, PHX_OS_LOG_INFO, "v2: opt-in SDMA0 unhalt verified (ready for GFXOFF)");
        } else if (ur == phx::Status::Faulted) {
            // Readback failed and controller re-halted SDMA0: latch done so we do not hammer MMIO every tick.
            gfxoffSdmaUnhaltDone_ = true;
            __atomic_store_n(&gfxoffSdmaUnhalt_, 0, __ATOMIC_RELEASE);
            phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: opt-in SDMA0 unhalt verification failed; re-halted (fail-closed)");
        }
    }
    // Stage 4 fail-closed safety valve: if a multi-context soft-reset storm tripped recoveryFailClosed,
    // force opt-in GFXOFF off immediately so GFX stays powered and WindowServer/DCN remain responsive.
    const bool ctxFailClosed = sched_.ctxFailClosed();
    gfxoff_.setEnabled(!ctxFailClosed && (__atomic_load_n(&gfxoffGate_, __ATOMIC_RELAXED) != 0));
}

// Item 267: read-only SMU13 STT / power telemetry sysctl storage. File-scope so the pinned PhxBringupService.h
// member layout and the pinned 71-row base table stay untouched. Written on the PM timer thread by
// refreshSysctls() from the already-cached PmState fields (no new SMU mailbox traffic), read by the sysctl rows.
static volatile int32_t gPmSkinTempSys = 0;
static volatile int32_t gPmCurTempSys = 0;
static volatile int32_t gPmDeviceStateSys = 0;
static volatile int32_t gPmFilterAlphaSys = 0;
static volatile int32_t gPmAvgSocketMwSys = 0;
static volatile int32_t gPmVddTdcSys = 0;
static volatile int32_t gPmSocTdcSys = 0;
static volatile int32_t gPmVddEdcSys = 0;
static volatile int32_t gPmSocEdcSys = 0;

void PhxBringup::refreshSysctls() {
    publishZcBridgeProps();
    publishAliasProps();   // an on-demand alias re-check inside queryHiPool/alloc updated the members
    const phx::mm::UmaCounters &uc = uma_.counters();
    phx::uma::HighUmaAllocator::Stats us = uma_.stats();
    ints_[static_cast<uint32_t>(Var::UmaVramAllocs)] = 0;   // quads are written below
    quads_[static_cast<uint32_t>(Var::UmaVramAllocs)] = uc.allocs;
    quads_[static_cast<uint32_t>(Var::UmaVramFrees)] = uc.frees;
    quads_[static_cast<uint32_t>(Var::UmaVramFallbacks)] = uc.fallbacks;
    quads_[static_cast<uint32_t>(Var::UmaVramBytes)] = static_cast<int64_t>(us.usedBytes);
    ints_[static_cast<uint32_t>(Var::UmaVramFaults)] = static_cast<int32_t>(uc.faults);
    quads_[static_cast<uint32_t>(Var::MemBytes)] = budget_.bytes();
    quads_[static_cast<uint32_t>(Var::MemPeak)] = budget_.peak();
    ints_[static_cast<uint32_t>(Var::MemRefVis)] = budget_.refusals(phx::mm::Refusal::Vis);
    ints_[static_cast<uint32_t>(Var::MemRefHi)] = budget_.refusals(phx::mm::Refusal::Hi);
    ints_[static_cast<uint32_t>(Var::MemRefGtt)] = budget_.refusals(phx::mm::Refusal::Gtt);
    ints_[static_cast<uint32_t>(Var::MemRefCap)] = budget_.refusals(phx::mm::Refusal::Cap);
    ints_[static_cast<uint32_t>(Var::MemRefHandles)] = budget_.refusals(phx::mm::Refusal::Handles);
    ints_[static_cast<uint32_t>(Var::MemRefMaps)] = budget_.refusals(phx::mm::Refusal::Maps);
    ints_[static_cast<uint32_t>(Var::MemRefPt)] = budget_.refusals(phx::mm::Refusal::Pt);
    ints_[static_cast<uint32_t>(Var::MemRefAlloc)] = budget_.refusals(phx::mm::Refusal::Alloc);
    ints_[static_cast<uint32_t>(Var::MemRefHost)] = budget_.refusals(phx::mm::Refusal::Host);
    const phx::ip::PmState &pm = ip::smu13State();
    ints_[static_cast<uint32_t>(Var::PmState)] = pm.state;
    ints_[static_cast<uint32_t>(Var::PmDpmMin)] = pm.dpmMin;
    ints_[static_cast<uint32_t>(Var::PmDpmMax)] = pm.dpmMax;
    ints_[static_cast<uint32_t>(Var::PmGfxclk)] = pm.gfxclk;
    ints_[static_cast<uint32_t>(Var::PmGfxclkAvg)] = pm.gfxclkAvg;
    ints_[static_cast<uint32_t>(Var::PmBusy)] = pm.busy;
    ints_[static_cast<uint32_t>(Var::PmBusyAvg)] = pm.busyAvg;
    ints_[static_cast<uint32_t>(Var::PmFclkAvg)] = pm.fclkAvg;
    ints_[static_cast<uint32_t>(Var::PmSocclk)] = pm.socclk;
    ints_[static_cast<uint32_t>(Var::PmMemclk)] = pm.memclk;
    ints_[static_cast<uint32_t>(Var::PmSocketMw)] = pm.socketMw;
    ints_[static_cast<uint32_t>(Var::PmSocketMwAvg)] = pm.socketMwAvg;
    ints_[static_cast<uint32_t>(Var::PmCoreMwAvg)] = pm.coreMwAvg;
    ints_[static_cast<uint32_t>(Var::PmApuMw)] = pm.apuMw;
    ints_[static_cast<uint32_t>(Var::PmVddMw)] = pm.vddMw;
    ints_[static_cast<uint32_t>(Var::PmSocMw)] = pm.socMw;
    ints_[static_cast<uint32_t>(Var::PmGfxTemp)] = pm.gfxTemp;
    ints_[static_cast<uint32_t>(Var::PmSocTemp)] = pm.socTemp;
    ints_[static_cast<uint32_t>(Var::PmThrottler)] = pm.throttler;
    ints_[static_cast<uint32_t>(Var::PmC0)] = pm.c0;
    ints_[static_cast<uint32_t>(Var::PmHardmin)] = pm.hardMin;
    ints_[static_cast<uint32_t>(Var::PmSoftmax)] = pm.softMax;
    ints_[static_cast<uint32_t>(Var::PmUpdates)] = static_cast<int32_t>(pm.updates);
    ints_[static_cast<uint32_t>(Var::PmErrors)] = static_cast<int32_t>(pm.errors);
    ints_[static_cast<uint32_t>(Var::PmVramWasZero)] = pm.vramWasZero;
    ints_[static_cast<uint32_t>(Var::PmCgState)] = pm.cgState;
    ints_[static_cast<uint32_t>(Var::PmCgApplies)] = static_cast<int32_t>(pm.cgApplies);
    // The opt-in leveling's read-only observables (their own additive rows). With the feature off these stay 0.
    __atomic_store_n(&pmPowerLimitApplied_, pm.powerLimitAppliedMw, __ATOMIC_RELAXED);
    __atomic_store_n(&pmPowerLimitErrors_, static_cast<int32_t>(pm.powerLimitErrors), __ATOMIC_RELAXED);
    __atomic_store_n(&pmStapmOpnMw_, pm.stapmOpnMw, __ATOMIC_RELAXED);
    __atomic_store_n(&pmStapmCurMw_, pm.stapmCurMw, __ATOMIC_RELAXED);
    // Item 267: read-only SMU13 STT / power telemetry (cached SmuMetrics_t fields; zero extra mailbox traffic).
    __atomic_store_n(&gPmSkinTempSys, pm.skinTemp, __ATOMIC_RELAXED);
    __atomic_store_n(&gPmCurTempSys, pm.curTemp, __ATOMIC_RELAXED);
    __atomic_store_n(&gPmDeviceStateSys, pm.deviceState, __ATOMIC_RELAXED);
    __atomic_store_n(&gPmFilterAlphaSys, pm.filterAlpha, __ATOMIC_RELAXED);
    __atomic_store_n(&gPmAvgSocketMwSys, pm.avgSocketMw, __ATOMIC_RELAXED);
    __atomic_store_n(&gPmVddTdcSys, pm.vddTdc, __ATOMIC_RELAXED);
    __atomic_store_n(&gPmSocTdcSys, pm.socTdc, __ATOMIC_RELAXED);
    __atomic_store_n(&gPmVddEdcSys, pm.vddEdc, __ATOMIC_RELAXED);
    __atomic_store_n(&gPmSocEdcSys, pm.socEdc, __ATOMIC_RELAXED);
    // SMU13 ThrottlerStatus transient-vs-sustained diagnostics (read-only additive rows).
    const phx::ip::ThrottlerDiag &td = pm.throttlerDiag;
    __atomic_store_n(&pmThrottlerMaskSeenSys_, static_cast<int32_t>(td.maskSeen), __ATOMIC_RELAXED);
    __atomic_store_n(&pmThrottlerHardCountSys_, static_cast<int32_t>(td.hardCount), __ATOMIC_RELAXED);
    __atomic_store_n(&pmEdcGfxCountSys_, static_cast<int32_t>(td.edcGfxCount), __ATOMIC_RELAXED);
    __atomic_store_n(&pmEdcGfxConsecSys_, static_cast<int32_t>(td.edcGfxConsec), __ATOMIC_RELAXED);
    __atomic_store_n(&pmEdcGfxMaxConsecSys_, static_cast<int32_t>(td.edcGfxMaxConsec), __ATOMIC_RELAXED);
    ints_[static_cast<uint32_t>(Var::HangKills)] = static_cast<int32_t>(ip::gfx11Kills());
    ints_[static_cast<uint32_t>(Var::BoDeferred)] = phx::atomic_load_i32(&boCounters_.deferred, phx::Order::Acquire);
    ints_[static_cast<uint32_t>(Var::BoCloseBusy)] = phx::atomic_load_i32(&boCounters_.closeBusy, phx::Order::Acquire);
    quads_[static_cast<uint32_t>(Var::PhxbosFlushBytes)] = phx::atomic_load_i64(&flushBytes_, phx::Order::Acquire);
    ints_[static_cast<uint32_t>(Var::SoftResets)] =
        __atomic_load_n(&sched_.softResets, __ATOMIC_ACQUIRE);
    ints_[static_cast<uint32_t>(Var::WaitTimeouts)] =
        __atomic_load_n(&sched_.clientWaitTimeouts, __ATOMIC_ACQUIRE);
    // Wave 8B RC3: copy the last matched budget-timeout ticket into the read-only debug.phx_wait_timeout_last_*
    // rows. Only when the counter moved, so the PM tick keeps its lock-free fast path (gpuLock is taken only on an
    // actual timeout observation, which is rare).
    const uint32_t wtCount = static_cast<uint32_t>(__atomic_load_n(&sched_.clientWaitTimeouts, __ATOMIC_ACQUIRE));
    if (wtCount != waitTimeoutSnapCount_) {
        phx::sched::WaitTimeout w{};
        if (sched_.waitTimeoutSnapshot(&w)) {
            ints_[static_cast<uint32_t>(Var::WaitTimeoutLastPid)] = w.pid;
            ints_[static_cast<uint32_t>(Var::WaitTimeoutLastQueue)] = static_cast<int32_t>(w.queue);
            quads_[static_cast<uint32_t>(Var::WaitTimeoutLastSeq)] = static_cast<int64_t>(w.seq);
            quads_[static_cast<uint32_t>(Var::WaitTimeoutLastFence)] = static_cast<int64_t>(w.fence);
            ints_[static_cast<uint32_t>(Var::WaitTimeoutLastCount)] = static_cast<int32_t>(w.count);
        }
        waitTimeoutSnapCount_ = wtCount;
    }
    quads_[static_cast<uint32_t>(Var::S4Saves)] = s4_.counters().savedBos;
    quads_[static_cast<uint32_t>(Var::S4Restores)] = s4_.counters().restoredBos;
    ints_[static_cast<uint32_t>(Var::PmGateSuspended)] = pmGate_.suspended() ? 1 : 0;
    // Read under the telemetry lock: every writer (submit accounting, the clients' BO observers) holds it, and a
    // plain load here raced them on the PM timer thread.
    uint64_t telemetryVram = 0;
    uint32_t telemetryUtil = 0;
    if (telemetryLock_) {
        phx_os_mutex_lock(telemetryLock_);
        telemetryVram = telemetry_.vramUsedBytes();
        telemetryUtil = telemetry_.cachedUtilPct();
        phx_os_mutex_unlock(telemetryLock_);
    }
    quads_[static_cast<uint32_t>(Var::VramUsedBytes)] = static_cast<int64_t>(telemetryVram);
    ints_[static_cast<uint32_t>(Var::GpuUtil)] = static_cast<int32_t>(telemetryUtil);
    ints_[static_cast<uint32_t>(Var::GpuTs)] = sched_.tsEnable;
    // VCN observables (their own sysctl rows) and the matching IORegistry keys.
    vcnDecodesSys_ = static_cast<int64_t>(vcn_.decodes());
    vcnEncodesSys_ = static_cast<int64_t>(vcn_.encodes());
    vcnErrorsSys_ = static_cast<int64_t>(vcn_.errors());
    vcnBulkOpsSys_ = static_cast<int64_t>(vcn_.bulkOps());
    vcnArenaOpsSys_ = static_cast<int64_t>(vcn_.arenaOps());
    vcnCtxSys_ = static_cast<int32_t>(vcn_.ctxActive());
    vcnPowerRefSys_ = static_cast<int32_t>(vcn_.powerRef());
    vcnResetsSys_ = static_cast<int32_t>(vcn_.resets());
    vcnGpuVmBosSys_ = static_cast<int64_t>(vcn_.boActive());
    vcnGpuVmBytesSys_ = static_cast<int64_t>(vcn_.boBytes());
    vcnGpuVmFaultsSys_ = static_cast<int32_t>(vcn_.boFaults() > 0x7FFFFFFFull ? 0x7FFFFFFFull : vcn_.boFaults());
    // GFXOFF observables. Always reflect the SDMA snapshot if sampled (including after opt-in
    // debug.phx_gfxoff_sdma_unhalt=1 while debug.phx_gfxoff=0), and preserve FaultDisabled reason
    // after a fault-triggered disable. When neither enabled nor sampled, no lock is taken.
    const bool gfxEn = gfxoff_.enabled();
    const bool faultDisabled = gfxoff_.faultDisabled();
    if (gfxEn || gfxoffSdmaUnhaltDone_ || faultDisabled) {
        gfxoffStateSys_ = gfxoff_.state();
        gfxoffRefSys_ = gfxoff_.refcount();
        gfxoffEntriesSys_ = static_cast<int32_t>(gfxoff_.entries());
        gfxoffErrorsSys_ = static_cast<int32_t>(gfxoff_.errors());
        gfxoffSdmaSys_ = gfxoff_.sdmaOk();
        gfxoffWakesSys_ = static_cast<int32_t>(gfxoff_.wakes());
        gfxoffReasonSys_ = gfxoff_.refusalReason();
        gfxoffEntryUsSys_ = gfxoff_.lastEntryUs();
        const phx::ip::Gfxoff::SdmaDiag sd = gfxoff_.sdmaDiag();
        if (sd.sampled) {
            gfxoffSdmaF32Sys_ = static_cast<int64_t>(sd.f32);
            gfxoffSdmaCntlSys_ = static_cast<int64_t>(sd.cntl);
            gfxoffSdmaCgcgSys_ = static_cast<int64_t>(sd.cgcg);
            gfxoffSdmaStatusSys_ = static_cast<int64_t>(sd.status);
            gfxoffSdmaRbCntlSys_ = static_cast<int64_t>(sd.rbCntl);
        } else {
            gfxoffSdmaF32Sys_ = gfxoffSdmaCntlSys_ = gfxoffSdmaCgcgSys_ = -1;
            gfxoffSdmaStatusSys_ = gfxoffSdmaRbCntlSys_ = -1;
        }
    } else {
        gfxoffStateSys_ = 0;
        gfxoffRefSys_ = 0;
        // Preserve boot-verified SDMA0 unhalt state (1) if selector 128 ran with --sdma; otherwise unsampled (-1).
        if (gfxoffSdmaSys_ != 1) gfxoffSdmaSys_ = -1;
        gfxoffReasonSys_ = 0;
        gfxoffEntryUsSys_ = 0;
        gfxoffSdmaF32Sys_ = gfxoffSdmaCntlSys_ = gfxoffSdmaCgcgSys_ = -1;
        gfxoffSdmaStatusSys_ = gfxoffSdmaRbCntlSys_ = -1;
    }
    publishVcnProps();
    publishPmTelemetryProps(pm);
    publishGfxoffProps();
    publishCtxRecoveryProps();
    // PM readiness is a RANGE over BOTH ADOPTED QUEUES, not the state latch. The live build-36 acceptance measured
    // state=1 with dpm_min=dpm_max=0 before GFX IMU (setup() ran before the PMFW had a valid DpmClocks table) and
    // 800..2700 after the first adoptQueue's hwInitAll re-ran setup(). Neither is a PM policy input on its own: a
    // daemon that read only state=1 would apply policy before the DPM table exists, and one that read the range
    // after only one queue was adopted would apply it while the other ring is still unowned. The earlier
    // temperature/power readings stay valid and are published above regardless.
    const uint32_t flagsNow = __atomic_load_n(&startupFlags_, __ATOMIC_ACQUIRE);
    const uint32_t bothQueues = kStartupComputeQueue | kStartupGfxQueue;
    if ((flagsNow & bothQueues) == bothQueues && pm.state == 1 && pm.dpmMin > 0 && pm.dpmMax > pm.dpmMin)
        __atomic_or_fetch(&startupFlags_, kStartupPm, __ATOMIC_ACQ_REL);
    if (!(__atomic_load_n(&startupFlags_, __ATOMIC_ACQUIRE) & kStartupFault) && sched_.faultValid())
        __atomic_or_fetch(&startupFlags_, kStartupFault, __ATOMIC_ACQ_REL);
    refreshHangTelemetry();
    publishStartup();
}

// ---- IORegistry --------------------------------------------------------------------------------------------------
void PhxBringup::publishProps() {
    setProperty("phx-build", static_cast<unsigned long long>(kKextBuild), 32);
    setProperty("phx-stage", kStage);
    setProperty("phx-debug", debug_);
    setProperty("phx-fb-aper-phys", static_cast<unsigned long long>(fbAperPhys_), 64);
    setProperty("phx-fb-aper-len", static_cast<unsigned long long>(fbAperLen_), 64);
    {
        const PE_Video &v = PE_state.video;
        const uint64_t bootFbBytes = (v.v_rowBytes && v.v_height)
            ? static_cast<uint64_t>(v.v_rowBytes) * static_cast<uint64_t>(v.v_height) : 0ull;
        setProperty("phx-bootfb-bytes", static_cast<unsigned long long>(bootFbBytes), 64);
        setProperty("phx-bootfb-width", static_cast<unsigned long long>(v.v_width), 32);
        setProperty("phx-bootfb-height", static_cast<unsigned long long>(v.v_height), 32);
    }
    setProperty("phx-startup", static_cast<unsigned long long>(0), 32);
    publishGfxoffProps();
    publishCtxRecoveryProps();
}

// The startup contract's observable sequence: kStartupService/ComputeQueue/GfxQueue/Pm/Claimed/Fault, OR-ed by
// the phase that completes and published here. Monotonic per boot; a repeated call with no new bit writes nothing.
void PhxBringup::publishStartup() {
    if (!stateLock_) return;
    phx_os_mutex_lock(stateLock_);
    const UInt32 flags = __atomic_load_n(&startupFlags_, __ATOMIC_ACQUIRE);
    if (flags != publishedStartup_) {
        publishedStartup_ = flags;
        setProperty("phx-startup", static_cast<unsigned long long>(flags), 32);
    }
    phx_os_mutex_unlock(stateLock_);
}

void PhxBringup::publishUmaProps() {
    const phx::mm::UmaPool::Probe &p = uma_.probeResult();
    setProperty("phx-uma-rcc-memsize-mb", static_cast<unsigned long long>(p.discovery.rccMemsizeMb), 32);
    setProperty("phx-uma-discovery-valid", p.discovery.signatureValid);
    setProperty("phx-uma-discovery-offset", static_cast<unsigned long long>(p.discovery.discoveryOffset), 64);
    setProperty("phx-uma-discovery-sig", static_cast<unsigned long long>(p.discovery.discoverySignature), 32);
    setProperty("phx-uma-alias-matched", p.aliasMatched);
    setProperty("phx-uma-alias-same", static_cast<unsigned long long>(p.aliasSame), 32);
    setProperty("phx-uma-alias-total", static_cast<unsigned long long>(p.aliasTotal), 32);
    setProperty("phx-uma-alias-nonzero", static_cast<unsigned long long>(p.aliasNonZero), 32);
    setProperty("phx-uma-plan-valid", p.plan.valid);
    setProperty("phx-uma-pilot-offset", static_cast<unsigned long long>(p.plan.pilotWindow.offset), 64);
    setProperty("phx-uma-pilot-bytes", static_cast<unsigned long long>(p.plan.pilotWindow.bytes), 64);
    setProperty("phx-uma-pilot-host-status", static_cast<unsigned long long>(p.pilotHostStatus), 32);
    setProperty("phx-uma-full-bytes", static_cast<unsigned long long>(p.plan.fullHighWindow.bytes), 64);
    setProperty("phx-uma-full-host-status", static_cast<unsigned long long>(p.fullHostStatus), 32);
    setProperty("phx-vram-policy-valid", vramPlanValid_);
    if (vramPlanValid_) {
        setProperty("phx-vram-policy-tier", phx_vram_tier_name(vramPlan_.tier));
        setProperty("phx-vram-policy-vcn-mode", phx_vcn_arena_mode_name(vramPlan_.vcn_arena_mode));
        setProperty("phx-vram-policy-pilot-offset", static_cast<unsigned long long>(vramPlan_.pilot_window.offset), 64);
        setProperty("phx-vram-policy-pilot-bytes", static_cast<unsigned long long>(vramPlan_.pilot_window.bytes), 64);
        setProperty("phx-vram-policy-gpuvm-bytes", static_cast<unsigned long long>(vramPlan_.gpuvm_pool.bytes), 64);
        setProperty("phx-vram-policy-top-reserve", static_cast<unsigned long long>(vramPlan_.top_reserve.bytes), 64);
        setProperty("phx-vram-policy-warnings", static_cast<unsigned long long>(vramPlan_.warnings), 32);
    }
}

void PhxBringup::publishHwProfileProps() {
    if (hwProfileMatched_) {
        setProperty("phx-hw-profile", hwProfile_.name);
        setProperty("phx-hw-profile-family", phx_hw_family_name(hwProfile_.family));
        setProperty("phx-hw-profile-tier", phx_hw_support_tier_name(hwProfile_.support_tier));
        setProperty("phx-hw-profile-target", hwProfile_.gfx_target);
        setProperty("phx-hw-profile-apu", hwProfile_.is_apu);
        setProperty("phx-hw-profile-cu", static_cast<unsigned long long>(hwProfile_.cu_active_count), 32);
        setProperty("phx-hw-profile-caps", static_cast<unsigned long long>(hwProfile_.caps), 32);
    } else {
        setProperty("phx-hw-profile", "unsupported");
        setProperty("phx-hw-profile-tier", phx_hw_support_tier_name(PHX_HW_TIER_UNSUPPORTED));
    }
}

void PhxBringup::publishCtxRecoveryProps() {
    if (!stateLock_) return;
    phx_ctx_recovery_stats_t st{};
    sched_.ctxRecoveryStats(&st);
    const uint32_t failClosed = st.fail_closed_active ? 1u : 0u;
    phx_os_mutex_lock(stateLock_);
    if (!ctxRecPropsPublished_ ||
        st.banned_contexts != ctxRecPropBanned_ ||
        st.ctx_bans != ctxRecPropBansTotal_ ||
        st.fast_rejected_submits != ctxRecPropFastRejects_ ||
        st.innocent_context_saves != ctxRecPropInnocentSaves_ ||
        st.compositor_graces != ctxRecPropCompGraces_ ||
        failClosed != ctxRecPropFailClosed_ ||
        st.fail_closed_trips != ctxRecPropFailClosedTrips_) {
        ctxRecPropsPublished_ = true;
        ctxRecPropBanned_ = st.banned_contexts;
        ctxRecPropBansTotal_ = st.ctx_bans;
        ctxRecPropFastRejects_ = st.fast_rejected_submits;
        ctxRecPropInnocentSaves_ = st.innocent_context_saves;
        ctxRecPropCompGraces_ = st.compositor_graces;
        ctxRecPropFailClosed_ = failClosed;
        ctxRecPropFailClosedTrips_ = st.fail_closed_trips;
        setProperty("phx-ctx-recovery-active", static_cast<unsigned long long>(st.active_contexts), 32);
        setProperty("phx-ctx-recovery-banned", static_cast<unsigned long long>(st.banned_contexts), 32);
        setProperty("phx-ctx-recovery-bans-total", static_cast<unsigned long long>(st.ctx_bans), 32);
        setProperty("phx-ctx-recovery-fast-rejects", static_cast<unsigned long long>(st.fast_rejected_submits), 32);
        setProperty("phx-ctx-recovery-innocent-saves", static_cast<unsigned long long>(st.innocent_context_saves), 32);
        setProperty("phx-ctx-recovery-compositor-graces", static_cast<unsigned long long>(st.compositor_graces), 32);
        setProperty("phx-ctx-recovery-fail-closed", failClosed != 0u);
        setProperty("phx-ctx-recovery-fail-closed-trips", static_cast<unsigned long long>(st.fail_closed_trips), 32);
    }
    phx_os_mutex_unlock(stateLock_);
}

void PhxBringup::publishPmTelemetryProps(const phx::ip::PmState &pm) {
    // 1 Hz read-only IORegistry mirror of the already-cached SMU13 telemetry (zero extra SMU mailbox traffic).
    // Consumed by SMCPhxSensor via copyProperty() with zero OSBundleLibraries coupling and zero lock coupling.
    // Runs on the PM timer thread with no PhxBringup locks held (safe for setProperty() allocation).
    if (pm.state != 1 || pm.updates == 0u) return;
    const uint64_t nowNs = phx_os_time_ns(os_);
    if (lastPmPropNs_ != 0ull && nowNs >= lastPmPropNs_ && (nowNs - lastPmPropNs_) < 1000000000ull) {
        return;
    }
    if (lastPmPropNs_ != 0ull && pm.updates == lastPmPropUpdates_) {
        return;
    }
    lastPmPropNs_ = nowNs;
    lastPmPropUpdates_ = pm.updates;
    const uint32_t gfxTempMc = phx::telemetry::centiCToMilliCU32(pm.gfxTemp);
    const uint32_t socTempMc = phx::telemetry::centiCToMilliCU32(pm.socTemp);
    const uint32_t gpuMw = phx::telemetry::deriveGpuPowerMw(pm.vddMw, pm.apuMw, pm.coreMwAvg);
    const uint32_t socketMw = phx::telemetry::clampNonNegU32(pm.socketMw);
    const uint32_t gfxclkMhz = phx::telemetry::clampNonNegU32(pm.gfxclk);
    const uint32_t memclkMhz = phx::telemetry::clampNonNegU32(pm.memclk);
    setProperty("phx-pm-gfx-temp-mc", static_cast<unsigned long long>(gfxTempMc), 32);
    setProperty("phx-pm-soc-temp-mc", static_cast<unsigned long long>(socTempMc), 32);
    setProperty("phx-pm-gpu-mw", static_cast<unsigned long long>(gpuMw), 32);
    setProperty("phx-pm-socket-mw", static_cast<unsigned long long>(socketMw), 32);
    setProperty("phx-pm-gfxclk-mhz", static_cast<unsigned long long>(gfxclkMhz), 32);
    setProperty("phx-pm-memclk-mhz", static_cast<unsigned long long>(memclkMhz), 32);
    setProperty("phx-pm-updates", static_cast<unsigned long long>(pm.updates), 32);
}

void PhxBringup::publishGfxoffProps() {
    if (!stateLock_) return;
    const int32_t enabled = gfxoff_.enabled() ? 1 : 0;
    const uint32_t entries = static_cast<uint32_t>(__atomic_load_n(&gfxoffEntriesSys_, __ATOMIC_RELAXED));
    const int32_t sdmaOk = __atomic_load_n(&gfxoffSdmaSys_, __ATOMIC_RELAXED);
    // sdmaOk: 1 = unhalted -> phx-sdma0-halted = 0; 0 = halted -> 1; -1 = unsampled -> -1.
    const int32_t sdmaHalted = sdmaOk < 0 ? -1 : (sdmaOk == 0 ? 1 : 0);
    phx_os_mutex_lock(stateLock_);
    if (!gfxoffPropsPublished_ || enabled != gfxoffPropEnabled_ || entries != gfxoffPropEntries_ ||
        sdmaHalted != gfxoffPropSdmaHalted_) {
        gfxoffPropsPublished_ = true;
        gfxoffPropEnabled_ = enabled;
        gfxoffPropEntries_ = entries;
        gfxoffPropSdmaHalted_ = sdmaHalted;
        setProperty("phx-gfxoff-enabled", enabled != 0);
        setProperty("phx-gfxoff-entries", static_cast<unsigned long long>(entries), 32);
        setProperty("phx-sdma0-halted", static_cast<unsigned long long>(static_cast<int64_t>(sdmaHalted)), 32);
    }
    phx_os_mutex_unlock(stateLock_);
}

// ---- sysctls -----------------------------------------------------------------------------------------------------
void *PhxBringup::sysctlVar(uint32_t i) {
    return kSysctls[i].type == 'q' ? static_cast<void *>(&quads_[i]) : static_cast<void *>(&ints_[i]);
}

// noinline: the 9-row table must stay in its own frame so registerSysctlsOnce stays under the 1024 B cap.
static __attribute__((noinline)) void registerPmSttTelemetrySysctls(phx_os_ctx *os_);   // Item 267

void PhxBringup::registerSysctlsOnce() {
    if (__atomic_load_n(&sysctlUp_, __ATOMIC_ACQUIRE) != 0) return;
    phx_os_mutex_lock(sysctlLock_);
    if (!sysctlUp_) {
        for (uint32_t i = 0; i < kSysctlCount; i++) {
            sysctlDefs_[i].name = kSysctls[i].name;
            sysctlDefs_[i].type = kSysctls[i].type == 'q' ? PHX_OS_SYSCTL_TYPE_QUAD : PHX_OS_SYSCTL_TYPE_INT;
            sysctlDefs_[i].var = sysctlVar(i);
            sysctlDefs_[i].desc = "PhxBringup v2";
            sysctlDefs_[i].flags = kSysctls[i].rd ? PHX_OS_SYSCTL_RD : 0u;
        }
        const int r = phx_os_sysctl_register(os_, sysctlDefs_, kSysctlCount);
        if (r == 0) {
            // selector 23's mutating ops are DEFAULT OFF behind their own gate, registered as a second row so the
            // pinned 71-row live table is untouched. RELEASE/CANCEL/READY stay available when it is 0 so a client
            // can always drain; a write takes effect on the next op (the gate is read per call).
            struct phx_os_sysctl_def gate{};
            gate.name = "phx_surfshare";
            gate.type = PHX_OS_SYSCTL_TYPE_INT;
            gate.var = const_cast<int32_t *>(&surfShareGate_);
            gate.desc = "PhxBringup v2 selector-23 share/async fence (0 off, default)";
            gate.flags = 0;
            const int gr = phx_os_sysctl_register(os_, &gate, 1);
            publishZcBridgeProps();
            if (gr != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: phx_surfshare register failed (%d)", gr);
            // Power-notification DELIVERY record, as separate read-only rows so the pinned 71-row live table
            // is untouched. The userspace observer proves what the PLATFORM sent; these counters prove what
            // THIS driver received (setPowerState is called once per delivered notification).
            const phx::pmnotify::Counters &pc = powerNotify_.counters();
            struct phx_os_sysctl_def pn[19];
            memset(pn, 0, sizeof(pn));
            pn[0] = {"phx_pm_notify_schema", PHX_OS_SYSCTL_TYPE_INT, &gPmNotifySchema,
                     "PhxBringup power-notify schema (1)", PHX_OS_SYSCTL_RD};
            pn[1] = {"phx_pm_notify_session", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.session), "power-notify per-start nonce", PHX_OS_SYSCTL_RD};
            pn[2] = {"phx_pm_notify_total", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.total), "power notifications recorded", PHX_OS_SYSCTL_RD};
            pn[3] = {"phx_pm_notify_first_tickc", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.first_tickc), "first notification mach_continuous_time",
                     PHX_OS_SYSCTL_RD};
            pn[4] = {"phx_pm_notify_first_ticka", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.first_ticka), "first notification mach_absolute_time",
                     PHX_OS_SYSCTL_RD};
            pn[5] = {"phx_pm_willsleep", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.willsleep), "WillSleep callbacks", PHX_OS_SYSCTL_RD};
            pn[6] = {"phx_pm_willsleep_accept", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.willsleep_accept), "accepted WillSleep transitions",
                     PHX_OS_SYSCTL_RD};
            pn[7] = {"phx_pm_willsleep_duplicate", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.willsleep_duplicate), "deduped duplicate WillSleep callbacks",
                     PHX_OS_SYSCTL_RD};
            pn[8] = {"phx_pm_willsleep_drain", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.willsleep_drain), "local drain-timeout WillSleep callbacks",
                     PHX_OS_SYSCTL_RD};
            pn[9] = {"phx_pm_willsleep_accept_tickc", PHX_OS_SYSCTL_TYPE_QUAD,
                     const_cast<uint64_t *>(&pc.willsleep_accept_tickc), "last accepted WillSleep tickc",
                     PHX_OS_SYSCTL_RD};
            pn[10] = {"phx_pm_willsleep_accept_ticka", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.willsleep_accept_ticka), "last accepted WillSleep ticka",
                      PHX_OS_SYSCTL_RD};
            pn[11] = {"phx_pm_didwake", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.didwake), "DidWake callbacks", PHX_OS_SYSCTL_RD};
            pn[12] = {"phx_pm_didwake_resume", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.didwake_resume), "transition-producing DidWake callbacks",
                      PHX_OS_SYSCTL_RD};
            pn[13] = {"phx_pm_didwake_resume_failed", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.didwake_resume_failed), "ResumeDevice attempts that ended "
                      "ResumeFailed (retries, not transitions)", PHX_OS_SYSCTL_RD};
            pn[14] = {"phx_pm_didwake_duplicate", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.didwake_duplicate), "delivered duplicate DidWake callbacks",
                      PHX_OS_SYSCTL_RD};
            pn[15] = {"phx_pm_didwake_resume_tickc", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.didwake_resume_tickc), "last ResumeDevice tickc",
                      PHX_OS_SYSCTL_RD};
            pn[16] = {"phx_pm_didwake_resume_ticka", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.didwake_resume_ticka), "last ResumeDevice ticka",
                      PHX_OS_SYSCTL_RD};
            pn[17] = {"phx_pm_didwake_duplicate_tickc", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.didwake_duplicate_tickc), "last DuplicateWake tickc",
                      PHX_OS_SYSCTL_RD};
            pn[18] = {"phx_pm_didwake_duplicate_ticka", PHX_OS_SYSCTL_TYPE_QUAD,
                      const_cast<uint64_t *>(&pc.didwake_duplicate_ticka), "last DuplicateWake ticka",
                      PHX_OS_SYSCTL_RD};
            const int pnr = phx_os_sysctl_register(os_, pn, 19);
            if (pnr != 0)
                phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: power-notify sysctls register failed (%d)", pnr);
            // The VCN gate and its read-only observables are their own rows (the pinned 71-row table stays
            // byte-identical). Kept in a separate function so this one's stack frame stays under the kernel cap.
            registerVcnSysctls();
            registerVcnGpuVmSysctls();
            registerGfxoffSysctls();
            registerPmGfxMinSysctl();
            registerPmPowerLimitSysctls();
            registerPmThrottlerDiagSysctls();
            registerPmSttTelemetrySysctls(os_);
            registerHangTelemetrySysctls();
            __atomic_store_n(&sysctlUp_, 1u, __ATOMIC_RELEASE);
        } else {
            phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: sysctl table register failed (%d)", r);
        }
    }
    phx_os_mutex_unlock(sysctlLock_);
}

// phx_vcn_vt is RW and DEFAULT 0 (kIOReturnUnsupported until a root write or the phxvcnvt=1 boot arg turns it
// on); the counters are CTLFLAG_RD and are refreshed from the Device on the PM tick. Its own function, so the
// six-row array does not inflate registerSysctlsOnce's kernel stack frame.
void PhxBringup::registerVcnSysctls() {
    struct phx_os_sysctl_def vn[15];
    memset(vn, 0, sizeof(vn));
    vn[0] = {"phx_vcn_vt", PHX_OS_SYSCTL_TYPE_INT, &vcnGate_,
             "PhxBringup VCN 4.0.2 non-root decode gate (0 off, default)", 0};
    vn[1] = {"phx_vcn_decodes", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&vcnDecodesSys_),
             "VCN accepted decode submissions", PHX_OS_SYSCTL_RD};
    vn[2] = {"phx_vcn_errors", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&vcnErrorsSys_),
             "VCN rejected/timed-out/recovered submissions", PHX_OS_SYSCTL_RD};
    vn[3] = {"phx_vcn_ctx_active", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&vcnCtxSys_),
             "VCN live contexts", PHX_OS_SYSCTL_RD};
    vn[4] = {"phx_vcn_power_ref", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&vcnPowerRefSys_),
             "VCN power reference count", PHX_OS_SYSCTL_RD};
    vn[5] = {"phx_vcn_resets", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&vcnResetsSys_),
             "VCN recovery resets", PHX_OS_SYSCTL_RD};
    vn[6] = {"phx_vcn_bulk_ops", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&vcnBulkOpsSys_),
             "VCN selector-127 bulk arena copies completed", PHX_OS_SYSCTL_RD};
    vn[7] = {"phx_vcn_arena_ops", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&vcnArenaOpsSys_),
             "VCN selector-126 arena copies completed", PHX_OS_SYSCTL_RD};
    vn[8] = {"phx_vcn_last_step", PHX_OS_SYSCTL_TYPE_INT, vcn_.lastStepPtr(),
             "VCN state-machine step (1..7 create, 10..13 arena, 20/21 submit, 30/31 timeout/kick fail)",
             PHX_OS_SYSCTL_RD};
    vn[9] = {"phx_vcn_copy_us", PHX_OS_SYSCTL_TYPE_INT, vcnHw_.maxCopyUsPtr(),
             "VCN largest selector-126/127 arena copy, microseconds", PHX_OS_SYSCTL_RD};
    vn[10] = {"phx_vcn_auto_recover", PHX_OS_SYSCTL_TYPE_INT, vcn_.autoRecoverPtr(),
              "VCN power-cycle on timeout/failed kick (0 off, default: fault and return)", 0};
    vn[11] = {"phx_vcn_encodes", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&vcnEncodesSys_),
              "VCN accepted encode submissions", PHX_OS_SYSCTL_RD};
    vn[12] = {"phx_vcn_arena_source", PHX_OS_SYSCTL_TYPE_INT, vcnHw_.arenaSourcePtr(),
              "VCN coherent arena source (0=58MiB BAR0 carve-out default, 1=128MiB high-UMA)", 0};
    vn[13] = {"phx_vcn_copy_mode", PHX_OS_SYSCTL_TYPE_INT, vcnHw_.copyModePtr(),
              "VCN arena copy mode (0=4MiB WB copyback chunk default, 1=4MiB WC chunk, 2=BAR0 aper)", 0};
    vn[14] = {"phx_vcn_powerdown_mode", PHX_OS_SYSCTL_TYPE_INT, vcnHw_.powerDownModePtr(),
              "VCN powerDown mode (0=Linux DPG stop+SMU default, 1=DPG stop only, 2=keep powered)", 0};
    const int vnr = phx_os_sysctl_register(os_, vn, 15);
    if (vnr != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: VCN sysctls register failed (%d)", vnr);
}

// debug.phx_vcn_gpuvm and its read-only observables. DEFAULT 0, so a service that never turns it on behaves
// exactly like the coherent-arena baseline. Kept in its own small frame (K1 caps a kernel frame at 1024 B).
void PhxBringup::registerVcnGpuVmSysctls() {
    struct phx_os_sysctl_def gv[4];
    memset(gv, 0, sizeof(gv));
    gv[0] = {"phx_vcn_gpuvm", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&vcnGpuVmGate_),
             "VCN dynamic per-BO GPUVM mode gate (0 off, default; Stage 1/2 default)", 0};
    gv[1] = {"phx_vcn_gpuvm_bos", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&vcnGpuVmBosSys_),
             "VCN live dynamic GPUVM BOs", PHX_OS_SYSCTL_RD};
    gv[2] = {"phx_vcn_gpuvm_bytes", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&vcnGpuVmBytesSys_),
             "VCN live dynamic GPUVM BO bytes", PHX_OS_SYSCTL_RD};
    gv[3] = {"phx_vcn_gpuvm_faults", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&vcnGpuVmFaultsSys_),
             "VCN dynamic GPUVM BO refusals/failures", PHX_OS_SYSCTL_RD};
    const int r = phx_os_sysctl_register(os_, gv, 4);
    if (r != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: VCN GPUVM sysctls register failed (%d)", r);
}

// debug.phx_gfxoff and its read-only observables, as their own rows: the pinned 71-row live table stays
// byte-identical and the gate is DEFAULT 0, so a service that never turns it on emits exactly the v0.4.0 traffic.
// phx_gfxoff_ms is the idle window in milliseconds (0 = arm on the first quiet tick); phx_gfxoff_state is
// 0 Disabled, 1 Armed (waiting/holding), 2 Allowed (PMFW may power GFX down), 3 Refused (a safety gate tripped).
void PhxBringup::registerGfxoffSysctls() {
    struct phx_os_sysctl_def gf[16];
    memset(gf, 0, sizeof(gf));
    gf[0] = {"phx_gfxoff", PHX_OS_SYSCTL_TYPE_INT, &gfxoffGate_,
             "PhxBringup idle GFXOFF gate (0 off, default); writes latch on the next PM tick", 0};
    gf[1] = {"phx_gfxoff_ms", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffMs_),
             "GFXOFF idle window before arming, milliseconds (0 = first quiet tick)", 0};
    gf[2] = {"phx_gfxoff_state", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffStateSys_),
             "GFXOFF state (0 disabled, 1 armed, 2 allowed, 3 refused)", PHX_OS_SYSCTL_RD};
    gf[3] = {"phx_gfxoff_refcount", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffRefSys_),
             "GFXOFF active holds (submission/reset/debug/VCN)", PHX_OS_SYSCTL_RD};
    gf[4] = {"phx_gfxoff_entries", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffEntriesSys_),
             "AllowGfxOff messages accepted", PHX_OS_SYSCTL_RD};
    gf[5] = {"phx_gfxoff_errors", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffErrorsSys_),
             "GFXOFF refusals (SDMA halted, SMU/wake failure)", PHX_OS_SYSCTL_RD};
    gf[6] = {"phx_gfxoff_sdma_ok", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffSdmaSys_),
             "SDMA0_F32_CNTL.HALT (1 unhalted, 0 halted, -1 not read)", PHX_OS_SYSCTL_RD};
    gf[7] = {"phx_gfxoff_wakes", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffWakesSys_),
             "DisallowGfxOff messages sent", PHX_OS_SYSCTL_RD};
    gf[8] = {"phx_gfxoff_reason", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffReasonSys_),
             "GFXOFF last refusal reason (0 none, 1 SDMA halted, 2 SDMA CGCG not ready, 3 Disallow failed, "
             "4 GFX wake timeout, 5 Allow failed, 6 RLC arm unverified, 7 fault disabled)", PHX_OS_SYSCTL_RD};
    gf[9] = {"phx_gfxoff_entry_us", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffEntryUsSys_),
             "Last arm+AllowGfxOff latency, microseconds", PHX_OS_SYSCTL_RD};
    gf[10] = {"phx_gfxoff_sdma_f32", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&gfxoffSdmaF32Sys_),
              "SDMA0_F32_CNTL (0xF89A) last sampled, 0xFFFFFFFFFFFFFFFF = not sampled", PHX_OS_SYSCTL_RD};
    gf[11] = {"phx_gfxoff_sdma_cntl", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&gfxoffSdmaCntlSys_),
              "SDMA0_CNTL (0x127C) last sampled, bit 28 CGCG enable", PHX_OS_SYSCTL_RD};
    gf[12] = {"phx_gfxoff_sdma_cgcg", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&gfxoffSdmaCgcgSys_),
              "SDMA0_RLC_CGCG_CTRL (0x12BC) last sampled, bit 1 CGCG_INT_ENABLE", PHX_OS_SYSCTL_RD};
    gf[13] = {"phx_gfxoff_sdma_status", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&gfxoffSdmaStatusSys_),
              "SDMA0_STATUS_REG (0x1285) last sampled, bit 11 CGCG_FENCE", PHX_OS_SYSCTL_RD};
    gf[14] = {"phx_gfxoff_sdma_rb_cntl", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&gfxoffSdmaRbCntlSys_),
              "SDMA0_GFX_RB_CNTL (0x12E0) last sampled (read-only diagnostic)", PHX_OS_SYSCTL_RD};
    gf[15] = {"phx_gfxoff_sdma_unhalt", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&gfxoffSdmaUnhalt_),
              "Opt-in safe SDMA0 unhalt without phxdebug=1 (0 off, default; 1 unhalt+verify once)", 0};
    const int r = phx_os_sysctl_register(os_, gf, 16);
    if (r != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: GFXOFF sysctls register failed (%d)", r);
}

// ---- opt-in SMU power-limit leveling: debug.phx_pm_power_limit_mw and its read-only observables ----------------
// Five additive rows outside the pinned 66, all DEFAULT 0. With phx_pm_power_limit_mw at 0 the core is asked for
// nothing and sends no mailbox message. The write path cannot be refused by the sysctl layer (the backend's rows
// are variable-backed), so the request is validated here on the PM tick: out of [15000, 65000] mW is logged,
// counted, and dropped, and the last good value is left in force. Nothing here can produce EAGAIN.
void PhxBringup::registerPmPowerLimitSysctls() {
    struct phx_os_sysctl_def pl[7];
    memset(pl, 0, sizeof(pl));
    pl[0] = {"phx_pm_power_limit_mw", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmPowerLimitMw_),
             "PhxBringup opt-in STAPM=sPPT=fPPT limit in mW (0 off, default; valid 15000..65000)", 0};
    pl[1] = {"phx_pm_power_limit_hold", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmPowerLimitHold_),
             "Re-apply the power limit every ~2 s if the EC overwrites it (0 one-shot, default)", 0};
    pl[2] = {"phx_pm_power_limit_applied", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmPowerLimitApplied_),
             "mW a completed STAPM/fPPT/sPPT sequence accepted (0 none)", PHX_OS_SYSCTL_RD};
    pl[3] = {"phx_pm_power_limit_errors", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmPowerLimitErrors_),
             "Power-limit sequences the PMFW refused (leveling then disarms)", PHX_OS_SYSCTL_RD};
    pl[4] = {"phx_pm_power_limit_rejected", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmPowerLimitRejected_),
             "Writes refused by the 15000..65000 mW bounds check", PHX_OS_SYSCTL_RD};
    // The SMU's own power limits, as read back from SmuMetrics_t (+88 / +90). These are WATTS: verified on the
    // ThinkBook 16 G6+ AHP, where a 50 W sustained limit read back as 54 / 50 (not 54000 / 50000) while
    // CurrentSocketPower beside it was in the tens of thousands of mW. The _mw suffix in the names is a legacy
    // misnomer kept only to preserve the shipped kext's UUID -- which is also why these description strings, and
    // not just the code, must stay byte-identical: they are embedded in the binary and changing one changes the
    // UUID. The unit correction lives in docs/SMU13-POWER-LEVELING.md and PmState::stapmOpnMw instead.
    pl[5] = {"phx_pm_stapm_opn_mw", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmStapmOpnMw_),
             "SmuMetrics_t.StapmOpnLimit, the STAPM platform limit the PMFW holds (mW)", PHX_OS_SYSCTL_RD};
    pl[6] = {"phx_pm_stapm_cur_mw", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmStapmCurMw_),
             "SmuMetrics_t.StapmCurrentLimit, the STAPM limit currently in force (mW)", PHX_OS_SYSCTL_RD};
    const int r = phx_os_sysctl_register(os_, pl, 7);
    if (r != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: PM power-limit sysctls register failed (%d)", r);
}

// Five read-only additive rows for the SMU13 ThrottlerStatus diagnostics (SMU 13.0.4 DriverIf 8 bit map,
// src/phxbringup/core/ip/throttler_diag.h). They let the soak harness and owner telemetry distinguish an isolated
// transient EDC_GFX (bit 12) pulse from sustained throttling or a thermal/TDC/PROCHOT/EDC_CPU/reserved hard bit.
// The pinned 71-row live table stays byte-identical; total registered demand becomes 139/256.
void PhxBringup::registerPmThrottlerDiagSysctls() {
    struct phx_os_sysctl_def td[5];
    memset(td, 0, sizeof(td));
    td[0] = {"phx_pm_throttler_mask_seen", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmThrottlerMaskSeenSys_),
             "Bitwise OR of every SMU13 ThrottlerStatus sample since boot", PHX_OS_SYSCTL_RD};
    td[1] = {"phx_pm_edc_gfx_count", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmEdcGfxCountSys_),
             "SMU13 ThrottlerStatus samples with EDC_GFX (bit 12) set", PHX_OS_SYSCTL_RD};
    td[2] = {"phx_pm_edc_gfx_consec", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmEdcGfxConsecSys_),
             "Consecutive SMU13 samples with EDC_GFX (bit 12) set", PHX_OS_SYSCTL_RD};
    td[3] = {"phx_pm_edc_gfx_max_consec", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmEdcGfxMaxConsecSys_),
             "Longest consecutive SMU13 EDC_GFX run since boot", PHX_OS_SYSCTL_RD};
    td[4] = {"phx_pm_throttler_hard_count", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&pmThrottlerHardCountSys_),
             "SMU13 samples with thermal/TDC/PROCHOT/EDC_CPU/reserved throttler bits", PHX_OS_SYSCTL_RD};
    const int r = phx_os_sysctl_register(os_, td, 5);
    if (r != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: PM throttler-diag sysctls register failed (%d)", r);
}

// Item 267: nine read-only additive rows for the SMU13 STT / power telemetry fields of SmuMetrics_t (DriverIf 8).
// All cached from the existing per-tick metrics transfer (zero new SMU mailbox writes, zero new polling timers).
// The pinned 71-row live table stays byte-identical; total registered demand becomes 181/256. A free function so
// registerSysctlsOnce's kernel stack frame is untouched and PhxBringupService.h needs no new members.
static __attribute__((noinline)) void registerPmSttTelemetrySysctls(phx_os_ctx *os_) {
    struct phx_os_sysctl_def st[9];
    memset(st, 0, sizeof(st));
    st[0] = {"phx_pm_skin_temp", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmSkinTempSys),
             "SmuMetrics_t.SkinTemp, STT skin temperature (centi-C, raw uint16)", PHX_OS_SYSCTL_RD};
    st[1] = {"phx_pm_cur_temp", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmCurTempSys),
             "SmuMetrics_t.CurTemp, current temperature (centi-C, raw uint16)", PHX_OS_SYSCTL_RD};
    st[2] = {"phx_pm_device_state", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmDeviceStateSys),
             "SmuMetrics_t.DeviceState, PMFW device state (raw uint16)", PHX_OS_SYSCTL_RD};
    st[3] = {"phx_pm_filter_alpha", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmFilterAlphaSys),
             "SmuMetrics_t.FilterAlphaValue, STT filter alpha (raw uint16)", PHX_OS_SYSCTL_RD};
    st[4] = {"phx_pm_avg_socket_mw", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmAvgSocketMwSys),
             "SmuMetrics_t.AverageSocketPower, filtered socket power (mW)", PHX_OS_SYSCTL_RD};
    st[5] = {"phx_pm_vdd_tdc", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmVddTdcSys),
             "SmuMetrics_t.VddTdcValue, VDDCR_VDD TDC (raw uint16, mA)", PHX_OS_SYSCTL_RD};
    st[6] = {"phx_pm_soc_tdc", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmSocTdcSys),
             "SmuMetrics_t.SocTdcValue, VDDCR_SOC TDC (raw uint16, mA)", PHX_OS_SYSCTL_RD};
    st[7] = {"phx_pm_vdd_edc", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmVddEdcSys),
             "SmuMetrics_t.VddEdcValue, VDDCR_VDD EDC (raw uint16, mA)", PHX_OS_SYSCTL_RD};
    st[8] = {"phx_pm_soc_edc", PHX_OS_SYSCTL_TYPE_INT,
             const_cast<int32_t *>(&gPmSocEdcSys),
             "SmuMetrics_t.SocEdcValue, VDDCR_SOC EDC (raw uint16, mA)", PHX_OS_SYSCTL_RD};
    const int r = phx_os_sysctl_register(os_, st, 9);
    if (r != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: PM STT telemetry sysctls register failed (%d)", r);
}

// The PM tick's latch: the only place a request becomes a core call. Runs after applyTuningInputs(), so it sees
// this tick's values. Default-off costs two relaxed loads and a compare.
void PhxBringup::latchPmPowerLimit() {
    const int32_t want = __atomic_load_n(&pmPowerLimitMw_, __ATOMIC_RELAXED);
    const int32_t hold = __atomic_load_n(&pmPowerLimitHold_, __ATOMIC_RELAXED) ? 1 : 0;
    // A value that is neither 0 nor in range is refused here: never latched, never sent.
    if (want != 0 && (want < ip::kPowerLimitMinMw || want > ip::kPowerLimitMaxMw)) {
        __atomic_fetch_add(&pmPowerLimitRejected_, 1, __ATOMIC_RELAXED);
        // Only log the transition into an invalid request, not every tick.
        if (pmPowerLimitLatched_ != -1) {
            pmPowerLimitLatched_ = -1;
            phx_os_log(os_, PHX_OS_LOG_ERROR,
                       "v2: phx_pm_power_limit_mw %d outside [%d, %d] mW: ignored", want,
                       ip::kPowerLimitMinMw, ip::kPowerLimitMaxMw);
        }
        return;
    }
    ip::PmConfig &pm = ip::smu13Config();
    const bool holdChanged = pm.powerLimitHold != hold;
    pm.powerLimitHold = hold;
    // Ask the core only when the request actually changed: the setter is the one place that can put messages on
    // the wire, and it must not be called every tick for a one-shot write. A hold toggle re-runs the setter too,
    // so turning the hold on AFTER a one-shot apply actually arms it (otherwise the EC-overwrite countermeasure
    // would silently never engage).
    const int32_t effective = want == 0 ? 0 : want;
    if (effective != pmPowerLimitLatched_ || holdChanged) {
        (void)ip::smu13SetPowerLimit(effective);
        pmPowerLimitLatched_ = effective;
    }
}

// debug.phx_pm_gfx_min: the opt-in floor the clock policy applies in mode 1/2. Own row (DEFAULT 0), so the pinned
// 71-row live table stays byte-identical and the default path keeps the PMFW's own MinGfxClk. A plain int variable
// the kernel handler writes; applyTuningInputs() latches it on the next PM tick, and phxpm::clampRange bounds it.
void PhxBringup::registerPmGfxMinSysctl() {
    struct phx_os_sysctl_def row{};
    row.name = "phx_pm_gfx_min";
    row.type = PHX_OS_SYSCTL_TYPE_INT;
    row.var = const_cast<int32_t *>(&pmGfxMin_);
    row.desc = "PhxBringup opt-in PM floor MHz for mode 1/2 (0 = PMFW MinGfxClk, default)";
    const int r = phx_os_sysctl_register(os_, &row, 1);
    if (r != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: PM gfx_min sysctl register failed (%d)", r);
}

// ---- telemetry ---------------------------------------------------------------------------------------------------
void PhxBringup::telemetryOpen(int32_t pid, const char *name) {
    if (telemetryLock_) { phx_os_mutex_lock(telemetryLock_); telemetry_.clientOpen(pid, name); phx_os_mutex_unlock(telemetryLock_); }
}
void PhxBringup::telemetryClose(int32_t pid) {
    if (telemetryLock_) { phx_os_mutex_lock(telemetryLock_); telemetry_.clientClose(pid); phx_os_mutex_unlock(telemetryLock_); }
}
void PhxBringup::telemetrySubmit(int32_t pid, uint64_t submitNs) {
    if (telemetryLock_) { phx_os_mutex_lock(telemetryLock_); telemetry_.noteSubmit(pid, submitNs); phx_os_mutex_unlock(telemetryLock_); }
}
void PhxBringup::telemetryGpuTime(int32_t pid, uint64_t gpuNs, bool hw) {
    if (telemetryLock_) { phx_os_mutex_lock(telemetryLock_); telemetry_.addGpuTime(pid, gpuNs, hw); phx_os_mutex_unlock(telemetryLock_); }
}
// BO backing deltas from the client's BoTable (core/mm/MemoryObserver). Called under the client lock on create
// (rank Client -> Telemetry is ascending) and with no lock on release: the observer itself never blocks.
void PhxBringup::telemetryMemory(int32_t pid, int64_t vramDelta, int64_t gttDelta, int64_t hostDelta) {
    if (!telemetryLock_) return;
    phx_os_mutex_lock(telemetryLock_);
    telemetry_.addMemory(pid, vramDelta, gttDelta, hostDelta);
    phx_os_mutex_unlock(telemetryLock_);
}
void PhxBringup::telemetrySnapshot(PhxGpuTelemetrySnapshot *out) {
    if (!out) return;
    const uint64_t vis = fbSize_ ? fbSize_ : phx::mm::Budgets{}.visTotal;
    if (telemetryLock_) phx_os_mutex_lock(telemetryLock_);
    telemetry_.snapshot(*out, phx_os_time_ns(os_), vis, phx::mm::Budgets{}.gttCap);
    if (telemetryLock_) phx_os_mutex_unlock(telemetryLock_);
}

void PhxBringup::smuTelemetrySnapshot(PhxGpuSmuTelemetry *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->version = PHX_TELEMETRY_SMU_ABI_VERSION;
    const phx::ip::PmState &pm = ip::smu13State();
    if (pm.state != 1 || pm.updates == 0u) {
        out->valid = 0u;
        return;
    }
    out->valid = 1u;
    out->gfxclkMhz = phx::telemetry::clampNonNegU32(pm.gfxclk);
    out->gfxclkAvgMhz = phx::telemetry::clampNonNegU32(pm.gfxclkAvg);
    out->socclkMhz = phx::telemetry::clampNonNegU32(pm.socclk);
    out->memclkMhz = phx::telemetry::clampNonNegU32(pm.memclk);
    out->gfxBusyPct = phx::telemetry::clampPct(pm.busy);
    out->gfxTempCentiC = phx::telemetry::clampNonNegU32(pm.gfxTemp);
    out->socTempCentiC = phx::telemetry::clampNonNegU32(pm.socTemp);
    out->gpuPowerMw = phx::telemetry::deriveGpuPowerMw(pm.vddMw, pm.apuMw, pm.coreMwAvg);
    out->socPowerMw = phx::telemetry::clampNonNegU32(pm.socMw);
    out->socketPowerMw = phx::telemetry::clampNonNegU32(pm.socketMw);
    out->throttler = static_cast<uint32_t>(pm.throttler);
    out->stapmCurW = phx::telemetry::clampNonNegU32(pm.stapmCurMw);
    out->reserved = 0ull;
}

// The scheduler's first-fault capture runs under gpuLock (rank Gpu) and asks for the retained name here; the
// telemetry lock is rank Telemetry, the documented ascending order. One bounded copy, no allocation.
uint32_t PhxBringup::telemetryName(int32_t pid, char *out, uint32_t cap) {
    if (!out || !cap) return 0;
    out[0] = '\0';
    if (!telemetryLock_) return 0;
    char name[PHX_TELEMETRY_NAME_LEN] = {};
    phx_os_mutex_lock(telemetryLock_);
    const bool found = telemetry_.procName(pid, name);
    phx_os_mutex_unlock(telemetryLock_);
    if (!found) return 0;
    uint32_t n = 0;
    while (n + 1 < cap && name[n]) { out[n] = name[n]; n++; }
    out[n] = '\0';
    return n;
}

// ---- PhxAccel bridge: phxGpuTelemetry (invoked by PhxAccel on this service) ---------------------------------------
IOReturn PhxBringup::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (fn && fn->isEqualTo(PHX_TELEMETRY_FN)) {
        if (!p1) return kIOReturnBadArgument;
        telemetrySnapshot(static_cast<PhxGpuTelemetrySnapshot *>(p1));
        return kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(PHX_TELEMETRY_SMU_FN)) {
        if (!p1) return kIOReturnBadArgument;
        smuTelemetrySnapshot(static_cast<PhxGpuSmuTelemetry *>(p1));
        return kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(phx::v2::kPhxSurfResolveFn)) {
        // The display path asks, for the IOSurface OBJECT it is about to flip, which shared backing generation is
        // live and which composited version carries it. In-kernel only; id-only queries are impossible.
        if (!p1) return kIOReturnBadArgument;
        phx::v2::PhxSurfResolveEsc *e = static_cast<phx::v2::PhxSurfResolveEsc *>(p1);
        if (e->version != phx::v2::kPhxSurfResolveVersion) return kIOReturnUnsupported;
        e->status = static_cast<uint32_t>(surfaceResolve(e->identity, e->surfaceID, e->plane, &e->backingRef,
                                                         &e->seq, &e->state));
        return kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(phx::v2::kPhxSurfPresentFn)) {
        // The display path's latch confirmation. In-kernel only (a user client cannot reach this symbol), and the
        // fence re-checks everything: the exact IOSurface object, the version, the live backing generation, the
        // Composited state, and a nonzero latch token. The reply is in band so the caller can log the refusal.
        if (!p1) return kIOReturnBadArgument;
        const uint32_t version = *static_cast<const uint32_t *>(p1);
        if (version == phx::v2::kPhxSurfPresentVersion2) {
            phx::v2::PhxSurfPresentEsc2 *e = static_cast<phx::v2::PhxSurfPresentEsc2 *>(p1);
            e->status = static_cast<uint32_t>(surfacePresentLatched2(
                e->identity, e->surfaceID, e->plane, e->seq, e->backingRef, e->head, e->latchToken, e->lease,
                e->address, e->vmid));
            return kIOReturnSuccess;
        }
        phx::v2::PhxSurfPresentEsc *e = static_cast<phx::v2::PhxSurfPresentEsc *>(p1);
        if (e->version != phx::v2::kPhxSurfPresentVersion) return kIOReturnUnsupported;
        e->status = static_cast<uint32_t>(surfacePresentLatched(e->identity, e->surfaceID, e->plane, e->seq,
                                                                e->backingRef, e->head, e->latchToken));
        return kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(phx::v2::kPhxSurfDcnAcquireFn)) {
        if (!p1) return kIOReturnBadArgument;
        phx::v2::PhxSurfDcnAcquireEsc *e = static_cast<phx::v2::PhxSurfDcnAcquireEsc *>(p1);
        if (e->version != phx::v2::kPhxSurfDcnAcquireVersion || !e->pages) return kIOReturnUnsupported;
        e->status = static_cast<uint32_t>(surfaceDcnAcquire(
            e->identity, e->surfaceID, e->plane, e->head, e->width, e->height, e->pitch, e->format, e->pages,
            e->maxPages, &e->pageCount, &e->backingRef, &e->seq, &e->lease));
        return kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(phx::v2::kPhxSurfDcnReleaseFn)) {
        if (!p1) return kIOReturnBadArgument;
        phx::v2::PhxSurfDcnReleaseEsc *e = static_cast<phx::v2::PhxSurfDcnReleaseEsc *>(p1);
        if (e->version != phx::v2::kPhxSurfDcnReleaseVersion) return kIOReturnUnsupported;
        e->status = static_cast<uint32_t>(surfaceDcnRelease(e->lease, e->head));
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

// ---- VCN 4.0.2 non-root decode (selectors 120..125) ---------------------------------------------------------------
// The hardware half of phx::vcn::Device. It owns the kernel-private windows (stack, context, fw_shared, the single
// unified ring, the fence page) in VMID 0 at the same offsets tools/phxctl/vcnboot.cpp proved on the 780M, runs
// SMU PowerUpVcn/PowerDownVcn through the one mailbox, and executes the VCN 4.0.2 DPG SRAM boot. Every entry point
// here runs with NO Device lock held (the Device's transition latch guarantees it), so blocking SMU/PSP calls and
// the per-iteration delay in a poll are legal.
namespace {
constexpr uint64_t kVcnWindowsOff      = 0x0C400000ull;   // 4 MiB above the 4 GiB carve-out's TMR
constexpr uint64_t kVcnFencePageBytes  = 4096ull;
constexpr uint32_t kVcnDpgSramSlot     = 0x980000u;       // inside fw_buf, above the VCN firmware image slot
constexpr uint32_t kVcnPgfsmAllTilesOn = 0x15155555u;
constexpr uint32_t kVcnPgfsmMask       = 0x3F3FFFFFu;

// Linux vcn_v4_0_dpg_mode's indirection: an SRAM (register,value) pair addresses VCN VID/AON SRAM, not MMIO.
bool vcnDpgInternalOffset(uint32_t seg1Offset, uint32_t *out) {
    const uint32_t byteAddr = ((phx_vcn40::kSeg1 + seg1Offset) << 2) & 0xFFFFFu;
    constexpr uint32_t kVidSoc = 0x1fb00u;
    constexpr uint32_t kAonSoc = 0x1f800u;
    if (byteAddr >= kVidSoc && byteAddr < kVidSoc + 0x2600u) {
        *out = (byteAddr - kVidSoc) >> 2;
        return true;
    }
    if (byteAddr >= kAonSoc && byteAddr < kAonSoc + 0x600u) {
        *out = ((byteAddr - kAonSoc) + 0x30000u) >> 2;
        return true;
    }
    return false;
}
} // namespace

bool PhxBringup::vcnEnabled() {
    if (stopped_ || !os_) return false;
    const bool on = __atomic_load_n(&vcnGate_, __ATOMIC_ACQUIRE) != 0;
    // The Device reads its gate on every mutating selector, so a runtime sysctl write takes effect on the next call.
    vcn_.setGate(on);
    vcn_.setGpuVmGate(on && __atomic_load_n(&vcnGpuVmGate_, __ATOMIC_ACQUIRE) != 0);
    return on;
}

bool PhxBringup::vcnGpuVmEnabled() {
    if (stopped_ || !os_) return false;
    const bool vt = __atomic_load_n(&vcnGate_, __ATOMIC_ACQUIRE) != 0;
    const bool gv = vt && __atomic_load_n(&vcnGpuVmGate_, __ATOMIC_ACQUIRE) != 0;
    vcn_.setGate(vt);
    vcn_.setGpuVmGate(gv);
    return gv;
}

uint64_t PhxBringup::vcnCoherentPoolBytes() {
    // Same budget publishVcnProps() writes to "phx-vcn-arena-pool-bytes": the active pool length,
    // or the planned pool before the pool has been initialized. Clamped to PHXN_VCN_MAX_MC_ARENA
    // by the planner; the selector path saturates to uint32.
    uint64_t poolBytes = vcnHw_.arenaPoolBytes_;
    if (!poolBytes) {
        uint64_t plannedOff = 0, plannedBytes = 0;
        if (vcnHw_.plannedArena(&plannedOff, &plannedBytes)) poolBytes = plannedBytes;
    }
    return poolBytes;
}

uint64_t PhxBringup::vcnGpuVmPoolBytes() { return vcnHw_.gpuVmPoolBytes(); }

void PhxBringup::publishVcnProps() {
    setProperty("phx-vcn-decodes", static_cast<unsigned long long>(vcn_.decodes()), 64);
    setProperty("phx-vcn-encodes", static_cast<unsigned long long>(vcn_.encodes()), 64);
    setProperty("phx-vcn-power", static_cast<unsigned long long>(vcn_.powered() ? 1u : 0u), 32);
    setProperty("phx-vcn-fw-loaded", vcn_.firmwareLoaded());
    const char *backing = vcnHw_.arenaBackingName();
    uint64_t poolBytes = vcnHw_.arenaPoolBytes_;
    uint64_t vaBase = 0;
    if (!backing) {
        const int32_t src = __atomic_load_n(&vcnHw_.arenaSource_, __ATOMIC_ACQUIRE);
        backing = (src != 0 && uma_.mode() >= 1) ? "pending-uma-chunk" : "pending-bar0-chunk";
    }
    if (vcnHw_.arenaRegionOff_ && fbMcBase_) vaBase = fbMcBase_ + vcnHw_.arenaRegionOff_;
    if (!poolBytes) {
        uint64_t plannedOff = 0, plannedBytes = 0;
        if (vcnHw_.plannedArena(&plannedOff, &plannedBytes)) {
            poolBytes = plannedBytes;
            if (!vaBase && plannedOff && fbMcBase_) vaBase = fbMcBase_ + plannedOff;
        }
    }
    setProperty("phx-vcn-arena-backing", backing);
    setProperty("phx-vcn-arena-pool-bytes", static_cast<unsigned long long>(poolBytes), 64);
    if (vaBase) setProperty("phx-vcn-arena-va-base", static_cast<unsigned long long>(vaBase), 64);
    // Stage 1 dynamic VCN GPUVM gate/progress observables (default off; additive keys outside the pinned table).
    setProperty("phx-vcn-gpuvm", __atomic_load_n(&vcnGpuVmGate_, __ATOMIC_ACQUIRE) != 0);
    setProperty("phx-vcn-gpuvm-pool-bytes", static_cast<unsigned long long>(vcnHw_.gpuVmPoolBytes()), 64);
    setProperty("phx-vcn-gpuvm-bos", static_cast<unsigned long long>(vcn_.boActive()), 32);
    setProperty("phx-vcn-gpuvm-bytes", static_cast<unsigned long long>(vcn_.boBytes()), 64);
    setProperty("phx-vcn-gpuvm-faults", static_cast<unsigned long long>(vcn_.boFaults()), 64);
    // The breadcrumb of the last state-machine step, so a wedged create/submit says exactly where it stopped.
    setProperty("phx-vcn-last-step", static_cast<unsigned long long>(vcn_.lastStep()), 32);
    // Stage 3C-2 observability: publish the latched post-timeout register/MMHUB snapshot so a wedge stays
    // readable in ioreg even after kern.msgbuf rollover or unified-log filtering.
    const phx::vcn::TimeoutDiagSnapshot td = vcnHw_.timeoutDiag_.snapshot();
    setProperty("phx-vcn-timeout-seq", static_cast<unsigned long long>(td.seq), 32);
    setProperty("phx-vcn-timeout-rptr", static_cast<unsigned long long>(td.rptr), 32);
    setProperty("phx-vcn-timeout-wptr", static_cast<unsigned long long>(td.wptr), 32);
    setProperty("phx-vcn-timeout-status", static_cast<unsigned long long>(td.status), 32);
    setProperty("phx-vcn-timeout-vcpu", static_cast<unsigned long long>(td.vcpu), 32);
    setProperty("phx-vcn-timeout-pwr", static_cast<unsigned long long>(td.pwr), 32);
    setProperty("phx-vcn-timeout-mmhub-fault", static_cast<unsigned long long>(td.mmhubFault), 32);
    setProperty("phx-vcn-timeout-mmhub-addr", static_cast<unsigned long long>(td.mmhubAddr), 64);
    // Coherent-MC arena outcome. initArenaRegion runs under the Device lock and only records the result, so report
    // it once here (unlocked): 1 = pool ready (off/bytes/mc published), 2 = refused on this geometry.
    if (!vcnHw_.arenaReported_ && (vcnHw_.arenasInit_ || vcnHw_.arenaRefused_)) {
        vcnHw_.arenaReported_ = true;
        const uint32_t state = vcnHw_.arenasInit_ ? 1u : 2u;
        setProperty("phx-vcn-arena-state", static_cast<unsigned long long>(state), 32);
        if (state == 1u) {
            const uint64_t mc = (fbMcBase_ ? fbMcBase_ : 0ull) + vcnHw_.arenaRegionOff_;
            setProperty("phx-vcn-arena-off", static_cast<unsigned long long>(vcnHw_.arenaRegionOff_), 64);
            setProperty("phx-vcn-arena-bytes", static_cast<unsigned long long>(vcnHw_.arenaRegionBytes_), 64);
            setProperty("phx-vcn-arena-mc", static_cast<unsigned long long>(mc), 64);
            IOLog("PhxBringup: vcn: coherent arena pool off=0x%llx bytes=0x%llx (mc=0x%llx)\n",
                  (unsigned long long)vcnHw_.arenaRegionOff_, (unsigned long long)vcnHw_.arenaRegionBytes_,
                  (unsigned long long)mc);
        } else {
            setProperty("phx-vcn-arena-reason", static_cast<unsigned long long>(vcnHw_.arenaRefuseWindowsEnd_), 64);
            IOLog("PhxBringup: vcn: coherent arena unavailable (windowsEnd=0x%llx fb=0x%llx cap=0x%llx)\n",
                  (unsigned long long)vcnHw_.arenaRefuseWindowsEnd_, (unsigned long long)fbSize_,
                  (unsigned long long)PHXN_VCN_MAX_MC_ARENA);
        }
    }
}

IOReturn PhxBringup::vcnStageFw(uint32_t op, uint32_t offset, uint32_t size, const void *bytes, uint64_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!os_ || !fbAper_) return kIOReturnNotReady;
    if (vcnAutoState_.staged) {
        if (op == 1) { out[0] = 0; return kIOReturnSuccess; }
        if (op == 2) {
            out[0] = 0;
            out[2] = static_cast<uint32_t>(vcn_.firmwareMc());
            out[3] = static_cast<uint32_t>(vcn_.firmwareMc() >> 32);
            return kIOReturnSuccess;
        }
    }
    if (op == 1) {
        if (!bytes || size == 0 || size > 4096u) return kIOReturnBadArgument;
        const IOReturn r = fwStage(offset, bytes, size);
        out[0] = r == kIOReturnSuccess ? 0u : 1u;
        return r;
    }
    if (op == 2) {
        if (size == 0) return kIOReturnBadArgument;
        uint64_t w[4] = {0, 0, 0, 0};
        const IOReturn r = loadIpFw(phx_vcn40::kPspFwTypeVcn, offset, size, w);
        // Stage 10F: the pool, its one WB alias and the coherent page table are built HERE, right after the
        // firmware is in the TMR and before any VCN_CTX CREATE can run. This is the only pre-create hook that runs
        // with no Device lock held; kernelRing() keeps an idempotent call as the safety net for a non-VT path.
        if (r == kIOReturnSuccess) (void)vcnHw_.initCoherentIdentity();
        for (int i = 0; i < 4; i++) out[i] = w[i];
        return r;   // loadIpFw latches a successful type-13 placement for the unprivileged path
    }
    if (op == 3) {
        out[0] = vcn_.firmwareLoaded() ? 1u : 0u;
        out[1] = vcn_.firmwareMc();
        out[2] = vcn_.firmwareBytes();
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

IOReturn PhxBringup::vcnAutoBringup() {
#if PHX_VCN_FW_EMBEDDED
    if (!os_ || !fbAper_ || !fwBufSize_) {
        phx::vcn::PhxVcnAutoBootPolicy{}.fail(&vcnAutoState_);
        phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: VCN autonomous stage skipped: prerequisites unavailable (fwbuf=%u)", fwBufSize_);
        return kIOReturnNotReady;
    }
    uint8_t *raw = static_cast<uint8_t *>(IOMalloc(kPhxVcnFwRawSize));
    if (!raw) {
        phx::vcn::PhxVcnAutoBootPolicy{}.fail(&vcnAutoState_);
        phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: VCN autonomous stage failed: firmware buffer allocation");
        return kIOReturnNoMemory;
    }
    size_t written = 0;
    const phx::vcn::FirmwareResult verified = phx::vcn::phx_vcn_fw_decompress_and_verify(
        phx_vcn_fw_zblob, kPhxVcnFwCompressedSize, raw, kPhxVcnFwRawSize, kPhxVcnFwSha256, &written);
    IOReturn result = kIOReturnError;
    phx::Status identityStatus = phx::Status::NotReady;
    constexpr uint32_t kVcnFwSlot = 0x900000u;
    uint32_t payloadOff = 0, payloadSize = 0;
    const bool parsed = verified == phx::vcn::FirmwareResult::Ok && written == kPhxVcnFwRawSize &&
        phx::vcn::phx_vcn_fw_parse_payload(raw, written, &payloadOff, &payloadSize);
    if (parsed && static_cast<uint64_t>(kVcnFwSlot) + payloadSize <= fwBufSize_) {
        // Select the high-UMA arena before creating the coherent identity.  The
        // rescue -phxvcn_bar0 path is the only reason to retain the BAR0 carve-out.
        __atomic_store_n(&vcnHw_.arenaSource_, vcnAutoState_.useBar0 ? 0 : 1, __ATOMIC_RELEASE);
        result = fwStage(kVcnFwSlot, raw + payloadOff, payloadSize);
        if (result == kIOReturnSuccess) {
            uint64_t out[4] = {};
            result = loadIpFw(phx_vcn40::kPspFwTypeVcn, kVcnFwSlot, payloadSize, out);
            if (result == kIOReturnSuccess && out[0] == 0 && (out[2] | out[3]) != 0 && vcn_.firmwareLoaded()) {
                identityStatus = vcnHw_.initCoherentIdentity();
                if (identityStatus != phx::Status::Ok) result = kIOReturnError;
            } else {
                phx_os_log(os_, PHX_OS_LOG_ERROR,
                           "v2: VCN autonomous LOAD_IP_FW rejected (rc=0x%x psp=0x%x mc=0x%llx loaded=%u)",
                           static_cast<unsigned>(result), static_cast<unsigned>(out[0]),
                           static_cast<unsigned long long>((out[3] << 32) | out[2]),
                           vcn_.firmwareLoaded() ? 1u : 0u);
                if (result == kIOReturnSuccess) result = kIOReturnError;
            }
        }
    }
    else {
        phx_os_log(os_, PHX_OS_LOG_ERROR,
                   "v2: VCN autonomous stage rejected: verify=%u written=%u parsed=%u payload_off=%u payload_size=%u fwbuf=%u",
                   static_cast<unsigned>(verified), static_cast<unsigned>(written), parsed ? 1u : 0u,
                   payloadOff, payloadSize, fwBufSize_);
    }
    bzero(raw, kPhxVcnFwRawSize);
    IOFree(raw, kPhxVcnFwRawSize);
    if (result == kIOReturnSuccess) {
        phx::vcn::PhxVcnAutoBootPolicy{}.complete(&vcnAutoState_, true, !vcnAutoState_.useBar0 && !vcnAutoArgs_.gpuVmOff, false);
        __atomic_store_n(&vcnGate_, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&vcnGpuVmGate_, (!vcnAutoState_.useBar0 && !vcnAutoArgs_.gpuVmOff) ? 1 : 0, __ATOMIC_RELEASE);
        vcn_.setGate(true);
        vcn_.setGpuVmGate(__atomic_load_n(&vcnGpuVmGate_, __ATOMIC_ACQUIRE) != 0);
        publishVcnProps();
        IOLog("PhxBringup: VCN autonomous staging complete (arena_source=%d gpuvm=%d payload_off=%u payload_bytes=%u identity=%u)\n",
              __atomic_load_n(&vcnHw_.arenaSource_, __ATOMIC_ACQUIRE),
              __atomic_load_n(&vcnGpuVmGate_, __ATOMIC_ACQUIRE), payloadOff, payloadSize,
              static_cast<unsigned>(identityStatus));
        phx_os_log(os_, PHX_OS_LOG_INFO, "v2: VCN autonomous stage complete (arena=%u gpuvm=%u payload_off=%u payload_bytes=%u identity=%u)",
                   __atomic_load_n(&vcnHw_.arenaSource_, __ATOMIC_ACQUIRE),
                   __atomic_load_n(&vcnGpuVmGate_, __ATOMIC_ACQUIRE), payloadOff, payloadSize,
                   static_cast<unsigned>(identityStatus));
    } else { phx::vcn::PhxVcnAutoBootPolicy{}.fail(&vcnAutoState_); }
    if (result != kIOReturnSuccess)
        phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: VCN autonomous stage failed: rc=0x%x", static_cast<unsigned>(result));
    return result;
#else
    phx::vcn::PhxVcnAutoBootPolicy{}.fail(&vcnAutoState_);
    phx_os_log(os_, PHX_OS_LOG_INFO, "v2: VCN autonomous stage skipped: embedded firmware unavailable");
    return kIOReturnUnsupported;
#endif
}

bool PhxBringup::VcnHw::windows(uint64_t *endOut) {
    if (!d || !d->aperture_.fb || !d->fbAperLen_ || !d->fbMcBase_) return false;
    if (ringDwords_ < PHXN_VCN_MIN_RING_DW || ringDwords_ > PHXN_VCN_MAX_RING_DW ||
        (ringDwords_ & (ringDwords_ - 1u)))
        return false;
    stackOff_ = kVcnWindowsOff;
    contextOff_ = stackOff_ + phx_vcn40::kStackBytes;
    fwSharedOff_ = contextOff_ + phx_vcn40::kContextBytes;
    ringOff_ = fwSharedOff_ + phx_vcn40::kFwSharedBytes;
    fenceOff_ = ringOff_ + static_cast<uint64_t>(ringDwords_) * 4u;
    windowsEnd_ = fenceOff_ + kVcnFencePageBytes;
    // The CPU aperture must cover the whole window, and the window must lie inside the MC carve-out the firmware
    // addresses; both are checked before a single register is written.
    if (windowsEnd_ > d->fbAperLen_) return false;
    if (d->fbSize_ && windowsEnd_ > d->fbSize_) return false;
    if (endOut) *endOut = windowsEnd_;
    return true;
}

bool PhxBringup::VcnHw::rd(uint32_t reg, uint32_t *out) {
    return d && out && d->readRegs(reg, 1, out) == kIOReturnSuccess;
}

bool PhxBringup::VcnHw::wr(uint32_t reg, uint32_t value) {
    uint32_t rb = 0;
    return d && d->writeReg(reg, value, &rb) == kIOReturnSuccess;
}

bool PhxBringup::VcnHw::rmw(uint32_t reg, uint32_t clear, uint32_t set) {
    uint32_t v = 0;
    if (!rd(reg, &v)) return false;
    return wr(reg, (v & ~clear) | set);
}

bool PhxBringup::VcnHw::pollReg(uint32_t reg, uint32_t mask, uint32_t expected, uint32_t timeoutUs,
                                uint32_t *last) {
    for (uint32_t waited = 0;; waited += 100) {
        uint32_t v = 0;
        if (!rd(reg, &v)) {
            if (last) *last = 0;
            return false;
        }
        if ((v & mask) == expected) {
            if (last) *last = v;
            return true;
        }
        if (waited >= timeoutUs) {
            if (last) *last = v;
            return false;
        }
        if (d && d->os_) phx_os_delay_us(d->os_, 100);
    }
}

bool PhxBringup::VcnHw::sramPair(uint32_t seg1Offset, uint32_t value) {
    uint32_t internal = 0;
    if (!vcnDpgInternalOffset(seg1Offset, &internal)) return false;
    if (sramDwords_ + 2 > sizeof(sram_) / sizeof(sram_[0])) return false;
    sram_[sramDwords_++] = internal;
    sram_[sramDwords_++] = value;
    return true;
}

bool PhxBringup::VcnHw::smuPower(bool up) {
    if (!d) return false;
    const phx::ip::Block *smu = d->ipDev_.find(phx::ip::IdSmu);
    if (!smu || !smu->ctx) return false;
    return phx::ip::smuPowerVcn(smu->ctx, up, 0) == phx::Status::Ok;
}

void PhxBringup::VcnHw::zeroWindows() {
    if (!d || !d->aperture_.fb || windowsEnd_ <= stackOff_) return;
    volatile uint32_t *w = reinterpret_cast<volatile uint32_t *>(d->aperture_.fb + stackOff_);
    const uint64_t dwords = (windowsEnd_ - stackOff_) / 4u;
    for (uint64_t i = 0; i < dwords; i++) w[i] = 0;
    __asm__ __volatile__("sfence" ::: "memory");
    d->hdpFlush();
}

bool PhxBringup::VcnHw::fwSharedInit() {
    if (!d) return false;
    const uint32_t off = static_cast<uint32_t>(fwSharedOff_);
    const uint32_t flags = (1u << 2) | (1u << 4) | (1u << 11);   // unified queue, DRM key inject, SMU DPM
    if (d->vramWrite(off, flags) != kIOReturnSuccess) return false;
    if (d->vramWrite(off + 16u, 1u) != kIOReturnSuccess) return false;      // unified_queue.is_enabled
    if (d->vramWrite(off + 120u, 1u) != kIOReturnSuccess) return false;     // smu_interface_type = APU
    if (d->vramWrite(off + 124u, 2u) != kIOReturnSuccess) return false;     // drm_key_wa = ASD_HANDSHAKING
    d->hdpFlush();
    uint32_t rb[2] = {0, 0};
    if (d->vramRead(off, 2, rb) != kIOReturnSuccess || rb[0] != flags) return false;
    if (d->vramRead(off + 16u, 1, rb) != kIOReturnSuccess || rb[0] != 1u) return false;
    return true;
}

bool PhxBringup::VcnHw::dpgBoot() {
    if (!d || !d->os_) return false;
    sramDwords_ = 0;
    // vcn_v4_0_disable_clock_gating_dpg_mode
    if (!sramPair(phx_vcn40::kUvdCgcCtrl, (1u << 2) | (4u << 6))) return false;
    if (!sramPair(phx_vcn40::kUvdCgcGate, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdSuvdCgcGate, 1u)) return false;
    if (!sramPair(phx_vcn40::kUvdSuvdCgcCtrl, 0)) return false;
    // enable the VCPU clock while holding BLK_RST
    if (!sramPair(phx_vcn40::kUvdVcpuCntl,
                  (0xFFu << 20) | phx_vcn40::kVcpuCntlClkEn | phx_vcn40::kVcpuCntlBlkRst))
        return false;
    if (!sramPair(phx_vcn40::kUvdMastintEn, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdLmiCtrl,
                  phx_vcn40::kLmiCtrlWriteCleanTimerEn | 0x00000200u | 0x00004000u |
                      phx_vcn40::kLmiCtrlMaskMcUrgent | phx_vcn40::kLmiCtrlDataCoherencyEn |
                      phx_vcn40::kLmiCtrlVcpuDataCoherencyEn | 8u | 0x00100000u))
        return false;
    if (!sramPair(phx_vcn40::kUvdMpcCntl, 2u << 3)) return false;
    if (!sramPair(phx_vcn40::kUvdMpcSetMuxa0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24))) return false;
    if (!sramPair(phx_vcn40::kUvdMpcSetMuxb0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24))) return false;
    if (!sramPair(phx_vcn40::kUvdMpcSetMux, (0u << 0) | (1u << 3) | (2u << 6))) return false;

    // vcn_v4_0_mc_resume_dpg_mode: the PSP filled CACHE0/CACHE1; we hand it CACHE2 (context) and NC0 (fw_shared).
    if (!sramPair(phx_vcn40::kUvdLmiVcpuCacheBarLo, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdLmiVcpuCacheBarHi, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdVcpuCacheOffset0, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdVcpuCacheSize0, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdLmiVcpuCache1BarLo, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdLmiVcpuCache1BarHi, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdVcpuCacheOffset1, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdVcpuCacheSize1, phx_vcn40::kStackBytes)) return false;
    const uint64_t ctxMc = d->fbMcBase_ + contextOff_;
    if (!sramPair(phx_vcn40::kUvdLmiVcpuCache2BarLo, static_cast<uint32_t>(ctxMc))) return false;
    if (!sramPair(phx_vcn40::kUvdLmiVcpuCache2BarHi, static_cast<uint32_t>(ctxMc >> 32))) return false;
    if (!sramPair(phx_vcn40::kUvdVcpuCacheOffset2, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdVcpuCacheSize2, phx_vcn40::kContextBytes)) return false;
    const uint64_t shMc = d->fbMcBase_ + fwSharedOff_;
    if (!sramPair(phx_vcn40::kUvdLmiVcpuNc0BarLo, static_cast<uint32_t>(shMc))) return false;
    if (!sramPair(phx_vcn40::kUvdLmiVcpuNc0BarHi, static_cast<uint32_t>(shMc >> 32))) return false;
    if (!sramPair(phx_vcn40::kUvdVcpuNoncacheOffset0, 0)) return false;
    if (!sramPair(phx_vcn40::kUvdVcpuNoncacheSize0, phx_vcn40::kFwSharedBytes)) return false;
    if (!sramPair(phx_vcn40::kUvdGfx10AddrConfig, 0x00000242u)) return false;

    // release VCPU BLK_RST, enable LMI UMC, enable the master interrupt
    if (!sramPair(phx_vcn40::kUvdVcpuCntl, (0xFFu << 20) | phx_vcn40::kVcpuCntlClkEn)) return false;
    if (!sramPair(phx_vcn40::kUvdLmiCtrl2, 0x1fu << 17)) return false;
    if (!sramPair(phx_vcn40::kUvdMastintEn, phx_vcn40::kMastintEnVcpuEn)) return false;

    const uint32_t bytes = sramDwords_ * 4u;
    if (d->fwStage(kVcnDpgSramSlot, sram_, bytes) != kIOReturnSuccess) return false;
    uint64_t lo[4] = {0, 0, 0, 0};
    // kPspFwTypeVcn0Ram: psp_gfx_if.h GFX_FW_TYPE_VCN0_RAM (49). The PSP runs the indirection, not us.
    if (d->loadIpFw(49u, kVcnDpgSramSlot, bytes, lo) != kIOReturnSuccess || lo[0] != 0) return false;

    // Unified ring (ring_enc[0]): RB base/size, then the FW_QUEUE_RING_RESET handshake with VCN_RB_ENABLE bit 2.
    const uint64_t ringMc = d->fbMcBase_ + ringOff_;
    if (!wr(phx_vcn40::reg1(phx_vcn40::kUvdRbBaseLo), static_cast<uint32_t>(ringMc))) return false;
    if (!wr(phx_vcn40::reg1(phx_vcn40::kUvdRbBaseHi), static_cast<uint32_t>(ringMc >> 32))) return false;
    if (!wr(phx_vcn40::reg1(phx_vcn40::kUvdRbSize), ringDwords_)) return false;
    const uint32_t rbEnReg = phx_vcn40::reg1(phx_vcn40::kVcnRbEnable);
    const uint32_t rptrReg = phx_vcn40::reg1(phx_vcn40::kUvdRbRptr);
    const uint32_t wptrReg = phx_vcn40::reg1(phx_vcn40::kUvdRbWptr);
    uint32_t rbEn = 0;
    if (!rd(rbEnReg, &rbEn)) return false;
    if (!wr(rbEnReg, rbEn & ~0x4u)) return false;
    if (d->vramWrite(static_cast<uint32_t>(fwSharedOff_) + 16u, 1u | (1u << 8)) != kIOReturnSuccess) return false;
    d->hdpFlush();
    if (!wr(rptrReg, 0)) return false;
    // vcnboot.cpp:699: the WPTR must be written with the RPTR readback, not a blind 0, so the engine sees an idle ring.
    uint32_t rptr = 0;
    if (!rd(rptrReg, &rptr)) return false;
    if (!wr(wptrReg, rptr)) return false;
    if (!wr(rbEnReg, rbEn | 0x4u)) return false;
    if (d->vramWrite(static_cast<uint32_t>(fwSharedOff_) + 16u, 1u) != kIOReturnSuccess) return false;
    d->hdpFlush();
    return true;
}

bool PhxBringup::VcnHw::dpgStop() {
    if (!d) return false;
    // Exact upstream Linux vcn_v4_0_stop_dpg_mode() (drivers/gpu/drm/amd/amdgpu/vcn_v4_0.c):
    //   1. Unpause DPG if paused (regUVD_DPG_PAUSE NJ_PAUSE_DPG_REQ_MASK = bit 2).
    //   2. Wait for UVD_POWER_STATUS[1:0] == 1 (UVD_POWER_STATUS__UVD_POWER_STATUS_MASK = 0x3, NOT 0x1).
    //   3. Wait for UVD_RB_RPTR == UVD_RB_WPTR.
    //   4. Re-confirm UVD_POWER_STATUS[1:0] == 1.
    //   5. Clear ONLY UVD_POWER_STATUS__UVD_PG_MODE_MASK (bit 2, 0x4u) -- preserve bit 0 (1) and bit 8 (UVD_PG_EN,
    //      0x100u). Clearing 0x105u wiped UVD_POWER_STATUS & UVD_PG_EN before SMU PowerDownVcn and triggered an
    //      immediate SoC hard reset on Phoenix 780M.
    //   6. Read UVD_STATUS back to flush posted writes.
    // Linux vcn_v4_0_stop() jumps straight to `done:` (amdgpu_dpm_enable_vcn(false)) in DPG mode and NEVER executes
    // non-DPG soft-reset/CGC RMW writes against DPG-gated tiles (which read back 0xFFFFFFFF).
    const uint32_t dpgPauseReg = phx_vcn40::reg1(0x0014);      // regUVD_DPG_PAUSE
    const uint32_t rptrReg = phx_vcn40::reg1(phx_vcn40::kUvdRbRptr);
    const uint32_t wptrReg = phx_vcn40::reg1(phx_vcn40::kUvdRbWptr);
    const uint32_t pwrReg = phx_vcn40::reg1(0x0002);           // regUVD_POWER_STATUS
    const uint32_t statusReg = phx_vcn40::reg1(phx_vcn40::kUvdStatus);
    bool ok = true;

    // 1. Unpause DPG (vcn_v4_0_pause_dpg_mode UNPAUSE): only write if NJ_PAUSE_DPG_REQ (bit 2) is set.
    {
        uint32_t pauseVal = 0;
        if (rd(dpgPauseReg, &pauseVal) && pauseVal != 0xFFFFFFFFu && (pauseVal & 0x4u)) {
            if (!wr(dpgPauseReg, pauseVal & ~0xCu)) ok = false;
        }
    }

    // 2. Wait for UVD_POWER_STATUS[1:0] == 1 (tiles off / DPG idle).
    uint32_t pwr1 = 0;
    const bool idle1 = pollReg(pwrReg, 0x3u, 0x1u, 200000u, &pwr1);

    // 3. Wait for UVD_RB_RPTR == UVD_RB_WPTR.
    uint32_t wptr0 = 0, rptr0 = 0;
    const bool wptrOk = rd(wptrReg, &wptr0);
    const bool ringIdle = wptrOk && pollReg(rptrReg, 0xFFFFFFFFu, wptr0, 200000u, &rptr0);

    // 4. Re-confirm UVD_POWER_STATUS[1:0] == 1.
    uint32_t pwr2 = 0;
    const bool idle2 = pollReg(pwrReg, 0x3u, 0x1u, 200000u, &pwr2);
    const bool cleanIdle = idle1 && ringIdle && idle2;

    // 5. UNCONDITIONAL: clear ONLY UVD_PG_MODE (bit 2, 0x4u), leaving bit 0 and UVD_PG_EN (bit 8) intact.
    uint32_t pwrBefore = 0;
    if (!rd(pwrReg, &pwrBefore)) ok = false;
    else if (!wr(pwrReg, pwrBefore & ~0x4u)) ok = false;

    // 6. Read UVD_STATUS back to flush all posted register writes before SMU PowerDownVcn.
    uint32_t statusNow = 0;
    if (!rd(statusReg, &statusNow)) ok = false;

    uint32_t rptr = 0, wptr = 0, pwr = 0, status = 0;
    (void)rd(rptrReg, &rptr);
    (void)rd(wptrReg, &wptr);
    (void)rd(statusReg, &status);
    (void)rd(pwrReg, &pwr);
    IOLog("PhxBringup: vcn: dpgStop clean=%d (i1=%d r=%d i2=%d) rptr=%u wptr=%u status=0x%08x pwr=0x%08x->0x%08x\n",
          cleanIdle ? 1 : 0, idle1 ? 1 : 0, ringIdle ? 1 : 0, idle2 ? 1 : 0, rptr, wptr, status, pwrBefore, pwr);
    return cleanIdle && ok;
}

phx::Status PhxBringup::VcnHw::powerUp() {
    if (!d || !d->os_) return phx::Status::NotReady;
    // The VCN's registers and its DPG boot sit behind the same SMU/GFX power domain: take a GFXOFF hold for the
    // whole sequence. Fail closed (Busy) if GFX could not be proven powered -- never touch a parked block.
    PhxBringup::GfxoffGuard gfx(d);
    if (!gfx.ok) return phx::Status::Busy;
    if (!d->vcn_.firmwareLoaded()) return phx::Status::NotReady;   // D2: fail closed, never touch a file here
    if (up_) {
        uint32_t rptr = 0;
        if (rd(phx_vcn40::reg1(phx_vcn40::kUvdRbRptr), &rptr) && rptr < ringDwords_)
            bootWptr_ = rptr & (ringDwords_ - 1u);
        return phx::Status::Ok;
    }
    if (!windows(nullptr)) return phx::Status::NoResources;

    const auto fail = [this]() -> phx::Status {
        (void)dpgStop();
        (void)smuPower(false);
        return phx::Status::Faulted;
    };
    if (!smuPower(true)) return phx::Status::Faulted;

    // The block only answers after it leaves its gated state; poll read-only for up to 100 ms.
    bool answered = false;
    for (uint32_t waited = 0; waited <= 100000u; waited += 1000u) {
        uint32_t st = 0;
        if (rd(phx_vcn40::reg1(0x0002), &st) && st != 0xFFFFFFFFu) {
            answered = true;
            break;
        }
        phx_os_delay_us(d->os_, 1000);
    }
    if (!answered) {
        (void)smuPower(false);
        return phx::Status::Faulted;
    }

    // vcn_v4_0_disable_static_power_gating(): power up all the tiles, then clear UVD_POWER_STATUS[8,1:0].
    uint32_t st = 0;
    if (rd(phx_vcn40::reg1(0x0001), &st) && (st & kVcnPgfsmMask)) {
        if (!wr(phx_vcn40::reg1(0x0000), kVcnPgfsmAllTilesOn)) return fail();
        uint32_t last = 0;
        if (!pollReg(phx_vcn40::reg1(0x0001), kVcnPgfsmMask, 0, 200000u, &last)) return fail();
    }

    // No MMHUB-global register programming here: only the per-VMID context set below (programMmhubVmid) is safe on
    // this platform. The MMHUB L2/aperture/TLB globals live at UEFI defaults and are deliberately left alone.
    zeroWindows();
    if (!fwSharedInit()) return fail();

    // vcn_v4_0_start_dpg_mode(adev, 0, indirect = true): the PSP-loaded VCN0_RAM table only executes while
    // UVD_POWER_STATUS selects DPG mode. Clearing 0x103 (the old non-DPG path) left the block at 0x0, so the DPG
    // SRAM boot never ran and the VCPU stayed down. Set STALL_DPG | UVD_PG_MODE | UVD_PG_EN = 0x105.
    const uint32_t pwrReg = phx_vcn40::reg1(0x0002);
    uint32_t pwr = 0;
    if (!rd(pwrReg, &pwr)) return fail();
    if (!wr(pwrReg, (pwr & ~0x3u) | 1u)) return fail();
    if (!rd(pwrReg, &pwr)) return fail();
    pwr |= (1u << 2) | (1u << 8);   // UVD_PG_MODE | UVD_PG_EN -> 0x105
    if (!wr(pwrReg, pwr)) return fail();

    if (!dpgBoot()) return fail();

    // Post-boot VCPU ringtest (amdgpu_vcn_enc_ring_test_ring, vcnboot.cpp:740-758): one VCN_ENC_CMD_END + 63 NO_OP,
    // a 64-dword frame, placed RELATIVE to the engine's live RPTR. Polling a hardcoded rptr==64 is a false positive
    // when a previous wedged run already left RPTR at 64 while the VCPU is halted. If the engine does not consume
    // the frame at (start + 64) & mask, the VCPU never woke up and the boot must FAIL CLOSED.
    const uint32_t rptrReg = phx_vcn40::reg1(phx_vcn40::kUvdRbRptr);
    const uint32_t wptrReg = phx_vcn40::reg1(phx_vcn40::kUvdRbWptr);
    uint32_t rptr0 = 0, wptr0 = 0, vcpuCntl = 0;
    if (!rd(rptrReg, &rptr0) || !rd(wptrReg, &wptr0) || !rd(phx_vcn40::reg1(phx_vcn40::kUvdVcpuCntl), &vcpuCntl))
        return fail();
    (void)wptr0;   // observed for the record; the frame is placed relative to RPTR, and WPTR is written below
    const uint32_t mask = ringDwords_ - 1u;
    const uint32_t start = rptr0 & mask;
    const uint32_t target = (start + 64u) & mask;   // ringDwords_ >= 256, so target != start
    // DPG mode dynamically power-gates the VCN core tile until wptrReg = target wakes it, so a direct MMIO read of
    // UVD_VCPU_CNTL here legitimately returns 0xFFFFFFFF on a healthy boot. It is a DIAGNOSTIC only: the relative
    // ringtest below is the authoritative VCPU wake/liveness proof. The sole pre-kick guard is RPTR validity.
    IOLog("PhxBringup: vcn: dpg pre-kick rptr=%u wptr=%u vcpu=0x%08x (DPG tile may still be gated)\n", rptr0,
          wptr0, vcpuCntl);
    if (rptr0 >= ringDwords_) {
        uint32_t statusNow = 0, pwrNow = 0;
        (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdStatus), &statusNow);
        (void)rd(pwrReg, &pwrNow);
        IOLog("PhxBringup: vcn: dpg ringtest FAILED (start=%u target=%u rptr=%u pwr=0x%08x status=0x%08x "
              "vcpu=0x%08x)\n",
              start, target, rptr0, pwrNow, statusNow, vcpuCntl);
        return fail();
    }
    volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(d->aperture_.fb + ringOff_);
    for (uint32_t i = 0; i < 64u; i++) ring[(start + i) & mask] = i == 0 ? 0x1u : 0x0u;
    __asm__ __volatile__("sfence" ::: "memory");
    d->hdpFlush();
    if (!wr(wptrReg, target)) return fail();
    uint32_t lastRptr = 0;
    uint32_t statusNow = 0;
    if (!pollReg(rptrReg, 0xFFFFFFFFu, target, 1000000u, &lastRptr)) {
        uint32_t pwrNow = 0, vcpuNow = 0;
        (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdStatus), &statusNow);
        (void)rd(pwrReg, &pwrNow);
        (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdVcpuCntl), &vcpuNow);
        IOLog("PhxBringup: vcn: dpg ringtest FAILED (start=%u target=%u rptr=%u pwr=0x%08x status=0x%08x "
              "vcpu=0x%08x)\n",
              start, target, lastRptr, pwrNow, statusNow, vcpuNow);
        return fail();
    }
    // The engine's RPTR and WPTR are both at `target` now: the Device starts its first client packet there.
    bootWptr_ = target;
    up_ = true;
    dpgMode_ = true;
    powerUps_++;
    uint32_t pwrNow = 0, vcpuNow = 0;
    (void)rd(pwrReg, &pwrNow);
    (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdStatus), &statusNow);
    (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdVcpuCntl), &vcpuNow);
    IOLog("PhxBringup: vcn: dpg ringtest OK (%u -> %u, pwr=0x%08x, status=0x%08x, vcpu=0x%08x)\n", start, target,
          pwrNow, statusNow, vcpuNow);
    return phx::Status::Ok;
}

phx::Status PhxBringup::VcnHw::powerDown() {
    if (!d) return phx::Status::NotReady;
    // Powering down touches VCN registers; wake GFX first. This runs even if the wake did not answer: the block
    // must still be stopped (the caller is dropping the last reference or tearing the driver down).
    PhxBringup::GfxoffGuard gfx(d);
    if (!up_) return phx::Status::Ok;
    const int32_t mode = __atomic_load_n(&powerDownMode_, __ATOMIC_ACQUIRE);
    if (mode == 2) {
        uint32_t rptr = 0;
        if (rd(phx_vcn40::reg1(phx_vcn40::kUvdRbRptr), &rptr) && rptr < ringDwords_)
            bootWptr_ = rptr & (ringDwords_ - 1u);
        IOLog("PhxBringup: vcn: powerDown skipped (mode=2 keep-powered, rptr=%llu)\n",
              (unsigned long long)bootWptr_);
        return phx::Status::Ok;
    }
    // Linux vcn_v4_0_stop(): fw_shared->sq.queue_mode |= FW_QUEUE_DPG_HOLD_OFF (2).
    // struct amdgpu_fw_shared_unified_queue_struct { uint8_t is_enabled; uint8_t queue_mode; ... }
    // -> queue_mode lives at byte 1 (bits 15:8), so FW_QUEUE_DPG_HOLD_OFF is (2u << 8), never 2u.
    uint32_t sq = 0;
    if (d->vramRead(static_cast<uint32_t>(fwSharedOff_) + 16u, 1, &sq) == kIOReturnSuccess)
        (void)d->vramWrite(static_cast<uint32_t>(fwSharedOff_) + 16u, sq | (2u << 8));
    d->hdpFlush();
    const bool stopped = dpgStop();
    up_ = false;
    dpgMode_ = false;
    bool off = true;
    if (mode != 1) {
        off = smuPower(false);
    } else {
        IOLog("PhxBringup: vcn: powerDown mode=1 skipped smuPower(false)\n");
    }
    powerDowns_++;
    return (stopped && off) ? phx::Status::Ok : phx::Status::Faulted;
}

phx::Status PhxBringup::VcnHw::kernelRing(uint32_t **ringKvaOut, uint32_t *ringDwordsOut, uint64_t *ringMcOut,
                                          uint64_t *fenceGpuVaOut, uint32_t *fenceDwordsOut) {
    if (!ringKvaOut || !ringDwordsOut || !ringMcOut || !fenceGpuVaOut || !fenceDwordsOut)
        return phx::Status::BadArgument;
    uint64_t end = 0;
    if (!windows(&end)) return phx::Status::NoResources;
    // Build the coherent identity table now, while this runs with NO Device lock held (it allocates, and
    // phx_os_mem_alloc may sleep). A failure is not fatal: the GPUVM mode never touches it and a coherent create
    // fails closed because coherentPtRoot() stays 0.
    (void)initCoherentIdentity();
    *ringKvaOut = reinterpret_cast<uint32_t *>(d->aperture_.fb + ringOff_);
    *ringDwordsOut = ringDwords_;
    *ringMcOut = d->fbMcBase_ + ringOff_;
    *fenceGpuVaOut = d->fbMcBase_ + fenceOff_;
    *fenceDwordsOut = static_cast<uint32_t>(kVcnFencePageBytes / 4u);
    return phx::Status::Ok;
}

phx::Status PhxBringup::VcnHw::kick(uint64_t wptrDw) {
    if (!d || !d->aperture_.fb || !up_) return phx::Status::NotReady;
    const uint32_t mask = ringDwords_ - 1u;
    const uint32_t idx = static_cast<uint32_t>(wptrDw) & mask;
    uint32_t rptr = 0;
    if (!rd(phx_vcn40::reg1(phx_vcn40::kUvdRbRptr), &rptr)) return phx::Status::NotReady;
    // The ring is full when the engine has not consumed at least one whole packet's worth of dwords. The CPU never
    // writes past `rptr + ringDwords - 128`; Busy is retryable, so the Device does not stage the packet either.
    const uint32_t used = (idx + ringDwords_ - (rptr & mask)) & mask;
    if (used > ringDwords_ - 128u) return phx::Status::Busy;
    d->hdpFlush();   // make the CPU's ring writes visible to the VCPU before the write pointer moves
    if (!wr(phx_vcn40::reg1(phx_vcn40::kUvdRbWptr), idx)) return phx::Status::NotReady;
    return phx::Status::Ok;
}

phx::Status PhxBringup::VcnHw::ringRptr(uint32_t *rptrDw) {
    if (!d || !rptrDw || !up_) return phx::Status::NotReady;
    uint32_t rptr = 0;
    if (!rd(phx_vcn40::reg1(phx_vcn40::kUvdRbRptr), &rptr)) return phx::Status::NotReady;
    *rptrDw = rptr;
    return phx::Status::Ok;
}

// MMHUB 3.0.1 context programming for one client VMID. Offsets are the Linux mmhub_3_0_1_offset.h values recorded
// in core/vcn/vcn_ring.h (BASE_IDX 1 -> segment 0x1A000). Order mirrors core/vm/tlb.cpp's GCVM vmidProgram:
// base, CNTL, start, end, then a drain. The base is written VALID | SYSTEM because the page directory is host RAM.
phx::Status PhxBringup::VcnHw::programMmhubVmid(uint32_t vmid, uint64_t rootPhys) {
    using namespace phx::vcn;
    if (!d) return phx::Status::NotReady;
    if (vmid < kClientVmidFirst || vmid > kClientVmidLast) return phx::Status::BadArgument;
    if (!rootPhys || (rootPhys & 4095ull)) return phx::Status::BadArgument;
    const uint64_t base = rootPhys | 3ull;   // VALID | SYSTEM, exactly as the GCVM path writes it
    if (!wr(kMmhubPtBaseLo0 + 2u * vmid, static_cast<uint32_t>(base))) return phx::Status::NotReady;
    if (!wr(kMmhubPtBaseHi0 + 2u * vmid, static_cast<uint32_t>(base >> 32))) return phx::Status::NotReady;
    if (!wr(kMmhubCtx0Cntl + vmid, kMmhubCtxCntlValue)) return phx::Status::NotReady;
    if (!wr(kMmhubPtStartLo0 + 2u * vmid, 0)) return phx::Status::NotReady;
    if (!wr(kMmhubPtStartHi0 + 2u * vmid, 0)) return phx::Status::NotReady;
    if (!wr(kMmhubPtEndLo0 + 2u * vmid, kMmhubCtxEndLoValue)) return phx::Status::NotReady;
    if (!wr(kMmhubPtEndHi0 + 2u * vmid, kMmhubCtxEndHiValue)) return phx::Status::NotReady;
    // Invalidate on MMHUB ENG0. ENG16 (0x1A761/0x1A773/0x1A785) belongs to PhxAMDFB zero-copy and must never be
    // touched from here: a VCN invalidation on it would race every display flip.
    if (!wr(kMmhubInvEng0Sem, 1)) return phx::Status::NotReady;
    if (!wr(kMmhubInvEng0Req, kMmhubInvReqBase | (1u << vmid))) return phx::Status::NotReady;
    uint32_t last = 0;
    if (!pollReg(kMmhubInvEng0Ack, 1u << vmid, 1u << vmid, 100000u, &last)) return phx::Status::Timeout;
    if (!wr(kMmhubInvEng0Sem, 0)) return phx::Status::NotReady;
    return phx::Status::Ok;
}

// Called by Device::wait() on a timeout, before recover(). Reads the wedged engine's state and the MMHUB fault
// registers, latches the snapshot for IORegistry (phx-vcn-timeout-*), and logs it. Deliberately never reads
// 0x1A751 (reading it would take the ENG0 lock).
void PhxBringup::VcnHw::logTimeoutDiag(uint32_t seq) {
    if (!d) return;
    using namespace phx::vcn;
    uint32_t rptr = 0, wptr = 0, status = 0, vcpu = 0, pwr = 0;
    uint32_t fault = 0, faultLo = 0, faultHi = 0;
    (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdRbRptr), &rptr);
    (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdRbWptr), &wptr);
    (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdStatus), &status);
    (void)rd(phx_vcn40::reg1(phx_vcn40::kUvdVcpuCntl), &vcpu);
    (void)rd(phx_vcn40::reg1(0x0002), &pwr);
    (void)rd(kMmhubFaultStatus, &fault);
    (void)rd(kMmhubFaultAddrLo, &faultLo);
    (void)rd(kMmhubFaultAddrHi, &faultHi);
    const uint64_t faultAddr = (static_cast<uint64_t>(faultHi) << 32) | faultLo;
    timeoutDiag_.record(seq, rptr, wptr, status, vcpu, pwr, fault, faultAddr);
    IOLog("PhxBringup: vcn: wait timeout seq=%u rptr=%u wptr=%u status=0x%08x vcpu=0x%08x pwr=0x%08x "
          "mmhub_fault=0x%08x addr=0x%08x%08x\n",
          seq, rptr, wptr, status, vcpu, pwr, fault, faultHi, faultLo);
}

phx::Status PhxBringup::VcnHw::programVmid(uint32_t vmid, uint64_t pageTableBase) {
    return programMmhubVmid(vmid, pageTableBase);
}

// ---- coherent all-MC arena --------------------------------------------------------------------------------------
// Stage 11: ONE contiguous physical pool with ZERO permanent large IODeviceMemory kernel VA mapping.
//   * Default (debug.phx_vcn_arena_source=0): the hardware-proven 58 MiB BAR0 carve-out (off 0x0C600000,
//     phys = fbPhys_ + 0x0C600000, mc = fbMcBase_ + 0x0C600000) -- zero UmaPool interaction.
//   * Opt-in (debug.phx_vcn_arena_source=1): a 128 MiB (else 64 MiB) high-UMA slice owned by kVcnUmaOwnerId.
// Either way the coherent table maps it as ONE kLocalRw span (never kSysPage), and CPU transfers (selectors 126/127)
// run off Device::lock_ via short-lived bounded <= 4 MiB kIOMapCopybackCache (WB) chunk windows over direct host
// DDR5 (fbPhys_ + off) with explicit 64B-aligned clflush + mfence/sfence and immediate unmap.
bool PhxBringup::VcnHw::initArenaRegion() {
    if (arenasInit_) return true;
    if (!coherentPt_.ready() || !arenaPoolBytes_) return false;
    for (uint32_t i = 0; i < kMaxArenas; i++) arenas_[i] = Arena{};
    nextArenaId_ = 1;
    arenasInit_ = true;
    return true;
}

const char *PhxBringup::VcnHw::arenaBackingName() const {
    const int32_t cm = __atomic_load_n(&copyMode_, __ATOMIC_ACQUIRE);
    switch (arenaBacking_) {
    case kBackingBar0Chunk:
        if (cm == 2) return "bar0-aper";
        return cm == 1 ? "bar0-wc-chunk" : "bar0-wb-chunk";
    case kBackingUmaChunk:
        return cm == 1 ? "uma-wc-chunk" : "uma-wb-chunk";
    default:
        return nullptr;
    }
}

bool PhxBringup::VcnHw::plannedArena(uint64_t *offOut, uint64_t *bytesOut) const {
    if (!d || !d->fbMcBase_ || !d->fbPhys_) return false;
    uint32_t ringDwords = ringDwords_;
    if (ringDwords < PHXN_VCN_MIN_RING_DW || ringDwords > PHXN_VCN_MAX_RING_DW ||
        (ringDwords & (ringDwords - 1u)))
        ringDwords = PHXN_VCN_DEFAULT_RING_DW;
    const uint64_t end = kVcnWindowsOff + phx_vcn40::kStackBytes + phx_vcn40::kContextBytes +
                         phx_vcn40::kFwSharedBytes + static_cast<uint64_t>(ringDwords) * 4u + kVcnFencePageBytes;
    phx::vcn::CoherentArenaCandidate cands[phx::vcn::kMaxCoherentArenaCandidates];
    const int32_t src = __atomic_load_n(&arenaSource_, __ATOMIC_ACQUIRE);
    const uint32_t n = phx::vcn::planCoherentArenaCandidates(
        src != 0, d->uma_.mode() >= 1, end, d->fbAperLen_, d->fbSize_, PHXN_VCN_MAX_MC_ARENA, cands,
        phx::vcn::kMaxCoherentArenaCandidates);
    if (n == 0) return false;
    if (offOut) *offOut = cands[0].backing == phx::vcn::CoherentArenaCandidate::BackingBar0 ? cands[0].off : 0;
    if (bytesOut) *bytesOut = cands[0].bytes;
    return true;
}

phx::Status PhxBringup::VcnHw::initCoherentIdentity() {
    if (coherentPt_.ready()) return phx::Status::Ok;
    if (!d || !d->os_ || !d->fbMcBase_ || !d->fbPhys_) return phx::Status::NotReady;
    d->vcn_.setLastStep(1);   // initCoherentIdentity enter
    uint64_t end = 0;
    if (!windows(&end)) return phx::Status::NoResources;

    bool reserved = false;
    const int32_t src = __atomic_load_n(&arenaSource_, __ATOMIC_ACQUIRE);
    // Ordered candidates: opt-in high-UMA 128 MiB -> 64 MiB, then the hardware-proven 58 MiB BAR0
    // carve-out. Legacy debug.phx_vcn_arena_source=0 selects only the BAR0 candidate. UMA slices are
    // zeroed in bounded <= 4 MiB chunks and keep NO permanent alias map.
    phx::vcn::CoherentArenaCandidate cands[phx::vcn::kMaxCoherentArenaCandidates];
    const uint32_t ncand = phx::vcn::planCoherentArenaCandidates(
        src != 0, d->uma_.mode() >= 1, end, d->fbAperLen_, d->fbSize_, PHXN_VCN_MAX_MC_ARENA, cands,
        phx::vcn::kMaxCoherentArenaCandidates);
    for (uint32_t i = 0; i < ncand && !reserved; i++) {
        if (cands[i].backing == phx::vcn::CoherentArenaCandidate::BackingUma) {
            phx::uma::HighUmaAllocator::Allocation a{};
            const phx::Status as =
                d->uma_.alloc(kVcnUmaOwnerId, cands[i].bytes, phx::vcn::kArenaAlign, &a);
            if (as == phx::Status::Ok) {
                umaAlloc_ = a;
                umaHeld_ = true;
                arenaRegionOff_ = a.vramOffset;
                arenaPoolBytes_ = a.bytes;
                arenaRegionBytes_ = a.bytes;
                arenaBacking_ = kBackingUmaChunk;
                reserved = true;
            }
        } else if (cands[i].backing == phx::vcn::CoherentArenaCandidate::BackingBar0) {
            arenaRegionOff_ = cands[i].off;
            arenaPoolBytes_ = cands[i].bytes;
            arenaRegionBytes_ = cands[i].bytes;
            arenaBacking_ = kBackingBar0Chunk;
            reserved = true;
        }
    }
    if (!reserved) {
        // Stage 1: no coherent arena candidate is available, but the shared VCN page table still exists for
        // dynamic BOs. Keep the refusal latched (coherent creates fail closed) and build the root with the fence
        // page span only; if there is no fence window there is nothing safe to map and the identity stays absent.
        arenaRefused_ = true;
        arenaRefuseWindowsEnd_ = end;
        arenaPoolBytes_ = 0;
        arenaRegionBytes_ = 0;
        arenaRegionOff_ = 0;
        if (!fenceOff_) return phx::Status::NoResources;
    } else {
        d->vcn_.setLastStep(2);   // pool physical slice reserved (no permanent VA alias)
    }

    phx::vcn::VcnVmTable::Span spans[2];
    uint32_t n = 0;
    if (reserved) {
        spans[n].va = d->fbMcBase_ + arenaRegionOff_;
        spans[n].phys = d->fbPhys_ + arenaRegionOff_;
        spans[n].bytes = arenaPoolBytes_;
        spans[n].mem = nullptr;   // kLocalRw (contiguous phys)
        n++;
    }
    if (fenceOff_) {
        spans[n].va = d->fbMcBase_ + fenceOff_;
        spans[n].bytes = kVcnFencePageBytes;
        spans[n].mem = nullptr;
        spans[n].phys = d->fbPhys_ + fenceOff_;
        n++;
    }
    if (n == 0) return phx::Status::NoResources;
    const phx::Status s = coherentPt_.build(d->os_, spans, n);
    if (s != phx::Status::Ok) {
        destroyCoherentPt();
        return s;
    }
    d->vcn_.setLastStep(3);   // shared VCN table built
    if (arenaLock_) phx_os_mutex_lock(arenaLock_);
    arenasInit_ = false;
    (void)initArenaRegion();
    if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
    IOLog("PhxBringup: vcn: coherent arena pool=0x%llx (%llu MiB, %s) va=0x%llx..0x%llx phys=0x%llx root=0x%llx tables=%u\n",
          (unsigned long long)arenaRegionOff_, (unsigned long long)(arenaPoolBytes_ >> 20),
          arenaBackingName() ? arenaBackingName() : "?",
          (unsigned long long)(d->fbMcBase_ + arenaRegionOff_),
          (unsigned long long)(d->fbMcBase_ + arenaRegionOff_ + arenaPoolBytes_),
          (unsigned long long)(d->fbPhys_ + arenaRegionOff_),
          (unsigned long long)coherentPt_.rootPhys(), coherentPt_.tableCount());
    return phx::Status::Ok;
}

void PhxBringup::VcnHw::destroyCoherentPt() {
    // Dynamic BO backings: free only non-quarantined BOs. A quarantined BO is DMA-live by contract and is never
    // returned to the pool; the pool teardown that follows resets its records without reusing those pages.
    for (uint32_t i = 0; i < kMaxGpuBos; i++) {
        VcnBo &b = gpuBos_[i];
        if (!b.used) continue;
        if (!b.quarantined) {
            if (b.highUma) {
                if (d) (void)d->uma_.free(kVcnGpuVmUmaOwnerId, b.uma.slot, b.uma.serial, 0);
            } else if (b.mem && d && d->os_) {
                phx_os_mem_free(d->os_, b.mem);
            }
        }
        b = VcnBo{};
    }
    coherentPt_.destroy();
    if (umaHeld_) {
        const phx::Status st = d ? d->uma_.free(kVcnUmaOwnerId, umaAlloc_.slot, umaAlloc_.serial, 0)
                                 : phx::Status::Ok;
        if (st == phx::Status::Ok || st == phx::Status::NotFound) {
            umaHeld_ = false;
            umaAlloc_ = phx::uma::HighUmaAllocator::Allocation{};
        }
    }
    if (arenaLock_) phx_os_mutex_lock(arenaLock_);
    arenaBacking_ = kBackingPending;
    arenaPoolBytes_ = 0;
    arenaRegionOff_ = 0;
    arenaRegionBytes_ = 0;
    arenasInit_ = false;
    arenaRefused_ = false;
    for (uint32_t i = 0; i < kMaxArenas; i++) arenas_[i] = Arena{};
    if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
}

PhxBringup::VcnHw::Arena *PhxBringup::VcnHw::findArena(uint32_t id) {
    if (!id) return nullptr;
    for (uint32_t i = 0; i < kMaxArenas; i++)
        if (arenas_[i].used && arenas_[i].id == id) return &arenas_[i];
    return nullptr;
}

phx::Status PhxBringup::VcnHw::arenaAlloc(uint64_t bytes, uint32_t *idOut, uint64_t *mcBaseOut,
                                          uint64_t *bytesOut) {
    if (!idOut || !mcBaseOut || !bytesOut || bytes == 0 || bytes > PHXN_VCN_MAX_MC_ARENA)
        return phx::Status::BadArgument;
    if (arenaLock_) phx_os_mutex_lock(arenaLock_);
    if (!initArenaRegion() || !coherentPt_.ready() || !arenaPoolBytes_) {
        if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
        return phx::Status::NoResources;
    }
    const uint64_t need = (bytes + 4095ull) & ~4095ull;
    if (need > arenaPoolBytes_) {
        if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
        return phx::Status::NoResources;
    }
    struct Range { uint64_t off, end; };
    Range used[kMaxArenas];
    uint32_t n = 0;
    for (uint32_t i = 0; i < kMaxArenas; i++)
        if (arenas_[i].used) used[n++] = Range{arenas_[i].poolOff, arenas_[i].poolOff + arenas_[i].bytes};
    for (uint32_t i = 1; i < n; i++) {
        const Range r = used[i];
        uint32_t j = i;
        while (j > 0 && used[j - 1].off > r.off) { used[j] = used[j - 1]; j--; }
        used[j] = r;
    }
    uint64_t cursor = 0;
    const uint64_t poolEnd = arenaPoolBytes_;
    for (uint32_t i = 0; i < n; i++) {
        if (used[i].off >= cursor && cursor + need <= used[i].off) break;
        if (used[i].end > cursor) cursor = used[i].end;
    }
    if (cursor > poolEnd || need > poolEnd - cursor) {
        if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
        return phx::Status::NoResources;
    }
    Arena *slot = nullptr;
    for (uint32_t i = 0; i < kMaxArenas; i++)
        if (!arenas_[i].used) { slot = &arenas_[i]; break; }
    if (!slot) {
        if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
        return phx::Status::NoResources;
    }
    const uint32_t id = nextArenaId_++;
    if (nextArenaId_ == 0) nextArenaId_ = 1;
    *slot = Arena{};
    slot->used = true;
    slot->id = id;
    slot->poolOff = cursor;
    slot->bytes = need;
    *idOut = id;
    *mcBaseOut = d->fbMcBase_ + arenaRegionOff_ + cursor;
    *bytesOut = need;
    if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
    return phx::Status::Ok;
}

phx::Status PhxBringup::VcnHw::arenaFree(uint32_t id) {
    if (arenaLock_) phx_os_mutex_lock(arenaLock_);
    Arena *a = findArena(id);
    if (a) *a = Arena{};
    if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
    return phx::Status::Ok;
}

// The one copy path (selectors 126 and 127), called with NO locks held (Device::copyPins pins the arena).
// Maps at most 4 MiB of physical host DRAM (fbPhys_ + arenaRegionOff_ + rel) per iteration using a short-lived
// PHX_OS_MEM_WB_ALIAS (kIOMapCopybackCache) or WC_ALIAS window, performs explicit 64B-aligned cache maintenance
// (upload: WB_INV after write; readback: FLUSH_LINE before and after read so zero CPU cache lines linger over
// non-snooped VRAM), and immediately unmaps the window.
phx::Status PhxBringup::VcnHw::arenaCopySys(const Arena &a, uint64_t offset, void *buf, uint32_t bytes,
                                            bool toArena) {
    if (!buf || !d || !d->os_ || !d->fbPhys_ || bytes == 0) return phx::Status::BadArgument;
    if (offset > a.bytes || bytes > a.bytes - offset) return phx::Status::BadArgument;
    const uint64_t rel = a.poolOff + offset;
    if (rel < a.poolOff || rel > arenaPoolBytes_ || bytes > arenaPoolBytes_ - rel)
        return phx::Status::BadArgument;
    uint8_t *const p = static_cast<uint8_t *>(buf);
    const int32_t cm = __atomic_load_n(&copyMode_, __ATOMIC_ACQUIRE);
    const uint64_t t0 = phx_os_time_ns(d->os_);

    if (cm == 2 && arenaBacking_ == kBackingBar0Chunk && d->aperture_.fb &&
        arenaRegionOff_ + rel + bytes <= d->fbAperLen_) {
        uint8_t *const aper = d->aperture_.fb + arenaRegionOff_ + rel;
        if (toArena) {
            memcpy(aper, p, bytes);
            __asm__ __volatile__("sfence" ::: "memory");
        } else {
            __asm__ __volatile__("mfence" ::: "memory");
            memcpy(p, aper, bytes);
        }
    } else {
        static constexpr uint64_t kCopyChunkBytes = 4ull << 20;
        const int kind = (cm == 1) ? PHX_OS_MEM_WC_ALIAS : PHX_OS_MEM_WB_ALIAS;
        const uint64_t basePhys = d->fbPhys_ + arenaRegionOff_ + rel;
        uint32_t done = 0;
        while (done < bytes) {
            const uint64_t curPhys = basePhys + done;
            const uint64_t pagePhys = curPhys & ~4095ull;
            const uint64_t headOff = curPhys - pagePhys;
            uint32_t n = bytes - done;
            if (headOff + n > kCopyChunkBytes) n = static_cast<uint32_t>(kCopyChunkBytes - headOff);
            const uint64_t mapLen = ((headOff + n) + 4095ull) & ~4095ull;

            phx_os_mem *win = nullptr;
            struct phx_os_mem_info info;
            if (phx_os_mem_alloc(d->os_, kind, mapLen, pagePhys, &win) != 0 || !win)
                return phx::Status::NoMemory;
            if (phx_os_mem_info(d->os_, win, 0, &info) != 0 || !info.kva) {
                phx_os_mem_free(d->os_, win);
                return phx::Status::NoMemory;
            }
            uint8_t *const kva = static_cast<uint8_t *>(info.kva);
            const uint64_t flushStart = headOff & ~63ull;
            const uint64_t flushEnd = ((headOff + n) + 63ull) & ~63ull;
            const uint64_t flushLen = flushEnd - flushStart;
            if (toArena) {
                memcpy(kva + headOff, p + done, n);
                phx_os_cache_maint(d->os_, PHX_OS_CACHE_WB_INV, kva + flushStart, flushLen);
            } else {
                phx_os_cache_maint(d->os_, PHX_OS_CACHE_FLUSH_LINE, kva + flushStart, flushLen);
                memcpy(p + done, kva + headOff, n);
                phx_os_cache_maint(d->os_, PHX_OS_CACHE_FLUSH_LINE, kva + flushStart, flushLen);
            }
            phx_os_mem_free(d->os_, win);
            done += n;
        }
    }

    const uint64_t dt = phx_os_time_ns(d->os_) - t0;
    const uint32_t us = dt / 1000ull > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(dt / 1000ull);
    uint32_t prev = __atomic_load_n(&maxCopyUs_, __ATOMIC_RELAXED);
    while (us > prev &&
           !__atomic_compare_exchange_n(&maxCopyUs_, &prev, us, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    return phx::Status::Ok;
}

phx::Status PhxBringup::VcnHw::arenaCopy(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toArena) {
    if (!buf || bytes == 0 || (offset & 3ull)) return phx::Status::BadArgument;
    Arena snap{};
    bool found = false;
    if (arenaLock_) phx_os_mutex_lock(arenaLock_);
    if (Arena *a = findArena(id)) { snap = *a; found = true; }
    if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
    if (!found) return phx::Status::NotFound;
    return arenaCopySys(snap, offset, buf, bytes, toArena);
}

phx::Status PhxBringup::VcnHw::arenaCopyBulk(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toArena) {
    if (!buf || bytes == 0 || (offset & 3ull)) return phx::Status::BadArgument;
    Arena snap{};
    bool found = false;
    if (arenaLock_) phx_os_mutex_lock(arenaLock_);
    if (Arena *a = findArena(id)) { snap = *a; found = true; }
    if (arenaLock_) phx_os_mutex_unlock(arenaLock_);
    if (!found) return phx::Status::NotFound;
    return arenaCopySys(snap, offset, buf, bytes, toArena);
}

bool PhxBringup::VcnHw::vcnVmGateBegin() {
    if (!gpuVmGateLock_) return false;
    static const uintptr_t kGateEvent = 0x564D4731u;   // 'VMG1'
    phx_os_mutex_lock(gpuVmGateLock_);
    while (__atomic_load_n(&gpuVmBusy_, __ATOMIC_ACQUIRE) != 0) {
        (void)phx_os_mutex_sleep(gpuVmGateLock_, reinterpret_cast<void *>(kGateEvent), 0);
    }
    __atomic_store_n(&gpuVmBusy_, 1, __ATOMIC_RELEASE);
    phx_os_mutex_unlock(gpuVmGateLock_);
    return true;
}

void PhxBringup::VcnHw::vcnVmGateEnd() {
    if (!gpuVmGateLock_) return;
    static const uintptr_t kGateEvent = 0x564D4731u;
    phx_os_mutex_lock(gpuVmGateLock_);
    __atomic_store_n(&gpuVmBusy_, 0, __ATOMIC_RELEASE);
    (void)phx_os_mutex_wake(gpuVmGateLock_, reinterpret_cast<void *>(kGateEvent));
    phx_os_mutex_unlock(gpuVmGateLock_);
}

PhxBringup::VcnHw::VcnBo *PhxBringup::VcnHw::findGpuBo(uint32_t id) {
    if (!id) return nullptr;
    for (uint32_t i = 0; i < kMaxGpuBos; i++)
        if (gpuBos_[i].used && gpuBos_[i].id == id) return &gpuBos_[i];
    return nullptr;
}

const PhxBringup::VcnHw::VcnBo *PhxBringup::VcnHw::findGpuBo(uint32_t id) const {
    if (!id) return nullptr;
    for (uint32_t i = 0; i < kMaxGpuBos; i++)
        if (gpuBos_[i].used && gpuBos_[i].id == id) return &gpuBos_[i];
    return nullptr;
}

uint64_t PhxBringup::VcnHw::gpuVmPoolBytes() const {
    if (!d) return 0;
    if (d->uma_.mode() < 1) return 0;
    return d->uma_.freeBytes();
}

// Stage 3C-2 Option 1 dynamic VCN GPUVM BO backing + shared-table mapping. Runs with NO Device lock held;
// the gate only serializes table mutations (no phx_os_mutex is held over any blocking op). High-UMA is the
// ONLY admitted backing: each BO gets its own real, disjoint, 4 KiB-aligned FB MC address (`va = a.mcBase =
// fbMcBase_ + a.vramOffset`) and is mapped into the shared 4-level page table via `mapLocal(va, a.physBase,
// bytes)`. Non-high-UMA / `PHXN_VCN_BO_F_NO_HIGH_UMA` requests fail closed with Status::NoMemory so we never
// emit an untranslated VA outside the FB MC aperture while UEFI leaves MMHUB SYSTEM_ACCESS_MODE=0.
phx::Status PhxBringup::VcnHw::gpuVmMap(uint32_t id, uint64_t bytes, uint64_t align, uint32_t flags,
                                         uint64_t *vaOut, uint64_t *bytesOut) {
    if (!d || !vaOut || !bytesOut || !id || bytes == 0 || (bytes & 4095ull) || bytes > PHXN_VCN_MAX_BO_BYTES)
        return phx::Status::BadArgument;
    if (flags & ~(PHXN_VCN_BO_F_EXEC | PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE | PHXN_VCN_BO_F_NO_HIGH_UMA))
        return phx::Status::BadArgument;
    if (align == 0) align = 4096ull;
    if (align < 4096ull || align > (2ull << 20) || (align & (align - 1ull)) != 0)
        return phx::Status::BadArgument;
    *vaOut = 0;
    *bytesOut = 0;
    if (!coherentPt_.ready()) return phx::Status::NotReady;
    if (!vcnVmGateBegin()) return phx::Status::Busy;
    if (findGpuBo(id)) {
        vcnVmGateEnd();
        return phx::Status::BadArgument;
    }
    VcnBo *slot = nullptr;
    for (uint32_t i = 0; i < kMaxGpuBos; i++)
        if (!gpuBos_[i].used) { slot = &gpuBos_[i]; break; }
    if (!slot) {
        vcnVmGateEnd();
        return phx::Status::NoResources;
    }

    // Fail closed if non-high-UMA / SYS_PAGES fallback was requested or the high-UMA pool is unavailable:
    // never emit an untranslated VA outside the hardware-proven FB MC aperture.
    if ((flags & PHXN_VCN_BO_F_NO_HIGH_UMA) || d->uma_.mode() < 1) {
        vcnVmGateEnd();
        return phx::Status::NoMemory;
    }
    phx::uma::HighUmaAllocator::Allocation a{};
    if (d->uma_.alloc(kVcnGpuVmUmaOwnerId, bytes, align, &a) != phx::Status::Ok ||
        a.bytes < bytes || a.physBase == 0 || a.mcBase == 0) {
        vcnVmGateEnd();
        return phx::Status::NoMemory;
    }
    uint64_t va = 0;
    phx::Status st = phx::vcn::resolveHighUmaMcIdentityVa(
        d->fbMcBase_, d->fbSize_, a.vramOffset, a.mcBase, bytes, align, &va);
    if (st == phx::Status::Ok) {
        st = coherentPt_.mapLocal(va, a.physBase, bytes);
    }
    if (st != phx::Status::Ok) {
        (void)d->uma_.free(kVcnGpuVmUmaOwnerId, a.slot, a.serial, 0);
        vcnVmGateEnd();
        return st;
    }
    *slot = VcnBo{};
    slot->used = true;
    slot->id = id;
    slot->va = va;
    slot->bytes = bytes;
    slot->highUma = true;
    slot->uma = a;
    *vaOut = va;
    *bytesOut = bytes;
    vcnVmGateEnd();
    return phx::Status::Ok;
}

phx::Status PhxBringup::VcnHw::gpuVmUnmapPt(uint32_t id) {
    if (!id) return phx::Status::BadArgument;
    if (!coherentPt_.ready()) return phx::Status::NotReady;
    if (!vcnVmGateBegin()) return phx::Status::Busy;
    VcnBo *b = findGpuBo(id);
    if (!b) {
        vcnVmGateEnd();
        return phx::Status::NotFound;
    }
    if (b->quarantined) {   // DMA-live quarantine: never touch the mapping or the backing
        vcnVmGateEnd();
        return phx::Status::Ok;
    }
    const phx::Status s = coherentPt_.unmap(b->va, b->bytes);
    vcnVmGateEnd();
    return s;
}

phx::Status PhxBringup::VcnHw::gpuVmFreeBacking(uint32_t id, bool quarantine) {
    if (!id) return phx::Status::BadArgument;
    if (!vcnVmGateBegin()) return phx::Status::Busy;
    VcnBo *b = findGpuBo(id);
    if (!b) {
        vcnVmGateEnd();
        return phx::Status::NotFound;
    }
    if (quarantine) {
        // Keep PTE and backing; the BO is DMA-live and must never be reused or freed.
        b->quarantined = true;
        vcnVmGateEnd();
        return phx::Status::Ok;
    }
    if (b->quarantined) {
        vcnVmGateEnd();
        return phx::Status::Ok;
    }
    const bool highUma = b->highUma;
    const phx::uma::HighUmaAllocator::Allocation a = b->uma;
    phx_os_mem *mem = b->mem;
    *b = VcnBo{};
    phx::Status st = phx::Status::Ok;
    if (highUma) {
        if (d) st = d->uma_.free(kVcnGpuVmUmaOwnerId, a.slot, a.serial, 0);
    } else if (mem && d && d->os_) {
        phx_os_mem_free(d->os_, mem);
    }
    vcnVmGateEnd();
    return st;
}

// Same bounded <=4 MiB WB/WC alias copy as arenaCopySys, for a high-UMA BO's absolute physical base. No BAR0
// aperture shortcut: dynamic BO backings are high-UMA carve-out ranges (or SYS_PAGES handled by the caller).
phx::Status PhxBringup::VcnHw::physCopyRange(uint64_t physBase, uint64_t offset, void *buf, uint32_t bytes,
                                             bool toBuffer) {
    if (!buf || !d || !d->os_ || bytes == 0 || (physBase & 4095ull)) return phx::Status::BadArgument;
    const int32_t cm = __atomic_load_n(&copyMode_, __ATOMIC_ACQUIRE);
    static constexpr uint64_t kCopyChunkBytes = 4ull << 20;
    const int kind = (cm == 1) ? PHX_OS_MEM_WC_ALIAS : PHX_OS_MEM_WB_ALIAS;
    uint8_t *const p = static_cast<uint8_t *>(buf);
    const uint64_t basePhys = physBase + offset;
    uint32_t done = 0;
    while (done < bytes) {
        const uint64_t curPhys = basePhys + done;
        const uint64_t pagePhys = curPhys & ~4095ull;
        const uint64_t headOff = curPhys - pagePhys;
        uint32_t n = bytes - done;
        if (headOff + n > kCopyChunkBytes) n = static_cast<uint32_t>(kCopyChunkBytes - headOff);
        const uint64_t mapLen = ((headOff + n) + 4095ull) & ~4095ull;
        phx_os_mem *win = nullptr;
        struct phx_os_mem_info info;
        if (phx_os_mem_alloc(d->os_, kind, mapLen, pagePhys, &win) != 0 || !win) return phx::Status::NoMemory;
        if (phx_os_mem_info(d->os_, win, 0, &info) != 0 || !info.kva) {
            phx_os_mem_free(d->os_, win);
            return phx::Status::NoMemory;
        }
        uint8_t *const kva = static_cast<uint8_t *>(info.kva);
        const uint64_t flushStart = headOff & ~63ull;
        const uint64_t flushEnd = ((headOff + n) + 63ull) & ~63ull;
        const uint64_t flushLen = flushEnd - flushStart;
        if (toBuffer) {
            memcpy(kva + headOff, p + done, n);
            phx_os_cache_maint(d->os_, PHX_OS_CACHE_WB_INV, kva + flushStart, flushLen);
        } else {
            phx_os_cache_maint(d->os_, PHX_OS_CACHE_FLUSH_LINE, kva + flushStart, flushLen);
            memcpy(p + done, kva + headOff, n);
            phx_os_cache_maint(d->os_, PHX_OS_CACHE_FLUSH_LINE, kva + flushStart, flushLen);
        }
        phx_os_mem_free(d->os_, win);
        done += n;
    }
    return phx::Status::Ok;
}

phx::Status PhxBringup::VcnHw::gpuVmCopy(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toVm) {
    if (!d || !buf || bytes == 0 || (offset & 3ull)) return phx::Status::BadArgument;
    if (!vcnVmGateBegin()) return phx::Status::Busy;
    VcnBo *b = findGpuBo(id);
    if (!b) {
        vcnVmGateEnd();
        return phx::Status::NotFound;
    }
    if (offset > b->bytes || bytes > b->bytes - offset) {
        vcnVmGateEnd();
        return phx::Status::BadArgument;
    }
    phx::Status st = phx::Status::Ok;
    if (b->highUma) {
        st = physCopyRange(b->uma.physBase, offset, buf, bytes, toVm);
    } else if (b->mem && d->os_) {
        struct phx_os_mem_info info;
        if (phx_os_mem_info(d->os_, b->mem, 0, &info) != 0 || !info.kva) {
            st = phx::Status::NotReady;
        } else {
            uint8_t *const kva = static_cast<uint8_t *>(info.kva) + offset;
            if (toVm) {
                memcpy(kva, buf, bytes);
                (void)phx_os_cache_maint(d->os_, PHX_OS_CACHE_FLUSH_LINE, kva, bytes);
            } else {
                (void)phx_os_cache_maint(d->os_, PHX_OS_CACHE_FLUSH_LINE, kva, bytes);
                memcpy(buf, kva, bytes);
            }
        }
    } else {
        st = phx::Status::NotReady;
    }
    vcnVmGateEnd();
    return st;
}

// MMHUB ENG0 context invalidation for the active VCN VMIDs. Only the per-VMID ENG0 semaphore/request/ack
// registers are touched (never MMHUB globals, never ENG16). Called with the Device lock held; each poll step is
// 100 us, within the OS under-lock delay cap, and serializes with Device::programVmid.
phx::Status PhxBringup::VcnHw::gpuVmInvalidate(uint32_t vmidMask) {
    using namespace phx::vcn;
    if (!d) return phx::Status::NotReady;
    if (!vmidMask) return phx::Status::Ok;
    for (uint32_t bit = 0; bit < (kClientVmidLast - kClientVmidFirst + 1); bit++) {
        if (!(vmidMask & (1u << bit))) continue;
        const uint32_t vmid = kClientVmidFirst + bit;
        if (!wr(kMmhubInvEng0Sem, 1)) return phx::Status::NotReady;
        if (!wr(kMmhubInvEng0Req, kMmhubInvReqBase | (1u << vmid))) return phx::Status::NotReady;
        uint32_t last = 0;
        if (!pollReg(kMmhubInvEng0Ack, 1u << vmid, 1u << vmid, 100000u, &last)) return phx::Status::Timeout;
        if (!wr(kMmhubInvEng0Sem, 0)) return phx::Status::NotReady;
    }
    return phx::Status::Ok;
}

uint32_t PhxBringup::VcnHw::fenceValue() {
    if (!d || !d->aperture_.fb || !fenceOff_ || !up_) return 0;
    const volatile uint32_t *p = reinterpret_cast<const volatile uint32_t *>(d->aperture_.fb + fenceOff_);
    __asm__ __volatile__("" ::: "memory");
    return *p;
}

// ---- newUserClient -----------------------------------------------------------------------------------------------
IOReturn PhxBringup::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
    // The sysctls go up with the first client, from user space, exactly as the live kext does: a boot-collection
    // kext starts before BSD, where the debug node may not exist yet.
    registerSysctlsOnce();
    if (type != PHXN_UC_TYPE) return kIOReturnBadArgument;
    IOAccelPhxNativeClient *client = OSTypeAlloc(IOAccelPhxNativeClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type) || !client->attach(this)) {
        client->release();
        return kIOReturnNoMemory;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnExclusiveAccess;
    }
    *handler = client;
    return kIOReturnSuccess;
}

// ---- Item 265 P1: additive hang / reset / device-lost telemetry sysctls -----------------------------------------
// Three small tables (each far below the 1024-byte kernel stack frame cap) registered outside the pinned 71-row
// live table. All read-only: they mirror the scheduler's retained first-fault snapshot, the soft-reset liveness
// counters and the latched device-lost state. The matching unified-log lines are emitted once by
// refreshHangTelemetry() through phx_os_log (mirrored to os_log by backend_iokit.cpp).
void PhxBringup::registerHangTelemetrySysctls() {
    {
        struct phx_os_sysctl_def d[12];
        memset(d, 0, sizeof(d));
        d[0]  = {"phx_hang_last_reason", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastReason_),
                 "First-fault reason (0 none,1 stage1,2 stage2,3 stage3,4 wait,5 reset,6 retry cap,7 device lost)",
                 PHX_OS_SYSCTL_RD};
        d[1]  = {"phx_hang_last_stage", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastStage_),
                 "Watchdog stage at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[2]  = {"phx_hang_last_queue", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastQueue_),
                 "Queue of the first fault (0 compute, 1 gfx, -1 unknown)", PHX_OS_SYSCTL_RD};
        d[3]  = {"phx_hang_last_generation", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastGeneration_),
                 "Scheduler generation at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[4]  = {"phx_hang_last_vmid", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastVmid_),
                 "Hardware VMID of the oldest unfinished submission", PHX_OS_SYSCTL_RD};
        d[5]  = {"phx_hang_last_pid", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastPid_),
                 "Submitting process pid of the first fault", PHX_OS_SYSCTL_RD};
        d[6]  = {"phx_hang_last_ctx", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastCtx_),
                 "GPUVM context handle of the offending submission", PHX_OS_SYSCTL_RD};
        d[7]  = {"phx_hang_last_ib_dw", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastIbDw_),
                 "First IB length in dwords of the offending submission", PHX_OS_SYSCTL_RD};
        d[8]  = {"phx_hang_last_wptr", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastWptr_),
                 "Queue ring wptr at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[9]  = {"phx_hang_last_rptr", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastRptr_),
                 "Queue done-end (last retired ring end, rptr) at capture", PHX_OS_SYSCTL_RD};
        d[10] = {"phx_hang_last_seq", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&hangLastSeq_),
                 "Oldest unfinished sequence at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[11] = {"phx_hang_last_fence", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&hangLastFence_),
                 "Queue fence read at the first-fault capture", PHX_OS_SYSCTL_RD};
        const int r = phx_os_sysctl_register(os_, d, 12);
        if (r != 0) { phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: hang telemetry sysctls (1) register failed (%d)", r); return; }
    }
    {
        struct phx_os_sysctl_def d[12];
        memset(d, 0, sizeof(d));
        d[0]  = {"phx_hang_last_ib_va", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&hangLastIbVa_),
                 "First IB GPU virtual address of the offending submission", PHX_OS_SYSCTL_RD};
        d[1]  = {"phx_hang_last_vm_fault_addr", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&hangLastVmFaultAddr_),
                 "GCVM_L2_PROTECTION_FAULT_ADDR at capture (hi<<32 | lo)", PHX_OS_SYSCTL_RD};
        d[2]  = {"phx_hang_last_grbm_status", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&hangLastGrbmStatus_),
                 "GRBM_STATUS (0x2004) at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[3]  = {"phx_hang_last_grbm_status2", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&hangLastGrbmStatus2_),
                 "GRBM_STATUS2 (0x2002) at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[4]  = {"phx_hang_last_cp_stat", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&hangLastCpStat_),
                 "CP_STAT (0x21A0) at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[5]  = {"phx_hang_last_rlc_stat", PHX_OS_SYSCTL_TYPE_QUAD, const_cast<int64_t *>(&hangLastRlcStat_),
                 "RLC_STAT (0xEC04) at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[6]  = {"phx_hang_last_vm_fault_status", PHX_OS_SYSCTL_TYPE_QUAD,
                 const_cast<int64_t *>(&hangLastVmFaultStatus_),
                 "GCVM_L2_PROTECTION_FAULT_STATUS (0x2828) at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[7]  = {"phx_hang_last_later_events", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastLaterEvents_),
                 "Later fault events after the retained snapshot", PHX_OS_SYSCTL_RD};
        d[8]  = {"phx_hang_last_resets", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&hangLastResets_),
                 "Queue soft-reset count at the first-fault capture", PHX_OS_SYSCTL_RD};
        d[9]  = {"phx_soft_reset_attempts", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetAttemptsSys_),
                 "Soft resets that reached the hardware callback", PHX_OS_SYSCTL_RD};
        d[10] = {"phx_soft_reset_probe_ok", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetProbeOkSys_),
                 "Restarted rings that retired the liveness probe", PHX_OS_SYSCTL_RD};
        d[11] = {"phx_soft_reset_probe_fail", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetProbeFailSys_),
                 "Restarted rings that did not retire the liveness probe", PHX_OS_SYSCTL_RD};
        const int r = phx_os_sysctl_register(os_, d, 12);
        if (r != 0) { phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: hang telemetry sysctls (2) register failed (%d)", r); return; }
    }
    {
        struct phx_os_sysctl_def d[9];
        memset(d, 0, sizeof(d));
        d[0] = {"phx_soft_reset_fail", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetFailSys_),
                "Soft resets whose hardware callback failed", PHX_OS_SYSCTL_RD};
        d[1] = {"phx_soft_reset_last_ms", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetLastMsSys_),
                "Duration of the last liveness probe, milliseconds", PHX_OS_SYSCTL_RD};
        d[2] = {"phx_soft_reset_last_status", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetLastStatusSys_),
                "Raw status of the last hardware reset callback (phx::Status)", PHX_OS_SYSCTL_RD};
        d[3] = {"phx_soft_reset_mes_ok", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetMesOkSys_),
                "Last GFX11 reset: MES legacy-queue reset accepted (0/1)", PHX_OS_SYSCTL_RD};
        d[4] = {"phx_soft_reset_grbm_used", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetGrbmUsedSys_),
                "Last GFX11 reset: GRBM CP+GFX soft reset used (0/1)", PHX_OS_SYSCTL_RD};
        d[5] = {"phx_soft_reset_tlb_fail", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetTlbFailSys_),
                "Last GFX11 reset: VMID TLB invalidation acks that timed out", PHX_OS_SYSCTL_RD};
        d[6] = {"phx_soft_reset_retry_cap", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&softResetRetryCapSys_),
                "Resets that hit the retry cap and latched device lost", PHX_OS_SYSCTL_RD};
        d[7] = {"phx_device_lost", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&deviceLostSys_),
                "Device-lost latch (1: reset failed / probe failed / retry cap; no more resets or submits)",
                PHX_OS_SYSCTL_RD};
        d[8] = {"phx_device_lost_reason", PHX_OS_SYSCTL_TYPE_INT, const_cast<int32_t *>(&deviceLostReasonSys_),
                "Device-lost reason (0 none,1 reset callback failed,2 probe timeout,3 reset retry cap)",
                PHX_OS_SYSCTL_RD};
        const int r = phx_os_sysctl_register(os_, d, 9);
        if (r != 0) phx_os_log(os_, PHX_OS_LOG_ERROR, "v2: hang telemetry sysctls (3) register failed (%d)", r);
    }
}

// ---- Item 265: mirror the scheduler's retained first fault, reset liveness and device-lost latch ----------------
// Runs on the watchdog timer / PM tick / right after a soft reset (no mutex held): the fault snapshot is fetched
// under gpuLock ONCE (it is immutable once captured) and every field is copied into the stable sysctl cells; the
// complete attribution is also written to the unified log through phx_os_log (os_log mirror in backend_iokit.cpp).
void PhxBringup::refreshHangTelemetry() {
    if (!os_) return;
    softResetAttemptsSys_ = static_cast<int32_t>(__atomic_load_n(&sched_.resetAttempts, __ATOMIC_RELAXED));
    softResetProbeOkSys_ = static_cast<int32_t>(__atomic_load_n(&sched_.probePasses, __ATOMIC_RELAXED));
    softResetProbeFailSys_ = static_cast<int32_t>(__atomic_load_n(&sched_.probeFailures, __ATOMIC_RELAXED));
    softResetFailSys_ = static_cast<int32_t>(__atomic_load_n(&sched_.resetFailures, __ATOMIC_RELAXED));
    softResetLastMsSys_ = static_cast<int32_t>(__atomic_load_n(&sched_.lastProbeMs, __ATOMIC_RELAXED));
    softResetLastStatusSys_ = static_cast<int32_t>(__atomic_load_n(&sched_.lastResetHwStatus, __ATOMIC_RELAXED));
    softResetRetryCapSys_ = static_cast<int32_t>(__atomic_load_n(&sched_.resetRetryCapHits, __ATOMIC_RELAXED));
    deviceLostSys_ = sched_.deviceLostLatch() ? 1 : 0;
    deviceLostReasonSys_ = static_cast<int32_t>(sched_.deviceLostWhy());
    if (!__atomic_load_n(&hangSnapDone_, __ATOMIC_ACQUIRE) && sched_.faultValid()) {
        phx::sched::Fault f{};
        if (sched_.faultSnapshot(&f) && OSCompareAndSwap(0, 1, &hangSnapDone_)) {
            hangLastReason_ = static_cast<int32_t>(f.reason);
            hangLastStage_ = static_cast<int32_t>(f.stage);
            hangLastQueue_ = f.queue == 0xFFFFFFFFu ? -1 : static_cast<int32_t>(f.queue);
            hangLastGeneration_ = static_cast<int32_t>(f.generation);
            hangLastVmid_ = static_cast<int32_t>(f.vmid);
            hangLastPid_ = f.pid;
            hangLastCtx_ = static_cast<int32_t>(f.ctx);
            hangLastIbDw_ = static_cast<int32_t>(f.ibDw);
            hangLastWptr_ = static_cast<int32_t>(f.wptr);
            hangLastRptr_ = static_cast<int32_t>(f.doneEnd);
            hangLastLaterEvents_ = static_cast<int32_t>(f.laterEvents);
            hangLastResets_ = static_cast<int32_t>(f.resets);
            hangLastSeq_ = static_cast<int64_t>(f.seq);
            hangLastFence_ = static_cast<int64_t>(f.fence);
            hangLastIbVa_ = static_cast<int64_t>(f.ibVa);
            hangLastVmFaultAddr_ = static_cast<int64_t>(f.vmFaultAddr);
            hangLastGrbmStatus_ = static_cast<int64_t>(f.grbmStatus);
            hangLastGrbmStatus2_ = static_cast<int64_t>(f.grbmStatus2);
            hangLastCpStat_ = static_cast<int64_t>(f.cpStat);
            hangLastRlcStat_ = static_cast<int64_t>(f.rlcStat);
            hangLastVmFaultStatus_ = static_cast<int64_t>(f.vmFaultStatus);
            phx_os_log(os_, PHX_OS_LOG_ERROR,
                       "phxf r=%u st=%u q=%d gen=%u seq=%llu fence=%llu vmid=%u pid=%d ctx=%u name=%s",
                       static_cast<unsigned>(f.reason), static_cast<unsigned>(f.stage), hangLastQueue_,
                       static_cast<unsigned>(f.generation), static_cast<unsigned long long>(f.seq),
                       static_cast<unsigned long long>(f.fence), static_cast<unsigned>(f.vmid), f.pid,
                       static_cast<unsigned>(f.ctx), f.name[0] ? f.name : "?");
            phx_os_log(os_, PHX_OS_LOG_ERROR,
                       "phxr ib=0x%llx/%udw wptr=%u rptr=%u grbm=0x%x/%x cps=0x%x rlcs=0x%x vmf=0x%x@0x%llx",
                       static_cast<unsigned long long>(f.ibVa), static_cast<unsigned>(f.ibDw),
                       static_cast<unsigned>(f.wptr), static_cast<unsigned>(f.doneEnd),
                       static_cast<unsigned>(f.grbmStatus), static_cast<unsigned>(f.grbmStatus2),
                       static_cast<unsigned>(f.cpStat), static_cast<unsigned>(f.rlcStat),
                       static_cast<unsigned>(f.vmFaultStatus), static_cast<unsigned long long>(f.vmFaultAddr));
        }
    }
    if (deviceLostSys_ && !__atomic_load_n(&deviceLostLogged_, __ATOMIC_ACQUIRE) &&
        OSCompareAndSwap(0, 1, &deviceLostLogged_)) {
        phx_os_log(os_, PHX_OS_LOG_ERROR,
                   "phx device lost latched: reason=%d attempts=%d probe_ok=%d probe_fail=%d reset_fail=%d retry_cap=%d",
                   deviceLostReasonSys_, softResetAttemptsSys_, softResetProbeOkSys_, softResetProbeFailSys_,
                   softResetFailSys_, softResetRetryCapSys_);
    }
}
