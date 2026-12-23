// SPDX-License-Identifier: MIT
// test_v2_abi_parity.cpp — the v2 shell's tables against the live 4A5DC6E3 (G2, ASan + UBSan).
//
// Three kinds of check, all offline:
//   1. ABI: every phxn_* struct size, every selector number, the NVRMSurfShareEsc escape and the telemetry ABI
//      version are what PhxNativeABI.h / PhxTelemetry.h say, and phx::v2::statusToIor() is total.
//   2. Tables: the sysctl table carries EVERY live debug.phx* name (61) plus the 4 v2 observables, with the live
//      types, read-only flags and defaults; the IORegistry table carries every live key, with phx-build=36 and
//      phx-stage="V2". The table is ALSO registered through the sim backend, so "the table is well-formed" is
//      measured by the OS contract and not only by a scan.
//   3. The audited backend fixes: read from the source text, because they are properties of code that only
//      compiles in the kernel (IOSleep's unit, sysctl_handle_quad, the import leak, the STUB macro, the guards).
//      A fix that is reverted fails this test.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

#include "os_sim_harness.h"
#include "PhxV2Tables.h"

using namespace phx;
using namespace phx::test;
using namespace phx::v2;

// ---- 1. ABI ---------------------------------------------------------------------------------------------------------
static_assert(sizeof(phxn_gem_create_in) == 32, "gem_create_in");
static_assert(sizeof(phxn_gem_va) == 64, "gem_va");
static_assert(sizeof(phxn_ctx) == 16, "ctx");
static_assert(sizeof(phxn_cs_ib) == 32, "cs_ib");
static_assert(sizeof(phxn_cs_in) == 32, "cs_in");
static_assert(sizeof(phxn_info) == 192, "info");

static_assert(PHXN_UC_TYPE == 0x4E34384Eu, "user client type 'N48N'");
static_assert(PHXN_SEL_HELLO == 0 && PHXN_SEL_QUERYINFO == 1 && PHXN_SEL_READREGS == 2 && PHXN_SEL_BOCREATE == 3 &&
              PHXN_SEL_BOFREE == 4 && PHXN_SEL_GEMVA == 5 && PHXN_SEL_CTX == 6 && PHXN_SEL_SUBMIT == 7 &&
              PHXN_SEL_WAITSEQ == 8, "selectors 0..8");
static_assert(PHXN_SEL_BOIMPORTHOST == 21, "ABI 1.9 host import");
static_assert(PHXN_SEL_SURF_GPU_MARK == 22, "composite marks");
static_assert(PHXN_SEL_SURF_SHARE == 23, "additive shared-surface + version fence selector");
static_assert(PHXN_SEL_TOPOLOGY == 30, "topology");
static_assert(sizeof(struct phxn_surf_share) == 96, "phxn_surf_share is 96 B");
static_assert(PHXN_SURF_SHARE_VERSION == 1u, "surface-share struct version");
static_assert(PHXN_INFO_SURFSHARE == (1u << 8) && PHXN_HELLO_F_SURFSHARE == (1u << 9), "capability negotiation");
static_assert(PHXN_SS_OP_EXPORT == 1 && PHXN_SS_OP_IMPORT == 2 && PHXN_SS_OP_RELEASE == 3 &&
              PHXN_SS_OP_ARM == 4 && PHXN_SS_OP_READY == 5 && PHXN_SS_OP_PRESENT == 6 && PHXN_SS_OP_CANCEL == 7,
              "surface-share ops");
static_assert(PHXN_SS_STATE_NONE == 0 && PHXN_SS_STATE_PRESENTED == 4 && PHXN_SS_STATE_FAILED == 5, "states");
static_assert(PHXN_SEL_DBG_SMU == 100 && PHXN_SEL_DBG_PSP_RING == 101 && PHXN_SEL_DBG_VRAM_READ == 102 &&
              PHXN_SEL_DBG_PSP_SUBMIT == 103 && PHXN_SEL_DBG_FW_STAGE == 104 && PHXN_SEL_DBG_PSP_LOADIPFW == 105 &&
              PHXN_SEL_DBG_PSP_CTL == 106 && PHXN_SEL_DBG_PSP_RAW == 107 && PHXN_SEL_DBG_WRITE_REG == 108 &&
              PHXN_SEL_DBG_VRAM_WRITE == 109 && PHXN_SEL_DBG_DOORBELL == 110 && PHXN_SEL_DBG_SYSMEM == 111 &&
              PHXN_SEL_DBG_ADOPTQ == 112 && PHXN_SEL_DBG_CLAIM == 113 && PHXN_SEL_DBG_FAULT == 114,
              "debug selectors 100..114");
static_assert(PHXN_SEL_BOOT_BRINGUP == 128 && PHXN_SEL_BOOT_FW_STAGE == 129,
              "Item #77 selectors: MES/KIQ bootstrap 128, bounded firmware staging 129");
static_assert(PHXN_FWSTAGE_OP_STAGE_CHUNK == 1u && PHXN_FWSTAGE_OP_PRELUDE == 2u &&
              PHXN_FWSTAGE_OP_LOAD_ENTRY == 3u && PHXN_FWSTAGE_OP_FINALIZE == 4u &&
              PHXN_FWSTAGE_OP_STATUS == 5u, "selector 129 ops");
static_assert(PHXN_FWSTAGE_CHUNK_MAX == 4096u && PHXN_FWSTAGE_TOC_BYTES == 2304u &&
              PHXN_FWSTAGE_ENTRY_COUNT == 17u, "selector 129 bounds");
static_assert(PHXN_ABI_VERSION == 1 && PHXN_ABI_MINOR == 12, "ABI 1.12");
static_assert(kKextBuild == 36, "phx-build 36");
static_assert(PHXN_MAX_BOS == 4096 && PHXN_MAX_IBS == 64 && PHXN_MAX_CTX == 64 && PHXN_FENCE_SLOTS == 16,
              "ABI capacity");

