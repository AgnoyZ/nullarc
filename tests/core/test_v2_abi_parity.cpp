// SPDX-License-Identifier: MIT
// test_v2_abi_parity.cpp — the v2 shell's tables against the live 4A5DC6E3 (G2, ASan + UBSan).
//
// Three kinds of check, all offline:
//   1. ABI: every phxn_* struct size, every selector number, the NVRMSurfShareEsc escape and the telemetry ABI
//      version are what PhxNativeABI.h / PhxTelemetry.h say, and phx::v2::statusToIor() is total.
//   2. Tables: the sysctl table carries EVERY live debug.phx* name (61) plus the 4 v2 observables, with the live
//      types, read-only flags and defaults; the IORegistry table carries every live key, with phx-build=35 and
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
static_assert(PHXN_SEL_TOPOLOGY == 30, "topology");
static_assert(PHXN_SEL_DBG_SMU == 100 && PHXN_SEL_DBG_PSP_RING == 101 && PHXN_SEL_DBG_VRAM_READ == 102 &&
              PHXN_SEL_DBG_PSP_SUBMIT == 103 && PHXN_SEL_DBG_FW_STAGE == 104 && PHXN_SEL_DBG_PSP_LOADIPFW == 105 &&
              PHXN_SEL_DBG_PSP_CTL == 106 && PHXN_SEL_DBG_PSP_RAW == 107 && PHXN_SEL_DBG_WRITE_REG == 108 &&
              PHXN_SEL_DBG_VRAM_WRITE == 109 && PHXN_SEL_DBG_DOORBELL == 110 && PHXN_SEL_DBG_SYSMEM == 111 &&
              PHXN_SEL_DBG_ADOPTQ == 112 && PHXN_SEL_DBG_CLAIM == 113, "debug selectors 100..113");
static_assert(PHXN_ABI_VERSION == 1 && PHXN_ABI_MINOR == 12, "ABI 1.12");
static_assert(kKextBuild == 35, "phx-build 35");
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
static void testSysctlTable() {
    CHECK_EQ(kSysctlCount, 65u);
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
    CHECK_EQ(phx, 63u);                               // 59 live + 4 v2
    CHECK_EQ(ro, 53u);
    CHECK_EQ(quads, 10u);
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
                              "phx_mem_peak", "phx_s4_saves", "phx_s4_restores"};
    for (const char *q : quadNames) {
        bool seen = false;
        for (uint32_t j = 0; j < kSysctlCount; j++)
            if (std::strcmp(kSysctls[j].name, q) == 0) { seen = true; CHECK_EQ(kSysctls[j].type, 'q'); }
        CHECK(seen);
    }
}

static const SysctlSpec *spec(const char *name) {
    for (uint32_t i = 0; i < kSysctlCount; i++)
        if (std::strcmp(kSysctls[i].name, name) == 0) return &kSysctls[i];
    return nullptr;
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
    // a table that does not fit must be refused WHOLE (the backend's capacity check)
    phx_os_sysctl_def tooMany[200];
    for (uint32_t i = 0; i < 200; i++) { tooMany[i] = defs[0]; tooMany[i].name = "x"; }
    CHECK_EQ((int)phx_os_sysctl_register(os, tooMany, 200), 1);
    CHECK_EQ(phx_os_sim_sysctl_count(os), kSysctlCount);   // nothing was added
    phx_os_ctx_destroy(os);
}

static void testPropTable() {
    CHECK_EQ(kPropCount, 27u);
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
    CHECK(std::strcmp(kStage, "V2") == 0);
}

static void testSelectorTable() {
    CHECK_EQ(kSelectorCount, 26u);
    std::set<uint32_t> sels;
    for (uint32_t i = 0; i < kSelectorCount; i++) CHECK(sels.insert(kSelectors[i].sel).second);
    for (uint32_t s = 0; s <= 8; s++) CHECK(sels.count(s) == 1);
    CHECK(sels.count(21) && sels.count(22) && sels.count(30));
    for (uint32_t s = 100; s <= 113; s++) CHECK(sels.count(s) == 1);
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
    // 2. CTLTYPE_QUAD gets sysctl_handle_quad; 128 oid slots; RD/RW honoured
    CHECK(has(b, "isInt ? sysctl_handle_int : sysctl_handle_quad"));
    CHECK(!has(b, "oid->oid_handler = sysctl_handle_int;"));
    CHECK(has(b, "struct sysctl_oid  *oids[128];"));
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

int main() {
    testNvrmEscape();
    testStatusMapping();
    testSysctlTable();
    testSysctlDefaults();
    testSysctlRegistration();
    testPropTable();
    testSelectorTable();
    testBackendFixes();
    fprintf(stderr, "test_v2_abi_parity: OK\n");
    return 0;
}
