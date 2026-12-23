// SPDX-License-Identifier: MIT
// PhxV2Tables.h — the v2 shell's DATA tables, kept pure so gate G2 can check them without IOKit.
//
// The shell is the one place that talks to IOKit; but the things that must match the live 4A5DC6E3 -- the sysctl
// names/types/defaults, the IORegistry property names, the selector numbers, the ABI sizes -- are not IOKit. They
// are tables, and a table that is only checked by a human reading a diff is a table that drifts. So they live here,
// as plain C++17 (stdint only, plus the ABI header), and test_v2_abi_parity.cpp (G2) compiles this header in user
// space and asserts every entry.
//
// Nothing in this file includes IOKit: it is included by the shell AND by the test.
#pragma once

#include <stdint.h>

#include "../PhxNativeABI.h"
#include "../PhxTelemetry.h"
#include "../core/phx_err.h"

namespace phx {
namespace v2 {

// ---- identity ------------------------------------------------------------------------------------------------------
// phx-build / phx-stage are what the live stack's scripts and ioreg checks read. v2 is stage "V2" and MUST stay
// build 36: phx_v2_startup.py and phx-m2-rearm admit only builds 34 and 36 (expected_build = 36) and refuse v2
// identity otherwise ("identity-refused"), leaving GPU acceleration safely unarmed. Do NOT bump this past 36.
static constexpr uint32_t kKextBuild = 36;
static constexpr const char *kStage = "V2";
static constexpr uint32_t kAbiVersion = PHXN_ABI_VERSION;
static constexpr uint32_t kAbiMinor = PHXN_ABI_MINOR;

// ---- per-client BO pools of the v2 shell (Item 265 P2) ------------------------------------------------------------
// The live build34 budget module (#17, tools/upstream34_layout/apu_mem_budgets.py) sizes a client 1 GiB
// CPU-visible VRAM / 3 GiB wired high / 2 GiB GTT / 512 MiB max BO. The core's legacy Budgets{} defaults (256 MiB
// visible) silently spilled a sub-1 MiB opaque colour image to system memory once that pool filled (2026-12-23
// 13:02: colour image SPILLED to system memory (RM refused it) with 2250 MB free). The shell passes these proven
// #17 sizes to every client BoTable; the core defaults stay untouched for the pinned-parity gate.
static constexpr uint64_t kClientVisTotal      = 1024ull << 20;
static constexpr uint64_t kClientHiTotal       = 3072ull << 20;
static constexpr uint64_t kClientGttCap        = 2048ull << 20;
static constexpr uint64_t kClientUmaFullGttCap = 2048ull << 20;
static constexpr uint64_t kClientGttMaxBo      = 512ull << 20;
static constexpr uint64_t kClientHostCap       = 4096ull << 20;
static constexpr uint64_t kClientHostMaxBo     = 1024ull << 20;

// ---- IOReturn mapping (the ONE place a phx::Status becomes an IOReturn) -------------------------------------------
// Values are the documented IOKit constants (IOKit/IOReturn.h: iokit_common_err(n) = 0xe0000000 | n). The shell
// static_asserts each one against the SDK's kIOReturn* so a wrong constant cannot ship.
static constexpr int32_t kIorSuccess      = 0;
static constexpr int32_t kIorError        = static_cast<int32_t>(0xE00002BCu);
static constexpr int32_t kIorNoMemory     = static_cast<int32_t>(0xE00002BDu);
static constexpr int32_t kIorNoResources  = static_cast<int32_t>(0xE00002BEu);
static constexpr int32_t kIorNotPrivileged = static_cast<int32_t>(0xE00002C1u);
static constexpr int32_t kIorBadArgument  = static_cast<int32_t>(0xE00002C2u);
static constexpr int32_t kIorUnsupported  = static_cast<int32_t>(0xE00002C7u);
static constexpr int32_t kIorBusy         = static_cast<int32_t>(0xE00002D5u);
static constexpr int32_t kIorTimeout      = static_cast<int32_t>(0xE00002D6u);
static constexpr int32_t kIorNotReady     = static_cast<int32_t>(0xE00002D8u);
static constexpr int32_t kIorNotFound     = static_cast<int32_t>(0xE00002F0u);

// Total and deterministic: every phx::Status has exactly one IOReturn, and the switch has no default -- so a Status
// added to phx_err.h without a mapping here is a -Wswitch error at build time, not a silent kIOReturnError.
static constexpr int32_t statusToIor(Status s) {
    switch (s) {
    case Status::Ok:          return kIorSuccess;
    case Status::NoMemory:    return kIorNoMemory;
    case Status::NoResources: return kIorNoResources;
    case Status::BadArgument: return kIorBadArgument;
    case Status::NotFound:    return kIorNotFound;
    case Status::StaleHandle: return kIorNotFound;      // a reused slot is "not found" to userspace, never a guess
    case Status::Busy:        return kIorBusy;
    case Status::Unsupported: return kIorUnsupported;
    case Status::Faulted:     return kIorError;         // a fail-closed latch: the call failed and the device needs a reset
    case Status::NotReady:    return kIorNotReady;
    case Status::Timeout:     return kIorTimeout;
    }
    return kIorError;
}
static constexpr uint32_t kStatusCount = 11;

// ---- sysctls -----------------------------------------------------------------------------------------------------
// One row per live debug.phx* name (4A5DC6E3 registers 61: phxbos_flush, phxbos_flush_bytes and 59 phx_*), plus the
// ten v2 observables (five counters + the last matched WaitTimeout ticket). `type` is 'i' (int32) or 'q' (int64);
// `rd` is true for the live kext's CTLFLAG_RD counters;
// `def` is the value the variable holds at registration, which is the live default (checked by G2).
enum class Var : uint16_t {
    // hang & flush (the pinned file's own four)
    PhxbosFlush, PhxbosFlushBytes, HangMs, HangKills,
    // clocks / utilisation
    GpuTs, GpuUtil, VramUsedBytes,
    // high-UMA pool (#19/#20)
    UmaVram, UmaVramAllocs, UmaVramFrees, UmaVramFallbacks, UmaVramBytes, UmaVramFaults,
    // BO fence retire (#18)
    BoDeferred, BoCloseBusy,
    // APU wired budgets (#17)
    MemBytes, MemPeak, MemCapMb,
    MemRefVis, MemRefHi, MemRefGtt, MemRefCap, MemRefHandles, MemRefMaps, MemRefPt, MemRefAlloc, MemRefHost,
    // SMU PM (#14)
    PmMs, PmMode, PmGfxMax, PmUp, PmTarget, PmStepDown, PmCg,
    PmState, PmDpmMin, PmDpmMax, PmGfxclk, PmGfxclkAvg, PmBusy, PmBusyAvg, PmFclkAvg, PmSocclk, PmMemclk,
    PmSocketMw, PmSocketMwAvg, PmCoreMwAvg, PmApuMw, PmVddMw, PmSocMw, PmGfxTemp, PmSocTemp, PmThrottler,
    PmC0, PmHardmin, PmSoftmax, PmUpdates, PmErrors, PmVramWasZero, PmCgState, PmCgApplies,
    // v2 observables (new in the shell: the core's reset count, the S4 mirror, the gate and the matched client
    // budget timeouts -- which are NOT first faults while the watchdog is armed -- plus the read-only last
    // matched WaitTimeout ticket, so live attribution needs no first-fault snapshot)
    SoftResets, S4Saves, S4Restores, PmGateSuspended, WaitTimeouts,
    WaitTimeoutLastPid, WaitTimeoutLastQueue, WaitTimeoutLastSeq, WaitTimeoutLastFence, WaitTimeoutLastCount,
};

struct SysctlSpec {
    const char *name;
    char        type;    // 'i' int32, 'q' int64
    bool        rd;      // true: read-only (CTLFLAG_RD), false: read-write
    int64_t     def;
    Var         var;
};

// ORDER IS THE CONTRACT: values_[Var] is indexed by the enum, and the shell builds phx_os_sysctl_def from this
// table in this order (the live kext registers them in a fixed order too, and the table is what G2 walks).
static constexpr SysctlSpec kSysctls[] = {
    {"phxbos_flush",                 'i', false, 0,    Var::PhxbosFlush},
    {"phxbos_flush_bytes",           'q', true,  0,    Var::PhxbosFlushBytes},
    {"phx_hang_ms",                  'i', false, 3000, Var::HangMs},
    {"phx_hang_kills",               'i', true,  0,    Var::HangKills},
    {"phx_gpu_ts",                   'i', false, 1,    Var::GpuTs},
    {"phx_gpu_util",                 'i', true,  0,    Var::GpuUtil},
    {"phx_vram_used_bytes",          'q', true,  0,    Var::VramUsedBytes},
    {"phx_uma_vram",                 'i', false, 2,    Var::UmaVram},
    {"phx_uma_vram_allocs",          'q', true,  0,    Var::UmaVramAllocs},
    {"phx_uma_vram_frees",           'q', true,  0,    Var::UmaVramFrees},
    {"phx_uma_vram_fallbacks",       'q', true,  0,    Var::UmaVramFallbacks},
    {"phx_uma_vram_bytes",           'q', true,  0,    Var::UmaVramBytes},
    {"phx_uma_vram_faults",          'i', true,  0,    Var::UmaVramFaults},
    {"phx_bo_deferred",              'i', true,  0,    Var::BoDeferred},
    {"phx_bo_close_busy",            'i', true,  0,    Var::BoCloseBusy},
    {"phx_mem_bytes",                'q', true,  0,    Var::MemBytes},
    {"phx_mem_peak",                 'q', true,  0,    Var::MemPeak},
    {"phx_mem_cap_mb",               'i', false, 6144, Var::MemCapMb},
    {"phx_mem_ref_vis",              'i', true,  0,    Var::MemRefVis},
    {"phx_mem_ref_hi",               'i', true,  0,    Var::MemRefHi},
    {"phx_mem_ref_gtt",              'i', true,  0,    Var::MemRefGtt},
    {"phx_mem_ref_cap",              'i', true,  0,    Var::MemRefCap},
    {"phx_mem_ref_handles",          'i', true,  0,    Var::MemRefHandles},
    {"phx_mem_ref_maps",             'i', true,  0,    Var::MemRefMaps},
    {"phx_mem_ref_pt",               'i', true,  0,    Var::MemRefPt},
    {"phx_mem_ref_alloc",            'i', true,  0,    Var::MemRefAlloc},
    {"phx_mem_ref_host",             'i', true,  0,    Var::MemRefHost},
    {"phx_pm_ms",                    'i', false, 250,  Var::PmMs},
    {"phx_pm_mode",                  'i', false, 0,    Var::PmMode},
    {"phx_pm_gfx_max",               'i', false, 0,    Var::PmGfxMax},
    {"phx_pm_up",                    'i', false, 70,   Var::PmUp},
    {"phx_pm_target",                'i', false, 50,   Var::PmTarget},
    {"phx_pm_step_down",             'i', false, 300,  Var::PmStepDown},
    {"phx_pm_cg",                    'i', false, 0,    Var::PmCg},
    {"phx_pm_state",                 'i', true,  0,    Var::PmState},
    {"phx_pm_dpm_min",               'i', true,  0,    Var::PmDpmMin},
    {"phx_pm_dpm_max",               'i', true,  0,    Var::PmDpmMax},
    {"phx_pm_gfxclk",                'i', true,  0,    Var::PmGfxclk},
    {"phx_pm_gfxclk_avg",            'i', true,  0,    Var::PmGfxclkAvg},
    {"phx_pm_busy",                  'i', true,  0,    Var::PmBusy},
    {"phx_pm_busy_avg",              'i', true,  0,    Var::PmBusyAvg},
    {"phx_pm_fclk_avg",              'i', true,  0,    Var::PmFclkAvg},
    {"phx_pm_socclk",                'i', true,  0,    Var::PmSocclk},
    {"phx_pm_memclk",                'i', true,  0,    Var::PmMemclk},
    {"phx_pm_socket_mw",             'i', true,  0,    Var::PmSocketMw},
    {"phx_pm_socket_mw_avg",         'i', true,  0,    Var::PmSocketMwAvg},
    {"phx_pm_core_mw_avg",           'i', true,  0,    Var::PmCoreMwAvg},
    {"phx_pm_apu_mw",                'i', true,  0,    Var::PmApuMw},
    {"phx_pm_vdd_mw",                'i', true,  0,    Var::PmVddMw},
    {"phx_pm_soc_mw",                'i', true,  0,    Var::PmSocMw},
    {"phx_pm_gfx_temp",              'i', true,  0,    Var::PmGfxTemp},
    {"phx_pm_soc_temp",              'i', true,  0,    Var::PmSocTemp},
    {"phx_pm_throttler",             'i', true,  0,    Var::PmThrottler},
    {"phx_pm_c0",                    'i', true,  0,    Var::PmC0},
    {"phx_pm_hardmin",               'i', true,  0,    Var::PmHardmin},
    {"phx_pm_softmax",               'i', true,  0,    Var::PmSoftmax},
    {"phx_pm_updates",               'i', true,  0,    Var::PmUpdates},
    {"phx_pm_errors",                'i', true,  0,    Var::PmErrors},
    {"phx_pm_vram_was_zero",         'i', true,  0,    Var::PmVramWasZero},
    {"phx_pm_cg_state",              'i', true,  0,    Var::PmCgState},
    {"phx_pm_cg_applies",            'i', true,  0,    Var::PmCgApplies},
    {"phx_soft_resets",              'i', true,  0,    Var::SoftResets},
    {"phx_s4_saves",                 'q', true,  0,    Var::S4Saves},
    {"phx_s4_restores",              'q', true,  0,    Var::S4Restores},
    {"phx_pm_gate_suspended",        'i', true,  0,    Var::PmGateSuspended},
    {"phx_wait_timeouts",            'i', true,  0,    Var::WaitTimeouts},
    // Wave 8B RC3 (Item 221): the last matched client budget timeout, read-only. `debug.phx_wait_timeouts`
    // increments on Mesa _wait_generic's 20 ms WAITSEQ polling slices (a slow-fence >20 ms canary, not a GPU hang);
    // these expose Scheduler::waitTimeoutSnapshot for attribution (which process/queue/seq/fence) without a fault.
    {"phx_wait_timeout_last_pid",    'i', true,  0,    Var::WaitTimeoutLastPid},
    {"phx_wait_timeout_last_queue",  'i', true,  0,    Var::WaitTimeoutLastQueue},
    {"phx_wait_timeout_last_seq",    'q', true,  0,    Var::WaitTimeoutLastSeq},
    {"phx_wait_timeout_last_fence",  'q', true,  0,    Var::WaitTimeoutLastFence},
    {"phx_wait_timeout_last_count",  'i', true,  0,    Var::WaitTimeoutLastCount},
};
static constexpr uint32_t kSysctlCount = sizeof(kSysctls) / sizeof(kSysctls[0]);
static constexpr uint32_t kVarCount = static_cast<uint32_t>(Var::WaitTimeoutLastCount) + 1;
static_assert(kSysctlCount == kVarCount, "every Var has exactly one row, in enum order");
static_assert(kSysctlCount == 71, "61 live debug.phx* + 10 v2 observables");

// The 59 live phx_* names + phxbos_flush / phxbos_flush_bytes, as the live binary's strings carry them. G2 walks
// this list against kSysctls: a name dropped from the table (or renamed) fails the gate.
static constexpr const char *kLiveSysctlNames[] = {
    "phxbos_flush", "phxbos_flush_bytes",
    "phx_hang_ms", "phx_hang_kills", "phx_gpu_ts", "phx_gpu_util", "phx_vram_used_bytes",
    "phx_uma_vram", "phx_uma_vram_allocs", "phx_uma_vram_bytes", "phx_uma_vram_fallbacks",
    "phx_uma_vram_faults", "phx_uma_vram_frees",
    "phx_bo_deferred", "phx_bo_close_busy",
    "phx_mem_bytes", "phx_mem_peak", "phx_mem_cap_mb", "phx_mem_ref_vis", "phx_mem_ref_hi", "phx_mem_ref_gtt",
    "phx_mem_ref_cap", "phx_mem_ref_handles", "phx_mem_ref_maps", "phx_mem_ref_pt", "phx_mem_ref_alloc",
    "phx_mem_ref_host",
    "phx_pm_ms", "phx_pm_mode", "phx_pm_gfx_max", "phx_pm_up", "phx_pm_target", "phx_pm_step_down", "phx_pm_cg",
    "phx_pm_state", "phx_pm_dpm_min", "phx_pm_dpm_max", "phx_pm_gfxclk", "phx_pm_gfxclk_avg", "phx_pm_busy",
    "phx_pm_busy_avg", "phx_pm_fclk_avg", "phx_pm_socclk", "phx_pm_memclk", "phx_pm_socket_mw",
    "phx_pm_socket_mw_avg", "phx_pm_core_mw_avg", "phx_pm_apu_mw", "phx_pm_vdd_mw", "phx_pm_soc_mw",
    "phx_pm_gfx_temp", "phx_pm_soc_temp", "phx_pm_throttler", "phx_pm_c0", "phx_pm_hardmin", "phx_pm_softmax",
    "phx_pm_updates", "phx_pm_errors", "phx_pm_vram_was_zero", "phx_pm_cg_state", "phx_pm_cg_applies",
};
static constexpr uint32_t kLiveSysctlCount = sizeof(kLiveSysctlNames) / sizeof(kLiveSysctlNames[0]);
static_assert(kLiveSysctlCount == 61, "the live 4A5DC6E3 registers 61 debug.phx* oids");

// ---- IORegistry properties ----------------------------------------------------------------------------------------
// Every key the live PhxBringup publishes (ioreg -rc PhxBringup), plus the v2 build/stage identity. `kind`:
//   'b' bool, '2' uint16, '3' uint32, '6' uint64, 's' C string.
enum class Prop : uint16_t {
    Build, Stage, Debug, PciCmdBefore, PciCmdAfter,
    FbMcBase, FbPhys, FbSize, FbAperPhys, FbAperLen, HdpFlushDword, TopologyCu, TopologyRb,
    UmaRccMemsizeMb, UmaDiscoveryValid, UmaDiscoveryOffset, UmaDiscoverySig, UmaAliasMatched, UmaAliasSame,
    UmaAliasTotal, UmaAliasNonzero, UmaPlanValid, UmaPilotOffset, UmaPilotBytes, UmaPilotHostStatus,
    UmaFullBytes, UmaFullHostStatus,
    // v2 startup contract: bit0 service, bit1/2 compute/gfx queue adopted, bit3 PM ready, bit4 accelerator
    // claimed, bit5 first fault captured (see kStartup*). Monotonic for the life of the service.
    Startup,
};

struct PropSpec { const char *key; char kind; Prop prop; };

static constexpr PropSpec kProps[] = {
    {"phx-build",                   '3', Prop::Build},
    {"phx-stage",                   's', Prop::Stage},
    {"phx-debug",                   'b', Prop::Debug},
    {"phx-pci-cmd-before",          '2', Prop::PciCmdBefore},
    {"phx-pci-cmd-after",           '2', Prop::PciCmdAfter},
    {"phx-fb-mc-base",              '6', Prop::FbMcBase},
    {"phx-fb-phys",                 '6', Prop::FbPhys},
    {"phx-fb-size",                 '6', Prop::FbSize},
    {"phx-fb-aper-phys",            '6', Prop::FbAperPhys},
    {"phx-fb-aper-len",             '6', Prop::FbAperLen},
    {"phx-hdp-flush-dword",         '3', Prop::HdpFlushDword},
    {"phx-topology-cu",             '3', Prop::TopologyCu},
    {"phx-topology-rb",             '3', Prop::TopologyRb},
    {"phx-uma-rcc-memsize-mb",      '3', Prop::UmaRccMemsizeMb},
    {"phx-uma-discovery-valid",     'b', Prop::UmaDiscoveryValid},
    {"phx-uma-discovery-offset",    '6', Prop::UmaDiscoveryOffset},
    {"phx-uma-discovery-sig",       '3', Prop::UmaDiscoverySig},
    {"phx-uma-alias-matched",       'b', Prop::UmaAliasMatched},
    {"phx-uma-alias-same",          '3', Prop::UmaAliasSame},
    {"phx-uma-alias-total",         '3', Prop::UmaAliasTotal},
    {"phx-uma-alias-nonzero",       '3', Prop::UmaAliasNonzero},
    {"phx-uma-plan-valid",          'b', Prop::UmaPlanValid},
    {"phx-uma-pilot-offset",        '6', Prop::UmaPilotOffset},
    {"phx-uma-pilot-bytes",         '6', Prop::UmaPilotBytes},
    {"phx-uma-pilot-host-status",   '3', Prop::UmaPilotHostStatus},
    {"phx-uma-full-bytes",          '6', Prop::UmaFullBytes},
    {"phx-uma-full-host-status",    '3', Prop::UmaFullHostStatus},
    {"phx-startup",                 '3', Prop::Startup},
};
static constexpr uint32_t kPropCount = sizeof(kProps) / sizeof(kProps[0]);
static constexpr uint32_t kPropVarCount = static_cast<uint32_t>(Prop::Startup) + 1;
static_assert(kPropCount == kPropVarCount, "every Prop has exactly one row, in enum order");
static_assert(kPropCount == 28, "27 live keys + the v2 identity + the v2 startup contract");

// ---- the v2 startup contract's observable bits (the phx-startup property) ------------------------------------------
// The ordering contract the startup tool enforces: SERVICE -> COMPUTE/GFX QUEUES -> PM -> CLAIM, each bit only ever
// set, never cleared for the life of the service. FAULT is informational (the first-fault snapshot is valid).
static constexpr uint32_t kStartupService      = 1u << 0;
static constexpr uint32_t kStartupComputeQueue = 1u << 1;
static constexpr uint32_t kStartupGfxQueue     = 1u << 2;
static constexpr uint32_t kStartupPm           = 1u << 3;
static constexpr uint32_t kStartupClaimed      = 1u << 4;
static constexpr uint32_t kStartupFault        = 1u << 5;

// ---- selectors -----------------------------------------------------------------------------------------------------
// The ABI selectors the client must answer, exactly as PhxNativeABI.h numbers them. G2 checks the set.
struct SelectorSpec { uint32_t sel; const char *name; };
static constexpr SelectorSpec kSelectors[] = {
    {PHXN_SEL_HELLO, "HELLO"}, {PHXN_SEL_QUERYINFO, "QUERYINFO"}, {PHXN_SEL_READREGS, "READREGS"},
    {PHXN_SEL_BOCREATE, "BOCREATE"}, {PHXN_SEL_BOFREE, "BOFREE"}, {PHXN_SEL_BOIMPORTHOST, "BOIMPORTHOST"},
    {PHXN_SEL_GEMVA, "GEMVA"}, {PHXN_SEL_CTX, "CTX"}, {PHXN_SEL_SUBMIT, "SUBMIT"}, {PHXN_SEL_WAITSEQ, "WAITSEQ"},
    {PHXN_SEL_TOPOLOGY, "TOPOLOGY"}, {PHXN_SEL_SURF_GPU_MARK, "SURF_GPU_MARK"},
    {PHXN_SEL_SURF_SHARE, "SURF_SHARE"},
    {PHXN_SEL_DBG_SMU, "DBG_SMU"}, {PHXN_SEL_DBG_PSP_RING, "DBG_PSP_RING"},
    {PHXN_SEL_DBG_VRAM_READ, "DBG_VRAM_READ"}, {PHXN_SEL_DBG_PSP_SUBMIT, "DBG_PSP_SUBMIT"},
    {PHXN_SEL_DBG_FW_STAGE, "DBG_FW_STAGE"}, {PHXN_SEL_DBG_PSP_LOADIPFW, "DBG_PSP_LOADIPFW"},
    {PHXN_SEL_DBG_PSP_CTL, "DBG_PSP_CTL"}, {PHXN_SEL_DBG_PSP_RAW, "DBG_PSP_RAW"},
    {PHXN_SEL_DBG_WRITE_REG, "DBG_WRITE_REG"}, {PHXN_SEL_DBG_VRAM_WRITE, "DBG_VRAM_WRITE"},
    {PHXN_SEL_DBG_DOORBELL, "DBG_DOORBELL"}, {PHXN_SEL_DBG_SYSMEM, "DBG_SYSMEM"},
    {PHXN_SEL_DBG_ADOPTQ, "DBG_ADOPTQ"}, {PHXN_SEL_DBG_CLAIM, "DBG_CLAIM"},
    {PHXN_SEL_DBG_FAULT, "DBG_FAULT"},
    // additive VCN 4.0.2 non-root decode selectors (Item #36 M2); they exist in every build, not behind
    // PHX_DEBUG_SELECTORS, and are gated at runtime by debug.phx_vcn_vt (0 = kIOReturnUnsupported).
    {PHXN_SEL_VCN_CTX, "VCN_CTX"}, {PHXN_SEL_VCN_CTX_RELEASE, "VCN_CTX_RELEASE"},
    {PHXN_SEL_VCN_SUBMIT, "VCN_SUBMIT"}, {PHXN_SEL_VCN_WAIT, "VCN_WAIT"},
    {PHXN_SEL_VCN_STATS, "VCN_STATS"}, {PHXN_SEL_VCN_STAGE_FW, "VCN_STAGE_FW"},
    {PHXN_SEL_VCN_ARENA_IO, "VCN_ARENA_IO"}, {PHXN_SEL_VCN_BULK_IO, "VCN_BULK_IO"},
    {PHXN_SEL_VCN_BO, "VCN_BO"}, {PHXN_SEL_VCN_BO_IO, "VCN_BO_IO"},
    // Item #77: the in-kernel one-shot boot bring-up. Root only and NOT behind phxdebug, exactly like VCN_STAGE_FW.
    {PHXN_SEL_BOOT_BRINGUP, "BOOT_BRINGUP"},
    // Item #77 Stage 2: bounded root-only, boot-latched PSP firmware staging (no phxdebug).
    {PHXN_SEL_BOOT_FW_STAGE, "BOOT_FW_STAGE"},
};
static constexpr uint32_t kSelectorCount = sizeof(kSelectors) / sizeof(kSelectors[0]);
static_assert(kSelectorCount == 40, "0..8, 21, 22, 23 (additive), 30, 100..114, 120..127 (VCN), 128 (boot), 129 (fw stage), 130/131 (VCN BO)");

// The one debug-selector gate: root AND the boot-arg phxdebug=1 (the live kext's rule). Compiled in unless a build
// sets -DPHX_DEBUG_SELECTORS=0, so a release kext can drop the whole selector block.
#ifndef PHX_DEBUG_SELECTORS
#define PHX_DEBUG_SELECTORS 1
#endif

// ---- the NVRMSurfShareEsc (v2) escape, exactly as src/phxaccel/nvrm_surfshare_abi.h and the pinned kext ----------
struct NvrmSurfShareEsc {
    uint32_t version, surfaceID, plane, hClient, hSrcClient, hSrcMemory, status, pad;
    uint64_t size;
};
static_assert(sizeof(NvrmSurfShareEsc) == 40, "NVRMSurfShareEsc v2 is 40 bytes");
static constexpr uint32_t kNvrmEscSurfDirty = 0xE3;      // NVRM_ESC_SURF_DIRTY
static constexpr uint32_t kNvrmSsPlaneGpuMark = 0x80000000u;
static constexpr uint32_t kNvrmSsOff = 0x80000002u;
// PHXN_SEL_SURF_SHARE (23) is additive and versioned; the v2 shell advertises it through PHXN_HELLO_F_SURFSHARE
// and PHXN_INFO_SURFSHARE without touching ABI 1.12. G2 checks the shared struct size here.
static_assert(sizeof(struct phxn_surf_share) == 96, "phxn_surf_share v1 is 96 bytes");
static constexpr uint32_t kNvrmSsPermRead = 1u;
static constexpr uint32_t kNvrmSsPermWrite = 2u;
static constexpr const char *kNvSurfVramFn = "nvSurfVram";
static constexpr const char *kNmxAccelClass = "NMXAccel";
static_assert(PHX_TELEMETRY_ABI_VERSION == 1, "telemetry ABI v1 as PhxAccel expects");

// ---- display-path latch evidence (kernel to kernel; NOT a user ABI) --------------------------------------------
// The owner of the ACTUAL DCN latch (PhxAMDFB's zero-copy flip path) calls this on the PhxBringup service after it
// has confirmed that the address it programmed is latched: HUBP's programmed address/VMID agree with
// EARLIEST_INUSE, the pending/update-locked bits are clear, and the frame is the one whose producer ticket
// completed and whose backing the registry still holds. A user client cannot mint it: selector 23 PRESENT is
// refused, and this symbol is only reachable through the in-kernel service. `latchToken` is the framebuffer's
// monotonic latch/flip counter at confirmation (0 is not evidence); a VBL arrival or a submit counter is not.
// The companion layout in the PhxAccel increment must stay byte-identical (40 B); see docs/BUILD36-DCN-ZC.md.
struct PhxSurfPresentEsc {
    uint32_t version;      // 1
    uint32_t surfaceID;
    uint32_t plane;
    uint32_t head;         // the DCN head whose HUBP latched
    uint32_t backingRef;   // the SurfaceShare SharedRef.raw the display path flipped (0 refused)
    uint32_t status;       // out: phx::Status
    uint64_t seq;          // the producer's version/ticket the flip carried
    uint64_t latchToken;   // monotonic latch evidence; 0 refused
    void    *identity;     // the IOSurface object the display path flipped; compared with the registry's
};
static_assert(sizeof(PhxSurfPresentEsc) == 48, "PhxSurfPresentEsc v1 is 48 bytes");
static constexpr uint32_t kPhxSurfPresentVersion = 1;
static constexpr const char *kPhxSurfPresentFn = "phxSurfPresent";

// The display path's exact-object query, called before it programs a flip. Unlike an id-only mark, this names the
// IOSurface OBJECT the display holds and answers with the live registry backing generation plus the newest
// COMPOSITED version bound to it. No composited version -> the flip may still run, but it carries no Presented
// evidence. Byte-identical companion: src/phxaccel/accel/phx_dcn_zerocopy.h.
struct PhxSurfResolveEsc {
    uint32_t version;      // 1
    uint32_t surfaceID;
    uint32_t plane;
    uint32_t status;       // out: phx::Status
    uint32_t backingRef;   // out: SharedRef.raw of the live registry entry
    uint32_t state;        // out: phx::sched::SurfState of the resolved version (3 = Composited)
    uint64_t seq;          // out: the newest composited version bound to backingRef
    void    *identity;     // in: the IOSurface object the display path holds
};
static_assert(sizeof(PhxSurfResolveEsc) == 40, "PhxSurfResolveEsc v1 is 40 bytes");
static constexpr uint32_t kPhxSurfResolveVersion = 1;
static constexpr const char *kPhxSurfResolveFn = "phxSurfResolve";

// The DCN branch's backing acquisition (kernel to kernel). It pins the ONE canonical registry backing the display
// is about to scan, verifies the caller's layout against the entry's authoritative one, and answers with every
// 4 KiB physical page of the plane, so the display builds its page table from the registry's pages -- not from
// its own descriptor -- and the two can be compared page by page. `lease` is the pin; the display releases it
// only after HOME/latch has confirmed the pages are no longer scanned. Byte-identical companion:
// src/phxaccel/accel/phx_dcn_zerocopy.h.
struct PhxSurfDcnAcquireEsc {
    uint32_t version;      // 1
    uint32_t surfaceID;
    uint32_t plane;
    uint32_t head;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t format;       // PHXN_SS_FMT_*
    uint32_t maxPages;     // capacity of `pages`
    uint32_t status;       // out: phx::Status
    uint32_t backingRef;   // out: the pinned entry's SharedRef.raw
    uint32_t pageCount;    // out: pages written (<= maxPages)
    uint32_t reserved[3];  // 0; pads the two pointers to their 8-byte alignment and the struct to 96 B
    uint64_t seq;          // out: newest composited version bound to this backing (0 = none)
    uint64_t lease;        // out: display pin token (0 = not pinned)
    void    *identity;     // in: the IOSurface object the display holds
    uint64_t *pages;       // in: caller's array; out: physical addresses of page 0..pageCount-1
};
static_assert(sizeof(PhxSurfDcnAcquireEsc) == 96, "PhxSurfDcnAcquireEsc v1 is 96 bytes");
static constexpr uint32_t kPhxSurfDcnAcquireVersion = 1;
static constexpr const char *kPhxSurfDcnAcquireFn = "phxSurfDcnAcquire";

// Release the display pin. The caller names the exact lease and head it took; an unknown/stale lease is refused.
struct PhxSurfDcnReleaseEsc {
    uint32_t version;      // 1
    uint32_t head;
    uint32_t status;       // out: phx::Status
    uint32_t reserved;
    uint64_t lease;
};
static_assert(sizeof(PhxSurfDcnReleaseEsc) == 24, "PhxSurfDcnReleaseEsc v1 is 24 bytes");
static constexpr uint32_t kPhxSurfDcnReleaseVersion = 1;
static constexpr const char *kPhxSurfDcnReleaseFn = "phxSurfDcnRelease";

// v2 of the latch report: the display names the pin (lease), the address and VMID it actually saw latched, in
// addition to the v1 evidence. The service requires the lease to be the exact pin over (surface, plane, backing,
// head) and, when the pin recorded a composited version, the same seq. v1 stays accepted for a kernel caller that
// only has the object (it is never reachable from user space).
struct PhxSurfPresentEsc2 {
    uint32_t version;      // 2
    uint32_t surfaceID;
    uint32_t plane;
    uint32_t head;
    uint32_t backingRef;
    uint32_t status;       // out: phx::Status
    uint64_t seq;
    uint64_t latchToken;
    void    *identity;
    uint64_t lease;
    uint64_t address;      // the HUBP primary address the display read back
    uint32_t vmid;         // the HUBP VMID nibble it read back
    uint32_t reserved;
};
static_assert(sizeof(PhxSurfPresentEsc2) == 72, "PhxSurfPresentEsc2 v2 is 72 bytes");
static constexpr uint32_t kPhxSurfPresentVersion2 = 2;
static constexpr const char *kPhxSurfPresentFn2 = "phxSurfPresent";

} // namespace v2
} // namespace phx