static void testNvrmEscape() {
    CHECK_EQ(sizeof(NvrmSurfShareEsc), 40u);
    CHECK_EQ(offsetof(NvrmSurfShareEsc, version), 0u);
    CHECK_EQ(offsetof(NvrmSurfShareEsc, surfaceID), 4u);
    CHECK_EQ(offsetof(NvrmSurfShareEsc, plane), 8u);
    CHECK_EQ(offsetof(NvrmSurfShareEsc, status), 24u);
    CHECK_EQ(offsetof(NvrmSurfShareEsc, size), 32u);
    CHECK_EQ(kNvrmEscSurfDirty, 0xE3u);
    CHECK_EQ(kNvrmSsPlaneGpuMark, 0x80000000u);
    CHECK_EQ(kNvrmSsOff, 0x80000002u);
    CHECK_EQ(PHX_TELEMETRY_ABI_VERSION, 1u);
    CHECK(std::strcmp(kNvSurfVramFn, "nvSurfVram") == 0);
    CHECK(std::strcmp(kNmxAccelClass, "NMXAccel") == 0);
    CHECK(std::strcmp(PHX_TELEMETRY_FN, "phxGpuTelemetry") == 0);
}

static void testStatusMapping() {
    // every Status maps, and only the two "the handle is gone" statuses share a code
    std::set<int32_t> codes;
    for (int i = 0; i < (int)kStatusCount; i++) codes.insert(statusToIor((Status)i));
    CHECK_EQ(codes.size(), 10u);                     // 11 statuses, StaleHandle shares NotFound
    CHECK_EQ(statusToIor(Status::Ok), 0);
    CHECK_EQ(statusToIor(Status::StaleHandle), statusToIor(Status::NotFound));
    CHECK_EQ(statusToIor(Status::NoMemory), kIorNoMemory);
    CHECK_EQ(statusToIor(Status::Faulted), kIorError);
    for (int i = 0; i < (int)kStatusCount; i++)
        CHECK_EQ(statusToIor((Status)i), statusToIor((Status)i));   // deterministic
}

// ---- 2. tables -------------------------------------------------------------------------------------------------------
static const SysctlSpec *spec(const char *name) {
    for (uint32_t i = 0; i < kSysctlCount; i++)
        if (std::strcmp(kSysctls[i].name, name) == 0) return &kSysctls[i];
    return nullptr;
}

static void testSysctlTable() {
    CHECK_EQ(kSysctlCount, 71u);
    CHECK_EQ(kLiveSysctlCount, 61u);
    std::set<std::string> names;
    uint32_t phx = 0, phxbos = 0, ro = 0, quads = 0;
    for (uint32_t i = 0; i < kSysctlCount; i++) {
        const SysctlSpec &s = kSysctls[i];
        CHECK_EQ((uint32_t)s.var, i);                 // the enum is the index
        CHECK(s.type == 'i' || s.type == 'q');
        CHECK(names.insert(s.name).second);           // a duplicate name panics the kernel at register time
        if (std::strncmp(s.name, "phxbos_", 7) == 0) phxbos++;
        else if (std::strncmp(s.name, "phx_", 4) == 0) phx++;
        if (s.rd) ro++;
        if (s.type == 'q') quads++;
    }
    CHECK_EQ(phxbos, 2u);
    CHECK_EQ(phx, 69u);                               // 59 live + 10 v2
    CHECK_EQ(ro, 59u);
    CHECK_EQ(quads, 12u);
    // the v2 diagnostics added for the budget-timeout/first-fault split: read-only, default 0. The counter comes
    // first, followed by the last matched WaitTimeout ticket (Wave 8B RC3) that attributes it to pid/queue/seq/fence.
    const SysctlSpec *wt = spec("phx_wait_timeouts");
    CHECK(wt != nullptr);
    CHECK_EQ((uint32_t)wt->var, (uint32_t)Var::WaitTimeouts);
    CHECK_EQ(wt->type, 'i');
    CHECK(wt->rd);
    CHECK_EQ(wt->def, 0);
    const struct { const char *name; char type; Var var; } wtx[] = {
        {"phx_wait_timeout_last_pid",   'i', Var::WaitTimeoutLastPid},
        {"phx_wait_timeout_last_queue", 'i', Var::WaitTimeoutLastQueue},
        {"phx_wait_timeout_last_seq",   'q', Var::WaitTimeoutLastSeq},
        {"phx_wait_timeout_last_fence", 'q', Var::WaitTimeoutLastFence},
        {"phx_wait_timeout_last_count", 'i', Var::WaitTimeoutLastCount},
    };
    for (const auto &w : wtx) {
        const SysctlSpec *sp = spec(w.name);
        CHECK(sp != nullptr);
        CHECK_EQ((uint32_t)sp->var, (uint32_t)w.var);
        CHECK_EQ(sp->type, w.type);
        CHECK(sp->rd);
        CHECK_EQ(sp->def, 0);
    }
    // every live name is present, with the live type
    for (uint32_t i = 0; i < kLiveSysctlCount; i++) {
        const char *want = kLiveSysctlNames[i];
        bool found = false;
        for (uint32_t j = 0; j < kSysctlCount && !found; j++)
            if (std::strcmp(kSysctls[j].name, want) == 0) { found = true; CHECK(kSysctls[j].var < Var::SoftResets); }
        if (!found) { fprintf(stderr, "missing live sysctl: %s\n", want); std::exit(1); }
    }
    // exact types: QUAD only where the live kext used SYSCTL_QUAD
    const char *quadNames[] = {"phxbos_flush_bytes", "phx_vram_used_bytes", "phx_uma_vram_allocs",
                              "phx_uma_vram_frees", "phx_uma_vram_fallbacks", "phx_uma_vram_bytes", "phx_mem_bytes",
                              "phx_mem_peak", "phx_s4_saves", "phx_s4_restores", "phx_wait_timeout_last_seq",
                              "phx_wait_timeout_last_fence"};
    for (const char *q : quadNames) {
        bool seen = false;
        for (uint32_t j = 0; j < kSysctlCount; j++)
            if (std::strcmp(kSysctls[j].name, q) == 0) { seen = true; CHECK_EQ(kSysctls[j].type, 'q'); }
        CHECK(seen);
    }
}

static void testSysctlDefaults() {
    struct { const char *name; int64_t def; char type; bool rd; } want[] = {
        {"phx_hang_ms", 3000, 'i', false}, {"phx_uma_vram", 2, 'i', false}, {"phx_mem_cap_mb", 6144, 'i', false},
        {"phx_pm_mode", 0, 'i', false},   {"phx_pm_cg", 0, 'i', false},    {"phx_pm_ms", 250, 'i', false},
        {"phx_pm_up", 70, 'i', false},    {"phx_pm_target", 50, 'i', false}, {"phx_pm_step_down", 300, 'i', false},
        {"phxbos_flush", 0, 'i', false},  {"phx_gpu_ts", 1, 'i', false},
        {"phx_hang_kills", 0, 'i', true}, {"phx_pm_state", 0, 'i', true}, {"phx_uma_vram_faults", 0, 'i', true},
        {"phx_mem_ref_cap", 0, 'i', true},
    };
    for (const auto &w : want) {
        const SysctlSpec *s = spec(w.name);
        CHECK(s != nullptr);
        CHECK_EQ(s->def, w.def);
        CHECK_EQ(s->type, w.type);
        CHECK_EQ(s->rd, w.rd);
    }
}

// The table through the OS contract: register it with the sim and read the types/flags back.
static void testSysctlRegistration() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    int64_t values[kVarCount];
    phx_os_sysctl_def defs[kSysctlCount];
    for (uint32_t i = 0; i < kSysctlCount; i++) {
        values[i] = kSysctls[i].def;
        defs[i].name = kSysctls[i].name;
        defs[i].type = kSysctls[i].type == 'q' ? PHX_OS_SYSCTL_TYPE_QUAD : PHX_OS_SYSCTL_TYPE_INT;
        defs[i].var = &values[i];
        defs[i].desc = "v2";
        defs[i].flags = kSysctls[i].rd ? PHX_OS_SYSCTL_RD : 0u;
    }
    CHECK_EQ((int)phx_os_sysctl_register(os, defs, kSysctlCount), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), kSysctlCount);
    for (uint32_t i = 0; i < kSysctlCount; i++) {
        CHECK_EQ((int)phx_os_sim_sysctl_type(os, i), (int)(kSysctls[i].type == 'q' ? PHX_OS_SYSCTL_TYPE_QUAD
                                                                                   : PHX_OS_SYSCTL_TYPE_INT));
        CHECK_EQ(phx_os_sim_sysctl_flags(os, i), kSysctls[i].rd ? PHX_OS_SYSCTL_RD : 0u);
    }
    // a table that does not fit must be refused WHOLE (the backend's capacity check: 256 slots since KI-11)
    phx_os_sysctl_def tooMany[257];
    char tooManyNames[257][16];
    for (uint32_t i = 0; i < 257; i++) {
        snprintf(tooManyNames[i], sizeof(tooManyNames[i]), "phx_toomany_%u", i);
        tooMany[i] = defs[0];
        tooMany[i].name = tooManyNames[i];
    }
    CHECK_EQ((int)phx_os_sysctl_register(os, tooMany, 257), 1);
    CHECK_EQ(phx_os_sim_sysctl_count(os), kSysctlCount);   // nothing was added
    phx_os_ctx_destroy(os);
}

static void testPropTable() {
    CHECK_EQ(kPropCount, 28u);
    std::set<std::string> keys;
    for (uint32_t i = 0; i < kPropCount; i++) {
        CHECK_EQ((uint32_t)kProps[i].prop, i);
        CHECK(keys.insert(kProps[i].key).second);
        CHECK(std::strchr("b236s", kProps[i].kind) != nullptr);
    }
    CHECK_EQ(kProps[(uint32_t)Prop::Build].kind, '3');
    CHECK_EQ(kProps[(uint32_t)Prop::Stage].kind, 's');
    // every live key the binary's strings carry
    const char *live[] = {"phx-build", "phx-stage", "phx-debug", "phx-pci-cmd-before", "phx-pci-cmd-after",
                          "phx-fb-mc-base", "phx-fb-phys", "phx-fb-size", "phx-fb-aper-phys", "phx-fb-aper-len",
                          "phx-hdp-flush-dword", "phx-topology-cu", "phx-topology-rb", "phx-uma-rcc-memsize-mb",
                          "phx-uma-discovery-valid", "phx-uma-discovery-offset", "phx-uma-discovery-sig",
                          "phx-uma-alias-matched", "phx-uma-alias-same", "phx-uma-alias-total",
                          "phx-uma-alias-nonzero", "phx-uma-plan-valid", "phx-uma-pilot-offset",
                          "phx-uma-pilot-bytes", "phx-uma-pilot-host-status", "phx-uma-full-bytes",
                          "phx-uma-full-host-status"};
    for (const char *k : live) {
        bool found = false;
        for (uint32_t i = 0; i < kPropCount; i++) if (std::strcmp(kProps[i].key, k) == 0) found = true;
        if (!found) { fprintf(stderr, "missing live property: %s\n", k); std::exit(1); }
    }
    CHECK(std::strcmp(kProps[(uint32_t)Prop::Startup].key, "phx-startup") == 0);
    CHECK_EQ(kProps[(uint32_t)Prop::Startup].kind, '3');
    // the startup contract's sequence is a bit set, and only ever OR-ed
    CHECK_EQ(kStartupService, 1u << 0);
    CHECK_EQ(kStartupComputeQueue, 1u << 1);
    CHECK_EQ(kStartupGfxQueue, 1u << 2);
    CHECK_EQ(kStartupPm, 1u << 3);
    CHECK_EQ(kStartupClaimed, 1u << 4);
    CHECK_EQ(kStartupFault, 1u << 5);
    CHECK(std::strcmp(kStage, "V2") == 0);
}

static void testSelectorTable() {
    CHECK_EQ(kSelectorCount, 40u);
    std::set<uint32_t> sels;
    for (uint32_t i = 0; i < kSelectorCount; i++) CHECK(sels.insert(kSelectors[i].sel).second);
    for (uint32_t s = 0; s <= 8; s++) CHECK(sels.count(s) == 1);
    CHECK(sels.count(21) && sels.count(22) && sels.count(23) && sels.count(30));
    for (uint32_t s = 100; s <= 114; s++) CHECK(sels.count(s) == 1);
    // Additive VCN 4.0.2 selectors: 120..125 (decode), 126/127 (arena/bulk), 130/131 (dynamic GPUVM BOs).
    for (uint32_t s = 120; s <= 127; s++) CHECK(sels.count(s) == 1);
    CHECK(sels.count(PHXN_SEL_VCN_BO) == 1 && PHXN_SEL_VCN_BO == 130u);
    CHECK(sels.count(PHXN_SEL_VCN_BO_IO) == 1 && PHXN_SEL_VCN_BO_IO == 131u);
    // Item #77: the in-kernel one-shot boot bring-up. Additive, root-only, NOT behind phxdebug -- the whole point
    // is that a boot can come up without the debug selectors above ever being compiled in or gated on.
    CHECK(sels.count(PHXN_SEL_BOOT_BRINGUP) == 1);
    CHECK_EQ(PHXN_SEL_BOOT_BRINGUP, 128u);
    // Item #77 Stage 2: selector 129 is additive and root-only, also NOT behind phxdebug.
    CHECK(sels.count(PHXN_SEL_BOOT_FW_STAGE) == 1);
    CHECK_EQ(PHXN_SEL_BOOT_FW_STAGE, 129u);
}

static std::string repoFile(const char *rel);
static bool has(const std::string &text, const char *needle);
static std::string functionBody(const std::string &text, const char *signature);

// Selector 129 source contract: fixed kernel-side sequence, no caller-supplied address/opcode/path, status
// mapping to kIOReturnExclusiveAccess on a latched/duplicate refusal, and an unlocked 2 s settle.
static void testBootFwStageContract() {
    const std::string cl = repoFile("src/phxbringup/v2/PhxNativeClient.cpp");
    CHECK(!cl.empty());
    CHECK(has(cl, "case PHXN_SEL_BOOT_FW_STAGE: return doBootFwStage(a);"));
    const std::string stage = functionBody(cl, "IOReturn IOAccelPhxNativeClient::doBootFwStage(");
    CHECK(!stage.empty());
    CHECK(has(stage, "if (!privileged_) return kIOReturnNotPrivileged;"));
    CHECK(stage.find("if (!privileged_)") < stage.find("owner_->bootFwStage("));
    CHECK(has(stage, "a->scalarInputCount != 3 || a->scalarOutputCount != 8"));
    CHECK(has(stage, "a->structureInputDescriptor || a->structureOutputDescriptor"));
    CHECK(has(stage, "a->structureInputSize > PHXN_FWSTAGE_CHUNK_MAX"));
    CHECK(has(stage, "arg0 >= PHXN_FWSTAGE_ENTRY_COUNT"));
    CHECK(has(stage, "if (a->structureInputSize != 0) return kIOReturnBadArgument;"));
    CHECK(!has(stage, "debug_"));                 // available without the phxdebug boot-arg
    CHECK(!has(stage, "PHX_DEBUG_SELECTORS"));

    const std::string tables = repoFile("src/phxbringup/v2/PhxV2Tables.h");
    CHECK(!tables.empty());
    CHECK(has(tables, "{PHXN_SEL_BOOT_FW_STAGE, \"BOOT_FW_STAGE\"}"));
    CHECK(has(tables, "kSelectorCount == 40"));

    const std::string svc = repoFile("src/phxbringup/v2/PhxBringupService.cpp");
    CHECK(!svc.empty());
    const std::string boot = functionBody(svc, "IOReturn PhxBringup::bootFwStage(");
    CHECK(!boot.empty());
    CHECK(has(boot, "if (op == PHXN_FWSTAGE_OP_STATUS)"));
    CHECK(has(boot, "OSCompareAndSwap(0u, 1u, &fwStageBusy_)"));
    CHECK(has(boot, "fwStage_.stageChunk(arg0, arg1, bytes, len)"));
    CHECK(has(boot, "fwStage_.prelude()"));
    CHECK(has(boot, "fwStage_.loadEntry(arg0)"));
    CHECK(has(boot, "fwStage_.finalize()"));
    CHECK(has(boot, "if (s == phx::Status::Busy) return kIOReturnExclusiveAccess;"));
    const std::string delay = functionBody(svc, "void PhxBringup::FwStageHw::delayMs(");
    CHECK(!delay.empty());
    CHECK(has(delay, "phx_os_sleep_us"));
    CHECK(!has(delay, "mutex_lock"));
    CHECK(!has(delay, "GfxoffGuard"));
    const std::string toc = functionBody(svc, "phx::Status PhxBringup::FwStageHw::pspLoadToc(");
    CHECK(has(toc, "d->pspRaw(0x20u, w, out)"));
    const std::string tmr = functionBody(svc, "phx::Status PhxBringup::FwStageHw::pspSetupTmr(");
    CHECK(has(tmr, "d->pspRaw(0x5u, w, out)"));
    CHECK(has(tmr, "0x2u"));
    const std::string core = repoFile("src/phxbringup/core/ip/fw_stage_bootstrap.cpp");
    CHECK(!core.empty());
    CHECK(has(core, "{\"gc_11_0_1_pfp.bin\",    256u,   2u,  0x000000u, 263168u}"));
    CHECK(has(core, "{\"gc_11_0_1_rlc.bin\",    256u,   8u,  0x300000u, 25088u}"));
    CHECK(has(core, "if (latchedRefuse()) return Status::Busy;"));
}

// ---- 3. the audited backend fixes ------------------------------------------------------------------------------------
static std::string repoFile(const char *rel) {
    // __FILE__ is "tests/core/test_v2_abi_parity.cpp" (make runs from the repo root); walk up two directories.
    std::string f(__FILE__);          // "tests/core/test_v2_abi_parity.cpp" -> repo root
    for (int i = 0; i < 3; i++) {
        const size_t p = f.find_last_of('/');
        if (p == std::string::npos) { f = "."; break; }
        f = f.substr(0, p);
        if (f.empty()) { f = "."; break; }
    }
    f += "/";
    f += rel;
    std::ifstream in(f);
    if (!in) return std::string();
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static bool has(const std::string &text, const char *needle) {
    return text.find(needle) != std::string::npos;
}

static void testBackendFixes() {
    const std::string b = repoFile("src/phxbringup/core/backend_iokit.cpp");
    CHECK(!b.empty());
    // 1. IOSleep is milliseconds: the unit bug and its fix
    CHECK(!has(b, "IOSleep(us ? us : 1)"));
    CHECK(has(b, "IOSleep((us + 999) / 1000)"));
    CHECK(has(b, "if (us < 1000) { IODelay(us); return; }"));
    // 2. CTLTYPE_QUAD gets sysctl_handle_quad; 256 oid slots (KI-11); RD/RW honoured
    CHECK(has(b, "isInt ? sysctl_handle_int : sysctl_handle_quad"));
    CHECK(!has(b, "oid->oid_handler = sysctl_handle_int;"));
    CHECK(has(b, "static constexpr uint32_t kMaxSysctlOids = 256;"));
    CHECK(has(b, "struct sysctl_oid  *oids[kMaxSysctlOids];"));
    CHECK(!has(b, "oids[128]"));
    CHECK(has(b, "count > kMaxOids || c->nOids + count > kMaxOids"));
    CHECK(has(b, "sysctl OID table rejected: have %u, adding %u, max %u"));
    CHECK(has(b, "sysctl OID high-water %u/%u registered"));
    CHECK(has(b, "rdOnly ? CTLFLAG_RD : CTLFLAG_RW"));
    // 3. the import error path unprepares before it releases
    CHECK(has(b, "md->complete();\n        md->release();"));
    // 4. the STUB macro: UInt32 CAS, correct polarity, and no call site in the live paths
    CHECK(has(b, "static volatile UInt32 _hit = 0;"));
    CHECK(has(b, "if (OSCompareAndSwap(0, 1, &_hit))"));
    CHECK(!has(b, "OSCompareAndSwap(false, true, &_hit)"));
    // 5. guards
    CHECK(has(b, "if (!c || !c->mmio) return;"));
    CHECK(has(b, "reg >= c->mmioDwords"));
    CHECK(has(b, "if (c && c->ringBase)"));
    // 6. timer registry under ctxLock, stop with release/acquire
    CHECK(has(b, "__atomic_store_n(&t->stop, true, __ATOMIC_RELEASE)"));
    CHECK(has(b, "__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)"));
    CHECK(has(b, "IOLockLock(c->ctxLock);\n        for (uint32_t i = 0; i < c->nTimers; i++)"));
    // 7. the boot_args offsets the staged probeUmaReadOnly reads
    CHECK(has(b, "args + 1032"));
    CHECK(has(b, "args + 1036"));
    CHECK(has(b, "args + 1040"));
    // no unwired primitive: the macro is defined and never used
    CHECK(!has(b, "PHX_OS_STUB(\""));
}

static int countOf(const std::string &text, const char *needle) {
    int n = 0;
    for (size_t p = text.find(needle); p != std::string::npos; p = text.find(needle, p + 1)) n++;
    return n;
}

// The body of the function whose signature contains `signature`, from its opening brace to its matching close.
static std::string functionBody(const std::string &text, const char *signature) {
    const size_t p = text.find(signature);
    if (p == std::string::npos) return std::string();
    const size_t b = text.find('{', p);
    if (b == std::string::npos) return std::string();
    int depth = 0;
    for (size_t i = b; i < text.size(); i++) {
        if (text[i] == '{') depth++;
        else if (text[i] == '}' && --depth == 0) return text.substr(b, i - b + 1);
    }
    return std::string();
}

// ---- 4. the RADV VK_TIMEOUT root causes, asserted as structural properties of kernel-only code -----------------
// RC1 (0-byte FLUSH_LINE), RC2 (TLB invalidation on every bound map/unmap/free) and RC3/RC4 (no phantom map,
// `used` snapshotted under gpuLock) live in PhxBringupService.cpp / PhxNativeClient.cpp, which only compile in
// the kernel. Like the backend fixes above, a revert must fail this test.
static void testV2VmFixes() {
    const std::string svc = repoFile("src/phxbringup/v2/PhxBringupService.cpp");
    CHECK(!svc.empty());
    // RC2: mapSys / mapUma / unmapRange each flush the bound context after the table write, under gpuLock.
    struct Case { const char *sig, *write; };
    const Case cases[] = {
        {"bool PhxBringup::mapSys(", "s->mapPages("},
        {"bool PhxBringup::mapUma(", "s->mapEncoded("},
        {"bool PhxBringup::unmapRange(", "s->unmap("},
    };
    for (const Case &c : cases) {
        const std::string body = functionBody(svc, c.sig);
        CHECK(!body.empty());
        CHECK(has(body, "phx_os_mutex_lock(gpuLock_)"));
        CHECK(has(body, c.write));
        CHECK(has(body, "if (s->hw) (void)phx::vm::tlbFlush(os_, s->hw);"));
        CHECK(body.find(c.write) < body.find("phx::vm::tlbFlush"));
        CHECK(body.find("phx::vm::tlbFlush") < body.find("phx_os_mutex_unlock(gpuLock_)"));
    }
    // RC2, vmidFree: capture hw, release, flush, THEN clear the tables.
    const std::string vf = functionBody(svc, "void PhxBringup::vmidFree(");
    CHECK(!vf.empty());
    CHECK(has(vf, "const uint32_t hw = spaces_[ctxHandle - 1].hw;"));
    CHECK(has(vf, "lender_.release(ctxHandle);"));
    CHECK(has(vf, "if (hw) (void)phx::vm::tlbFlush(os_, hw);"));
    CHECK(has(vf, "spaces_[ctxHandle - 1].resetTables();"));
    CHECK(vf.find("const uint32_t hw") < vf.find("lender_.release"));
    CHECK(vf.find("lender_.release") < vf.find("phx::vm::tlbFlush"));
    CHECK(vf.find("phx::vm::tlbFlush") < vf.find("resetTables"));

    // RC4: spacePrepare snapshots used under gpuLock and hands the snapshot to prepareRange.
    const std::string sp = functionBody(svc, "phx::Status PhxBringup::spacePrepare(");
    CHECK(!sp.empty());
    CHECK(has(sp, "phx_os_mutex_lock(gpuLock_);"));
    CHECK(has(sp, "const uint32_t usedNow = s->usedTables();"));
    CHECK(has(sp, "s->prepareRange(va & phx::vm::kVaMask, bytes, usedNow)"));
    CHECK(sp.find("s->usedTables()") < sp.find("s->prepareRange("));

    // RC3: doGemVa refuses MAP before the GPU is ready, so table_.map can never record an unbacked range.
    const std::string cl = repoFile("src/phxbringup/v2/PhxNativeClient.cpp");
    CHECK(!cl.empty());
    const std::string gv = functionBody(cl, "IOReturn IOAccelPhxNativeClient::doGemVa(");
    CHECK(!gv.empty());
    // Item 265: the refusal keeps the same guard and now logs its sub-reason (gemVaRefusedLog) before returning.
    CHECK(has(gv, "if (v->operation == PHX_AMDGPU_VA_OP_MAP && !owner_->gpuReady()) {"));
    CHECK(has(gv, "return kIOReturnNotReady;"));
    CHECK(gv.find("!owner_->gpuReady()") < gv.find("table_.map("));
    CHECK(has(gv, "beginGemVa()"));
    CHECK(has(gv, "endGemVa()"));
}

// ---- 5. the startup-order and first-fault fixes, as structural properties of kernel-only code --------------------
static void testV2StartupFixes() {
    const std::string svc = repoFile("src/phxbringup/v2/PhxBringupService.cpp");
    CHECK(!svc.empty());
    const std::string start = functionBody(svc, "bool PhxBringup::start(");
    CHECK(!start.empty());
    // Sysctl registration is LAZY, from the first user client: a boot-collection kext starts before BSD, where
    // the debug node may not exist yet. start() must NOT register; newUserClient does, and the startup tool's
    // HELLO/QUERYINFO plus a debug.* read-back is the verification step.
    CHECK(!has(start, "registerSysctlsOnce();"));
    CHECK(start.find("__atomic_or_fetch(&startupFlags_, kStartupService") < start.find("registerService();"));
    const std::string nuc = functionBody(svc, "IOReturn PhxBringup::newUserClient(");
    CHECK(!nuc.empty());
    CHECK(has(nuc, "registerSysctlsOnce();"));
    CHECK(nuc.find("registerSysctlsOnce();") < nuc.find("PHXN_UC_TYPE"));
    // PM readiness is dual-queue adoption AND the DPM RANGE, not state=1 alone: build-36 acceptance measured
    // state=1 with dpm_min=dpm_max=0 before GFX IMU, and 800..2700 after adoption re-ran setup().
    CHECK(has(svc, "const uint32_t bothQueues = kStartupComputeQueue | kStartupGfxQueue;"));
    CHECK(has(svc, "if ((flagsNow & bothQueues) == bothQueues && pm.state == 1 && pm.dpmMin > 0 && pm.dpmMax > pm.dpmMin)"));
    CHECK(has(svc, "__atomic_or_fetch(&startupFlags_, kStartupPm"));
    CHECK(has(svc, "Var::WaitTimeouts"));
    // claim is once per boot: a retried claim succeeds without re-running matching over a live accelerator.
    // registerService() is void in the kernel SDK, so the observable claim evidence is the property plus the
    // kStartupClaimed bit (verified by the startup tool with a deadline), not a synchronous return value.
    CHECK(has(svc, "if (!OSCompareAndSwap(0, 1, &claimed_)) return kIOReturnSuccess;"));
    CHECK(has(svc, "pci_->registerService();"));
    CHECK(!has(svc, "if (!pci_->registerService())"));
    CHECK(has(svc, "__atomic_or_fetch(&startupFlags_, kStartupClaimed"));
    // adoption publishes its phase and never reinitializes a different geometry
    CHECK(has(svc, "qi ? kStartupGfxQueue : kStartupComputeQueue"));
    CHECK(has(svc, "if (r == phx::Status::Busy) {"));
    // the client's timed-out wait feeds the capture-once path
    const std::string cl = repoFile("src/phxbringup/v2/PhxNativeClient.cpp");
    CHECK(has(cl, "owner_->noteWaitTimeout(target, proc_selfpid());"));
    // the watchdog captures BEFORE the stage-1 kill, and retains rather than overwrites
    const std::string wd = repoFile("src/phxbringup/core/sched/watchdog.cpp");
    CHECK(has(wd, "captureFaultLocked(FaultReason::HangStage1, k, act[k].seq, 0, 1);"));
    CHECK(wd.find("captureFaultLocked(FaultReason::HangStage1") < wd.find("ops.killWaves(ops.ctx, a.vmid, false)"));
    const std::string fault = repoFile("src/phxbringup/core/sched/fault.cpp");
    CHECK(!fault.empty());
    // Publication: the snapshot (valid included) is written plainly ONLY under gpuLock; the lock-free reader
    // loads the separate release-published word. Nothing lock-free may touch fault.valid.
    CHECK(!has(fault, "__atomic_load_n(&fault.valid"));
    CHECK(!has(fault, "__atomic_store_n(&fault.valid"));
    CHECK(has(fault, "if (__atomic_load_n(&faultPublished, __ATOMIC_ACQUIRE) != 0)"));
    CHECK(has(fault, "fault.laterEvents++"));
    CHECK(has(fault, "__atomic_store_n(&faultPublished, 1u, __ATOMIC_RELEASE)"));
    // Exact attribution: same submission (pid), same generation, and the REAL fence re-checked under gpuLock.
    CHECK(has(fault, "if (c.fpid[slot] != pid || c.fgen[slot] != c.generation)"));
    CHECK(has(fault, "if (fence >= seq)"));
    CHECK(has(fault, "if (hangMs <= 0) captureFaultLocked(FaultReason::WaitTimeout, qi, seq, pid, 0);"));
    CHECK(has(fault, "const uint32_t qi = queueHoldingLocked(seq, &slot);"));
    // The generation is recorded with every submission (the Ticket's, re-checked at timeout).
    CHECK(has(repoFile("src/phxbringup/core/sched/submit.cpp"), "c.fgen[slot] = gen;"));
    // softReset snapshots BEFORE the hardware callback (and keeps the callback lock-free).
    const std::string sr = repoFile("src/phxbringup/core/sched/softreset.cpp");
    CHECK(!sr.empty());
    CHECK(sr.find("captureFaultLocked(FaultReason::SoftReset") < sr.find("ops.softReset(ops.ctx, &plan);"));
    // adoption is once per boot inside the scheduler too: same geometry is Ok, a different one is refused
    const std::string ring = repoFile("src/phxbringup/core/sched/ring.cpp");
    CHECK(has(ring, "return same ? Status::Ok : Status::Busy;"));
}

// ---- 6. RC1 at the source: no ranged flush with a literal 0 anywhere in the core -------------------------------
static void testCacheMaintAudit() {
    const std::string vm = repoFile("src/phxbringup/core/vm/gpuvm.cpp");
    CHECK(!vm.empty());
    CHECK(has(vm, "phx_os_cache_maint(os, PHX_OS_CACHE_FLUSH_LINE, p, kPtChunkBytes);"));
    CHECK_EQ(countOf(vm, "PHX_OS_CACHE_FLUSH_LINE, e, sizeof(uint64_t)"), 1);
    CHECK_EQ(countOf(vm, "PHX_OS_CACHE_FLUSH_LINE, pte, sizeof(uint64_t)"), 2);
    CHECK_EQ(countOf(vm, "PHX_OS_CACHE_FLUSH_LINE, &t[e], sizeof(uint64_t)"), 1);
    CHECK(!has(vm, "PHX_OS_CACHE_FLUSH_LINE, p + o, 0"));
    CHECK(!has(vm, "PHX_OS_CACHE_FLUSH_LINE, e, 0)"));
    CHECK(!has(vm, "PHX_OS_CACHE_FLUSH_LINE, pte, 0)"));
    CHECK(!has(vm, "PHX_OS_CACHE_FLUSH_LINE, &t[e], 0)"));
    const std::string io = repoFile("src/phxbringup/core/backend_iokit.cpp");
    const std::string sim = repoFile("src/phxbringup/core/backend_sim.cpp");
    CHECK(!io.empty()); CHECK(!sim.empty());
    CHECK(has(io, "(op == PHX_OS_CACHE_FLUSH_LINE || op == PHX_OS_CACHE_WB_INV) && bytes == 0) return 1;"));
    CHECK(has(sim, "const bool ranged = op == PHX_OS_CACHE_FLUSH_LINE || op == PHX_OS_CACHE_WB_INV;"));
    CHECK(has(sim, "if (ranged && bytes == 0)"));
}

// ---- 7. runtime capability renegotiation on an EXISTING connection, as a property of the kernel-only code ------
// e730: WindowServer's N48N connection was opened while debug.phx_surfshare was 0, so its Hello withheld
// PHXN_HELLO_F_SURFSHARE and no later connection is created. The userspace fix re-sends HELLO on that same
// connection. That is only safe if the kernel side is a pure re-read: doHello must consult the LIVE gate on every
// call and must touch no submission, registration or connection state. Likewise HELLO's answer must not be cached
// for selector 23: each gated op re-checks the gate, so a later HELLO cannot widen an already-open path.
static void testV2SurfaceShareRenegotiation() {
    const std::string cl = repoFile("src/phxbringup/v2/PhxNativeClient.cpp");
    CHECK(!cl.empty());
    const std::string hello = functionBody(cl, "IOReturn IOAccelPhxNativeClient::doHello(");
    CHECK(!hello.empty());
    // The advertised bit is derived from the live sysctl on THIS call, not from a cached capability.
    CHECK(has(hello, "owner_->surfShareEnabled()"));
    CHECK(::countOf(hello, "a->scalarInput[1]") > 0);
    CHECK(has(hello, "hello_ = true;"));
    // A repeated Hello is additive and reset-free: it must not touch Bo tables, VMIDs, submit-ticket rings,
    // the connection identity, or the scheduler. Those are the exact state a re-Hello could otherwise corrupt.
    CHECK(!has(hello, "table_"));
    CHECK(!has(hello, "spaces_"));
    CHECK(!has(hello, "connId_"));
    CHECK(!has(hello, "vmidFree"));
    CHECK(!has(hello, "ring"));
    CHECK(!has(hello, "recent"));
    CHECK(!has(hello, "submit"));
    // QUERYINFO reports the same live gate, so a client that reads flags/version can decide without probing.
    const std::string qi = functionBody(cl, "IOReturn IOAccelPhxNativeClient::doQueryInfo(");
    CHECK(!qi.empty());
    CHECK(::countOf(qi, "owner_->surfShareEnabled()") == 2);
    CHECK(has(qi, "PHXN_INFO_SURFSHARE"));
    CHECK(has(qi, "PHXN_SURF_SHARE_VERSION"));

    // Selector 23: the gate is re-read for EACH gated op, not frozen at Hello time.
    const std::string ss = repoFile("src/phxbringup/v2/PhxSurfaceShare.cpp");
    CHECK(!ss.empty());
    const std::string body = functionBody(ss, "IOReturn IOAccelPhxNativeClient::doSurfShare(");
    CHECK(!body.empty());
    CHECK(has(body, "gated && !owner_->surfShareEnabled()"));
    CHECK(has(body, "in.op == PHXN_SS_OP_EXPORT"));
    CHECK(has(body, "in.op == PHXN_SS_OP_IMPORT"));
    CHECK(has(body, "in.op == PHXN_SS_OP_ARM"));
    CHECK(has(body, "in.op == PHXN_SS_OP_COMPOSITE"));
    // Drain/query ops stay available while the gate is off; PRESENT is never a user call.
    CHECK(has(body, "in.op == PHXN_SS_OP_RELEASE || in.plane == 0"));
    CHECK(has(body, "case PHXN_SS_OP_PRESENT:"));
}

// ---- 8. the surface-version fence's consumer contract, as a property of the kernel-only code -------------------
// surfaceResolve() and surfaceDcnAcquire() must hand the display only a still-Composited version: newest() is
// inclusive of Presented (atLeast), and presentLatched() refuses a Presented frame, so a re-flip of an unchanged
// buffer would otherwise arm a doomed DCN latch (phxfb_zc_present_refused) instead of reporting no present. The
// ARM op must also advance the fence like READY/COMPOSITE/RESOLVE/PRESENT/DCN_ACQUIRE, and COMPOSITE must retry
// a transient Producing once (bounded wait) instead of orphaning the Ready slot.
static void testV2SurfaceReadyContract() {
    const std::string ss = repoFile("src/phxbringup/v2/PhxSurfaceShare.cpp");
    CHECK(!ss.empty());

    const std::string res = functionBody(ss, "phx::Status PhxBringup::surfaceResolve(");
    CHECK(!res.empty());
    CHECK(has(res, "if (st != phx::sched::SurfState::Composited)"));
    CHECK(has(res, "return phx::Status::NotReady;"));

    const std::string dcn = functionBody(ss, "phx::Status PhxBringup::surfaceDcnAcquire(");
    CHECK(!dcn.empty());
    CHECK(has(dcn, "st == phx::sched::SurfState::Composited &&"));

    const std::string comp = functionBody(ss, "phx::Status PhxBringup::surfaceComposite(");
    CHECK(!comp.empty());
    CHECK(has(comp, "surfaces_.wait(surfaceID, plane, seq, 5000000ull)"));
    CHECK(has(comp, "surfaces_.composited(surfaceID, plane, seq, actorConnId, now2)"));

    const std::string arm = functionBody(ss, "case PHXN_SS_OP_ARM:");
    CHECK(!arm.empty());
    CHECK(has(arm, "owner_->surfaceReady().advance(now);"));
}

// ---- 5. the Stage 3B live-bringup fixes, asserted against the kernel-only source -------------------------------
// Selector 125 op=2/op=3 must accept a zero-size, NON-NULL structureInput: IOKit points structureInput into the
// Mach IPC buffer even when structureInputSize == 0, so the old `|| a->structureInput` term rejected every call
// with kIOReturnBadArgument. VCN_CTX CREATE must not read the GCVM VmidLender identity (sp->hw), which is always 0
// for a VCN-only client; the Device assigns its own MMHUB VMID 8..15 instead.
static void testVcnStage3BFixes() {
    const std::string cl = repoFile("src/phxbringup/v2/PhxNativeClient.cpp");
    CHECK(!cl.empty());

    const std::string stage = functionBody(cl, "IOReturn IOAccelPhxNativeClient::doVcnStageFw(");
    CHECK(!stage.empty());
    CHECK(has(stage, "if (a->structureInputDescriptor) return kIOReturnBadArgument;"));
    CHECK(has(stage, "else if (a->structureInputSize != 0)"));
    CHECK(!has(stage, "a->structureInputSize != 0 || a->structureInput"));
    CHECK(!has(stage, "structureInputSize != 0 ||"));

    const std::string ctx = functionBody(cl, "IOReturn IOAccelPhxNativeClient::doVcnCtx(");
    CHECK(!ctx.empty());
    CHECK(has(ctx, "ensureVmid()"));
    CHECK(has(ctx, "info.vmid = 0"));
    CHECK(!has(ctx, "info.vmid = sp->hw"));
    CHECK(!has(ctx, "sp->hw <"));
    CHECK(!has(ctx, "sp->hw >="));
    CHECK(has(ctx, "sp->rootPhys"));
}

// Stage 3E D3: the DPG boot must select DPG mode in UVD_POWER_STATUS (0x105) and then prove the VCPU woke up with
// a 64-dword ringtest before reporting Ok. The old non-DPG path (`pwr & ~0x103u`) and a boot that returned Ok
// without consuming the ring both fail this test, so a revert is caught offline.
static void testVcnDpgBootContract() {
    const std::string svc = repoFile("src/phxbringup/v2/PhxBringupService.cpp");
    CHECK(!svc.empty());
    const std::string pu = functionBody(svc, "phx::Status PhxBringup::VcnHw::powerUp(");
    CHECK(!pu.empty());
    // vcn_v4_0_start_dpg_mode(): STALL_DPG | UVD_PG_MODE | UVD_PG_EN, never the non-DPG clear that left 0x0.
    CHECK(!has(pu, "pwr & ~0x103u"));
    CHECK(has(pu, "if (!wr(pwrReg, (pwr & ~0x3u) | 1u)) return fail();"));
    CHECK(has(pu, "pwr |= (1u << 2) | (1u << 8);"));
    // The post-boot VCPU ringtest (Stage 5A): a 64-dword END/NO_OP frame placed RELATIVE to the live RPTR,
    // WPTR = (start + 64) & mask, then a bounded poll for that target. A hardcoded rptr==64 poll is a false
    // positive when a previous wedged run already left RPTR at 64 with the VCPU halted.
    CHECK(has(pu, "ring[(start + i) & mask] = i == 0 ? 0x1u : 0x0u;"));
    CHECK(has(pu, "const uint32_t target = (start + 64u) & mask;"));
    CHECK(has(pu, "if (!wr(wptrReg, target)) return fail();"));
    CHECK(has(pu, "pollReg(rptrReg, 0xFFFFFFFFu, target, 1000000u"));
    CHECK(!has(pu, "pollReg(rptrReg, 0xFFFFFFFFu, 64u, 1000000u"));
    CHECK(has(pu, "bootWptr_ = target;"));
    CHECK(pu.find("kUvdRbRptr") < pu.rfind("return phx::Status::Ok;"));
    CHECK(pu.find("bootWptr_ = target;") < pu.rfind("return phx::Status::Ok;"));
    CHECK(pu.find("return fail();") < pu.rfind("return phx::Status::Ok;"));

    // A clean DPG stop matches Linux vcn_v4_0_stop_dpg_mode() verbatim: set FW_QUEUE_DPG_HOLD_OFF in
    // fw_shared->sq.queue_mode (byte 1 = 2u << 8), clear ONLY UVD_PG_MODE_MASK (bit 2, 0x4u) while preserving
    // bit 0 and UVD_PG_EN (bit 8), and never execute non-DPG soft-reset RMW on gated DPG tiles.
    const std::string ds = functionBody(svc, "bool PhxBringup::VcnHw::dpgStop(");
    CHECK(!ds.empty());
    CHECK(has(ds, "pwrBefore & ~0x4u"));
    CHECK(!has(ds, "pwr & ~0x105u"));
    CHECK(!has(ds, "kSoftResetLmi"));
    CHECK(!has(ds, "ok = ok &&"));
    const std::string pd = functionBody(svc, "phx::Status PhxBringup::VcnHw::powerDown(");
    CHECK(!pd.empty());
    CHECK(has(pd, "sq | (2u << 8)"));   // FW_QUEUE_DPG_HOLD_OFF in queue_mode (byte 1)
    CHECK(!has(pd, "sq | 2u)"));
    CHECK(pd.find("sq | (2u << 8)") < pd.find("dpgStop()"));
}

int main() {
    testNvrmEscape();
    testStatusMapping();
    testSysctlTable();
    testSysctlDefaults();
    testSysctlRegistration();
    testPropTable();
    testSelectorTable();
    testBootFwStageContract();
    testBackendFixes();
    testV2VmFixes();
    testV2StartupFixes();
    testCacheMaintAudit();
    testV2SurfaceShareRenegotiation();
    testV2SurfaceReadyContract();
    testVcnStage3BFixes();
    testVcnDpgBootContract();
    fprintf(stderr, "test_v2_abi_parity: OK\n");
    return 0;
}
