// SPDX-License-Identifier: MIT
// test_sysctl_oid_capacity.cpp — KI-11 / Wave 8 W8-K1 offline regression: the per-context sysctl OID table
// capacity is 256 and every PhxBringup v2 sysctl table fits, including the final 7-row PM power-limit/STAPM
// table that the former 128-slot cap dropped whole.
//
// What this test pins:
//   1. The capacity contract in backend_iokit.cpp: kMaxSysctlOids = 256 (static_assert), oids[kMaxSysctlOids],
//      whole-table capacity refusal with a loud overflow log, and the 75% high-water diagnostic.
//   2. The mirror in backend_sim.cpp (kSysctlCap = 256) so the offline OS contract measures the same bound.
//   3. The total registered OID demand across all PhxBringup v2 tables:
//        71 base (kSysctls) + 1 phx_surfshare + 19 power-notify + 15 VCN + 4 VCN-GPUVM + 16 GFXOFF
//        + 1 phx_pm_gfx_min + 7 PM power-limit/STAPM + 5 SMU13 throttler diagnostics = 139 rows.
//      The table-size literals and all seven PM power-limit/STAPM names are cross-checked against
//      PhxBringupService.cpp so the mirror cannot silently drift.
//   4. Through the simulator backend, all 13 registration calls return 0 and the count reaches 181 (Item 265 adds
//      33 read-only hang/reset/device-lost rows in three tables: 12 + 12 + 9; Item 267 adds 9 read-only SMU13
//      STT/power telemetry rows) with zero dropped tables; a fresh context still accepts the 75 remaining slots
//      and refuses the 76th whole.
//   5. kKextBuild stays 36.
#include "os_sim_harness.h"
#include "PhxV2Tables.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

using namespace phx;
using namespace phx::test;
using namespace phx::v2;

// Mirrors backend_iokit.cpp kMaxSysctlOids and backend_sim.cpp kSysctlCap.
static constexpr uint32_t kMaxSysctlOids = 256;

static_assert(kKextBuild == 36, "phx-build 36");
static_assert(kMaxSysctlOids == 256, "KI-11: per-context sysctl OID capacity is 256");

// Group sizes, mirroring the registration calls in PhxBringupService.cpp.
static constexpr uint32_t kBaseOids      = kSysctlCount;   // 71 (61 live + 10 v2 observables)
static constexpr uint32_t kGateOids      = 1;              // phx_surfshare
static constexpr uint32_t kPowerNotify   = 19;
static constexpr uint32_t kVcnOids       = 15;
static constexpr uint32_t kVcnGpuVmOids  = 4;
static constexpr uint32_t kGfxoffOids    = 16;
static constexpr uint32_t kPmGfxMinOids  = 1;
static constexpr uint32_t kPmPowerLimit  = 7;
static constexpr uint32_t kPmThrottlerDiag = 5;   // Wave 9A: SMU13 ThrottlerStatus diagnostics
static constexpr uint32_t kPmSttTelemetry = 9;    // Item 267: read-only SMU13 STT/power telemetry rows
static constexpr uint32_t kHangTelemetry1 = 12;   // Item 265 P1: first-fault rows 1 (ids/seq/fence)
static constexpr uint32_t kHangTelemetry2 = 12;   // Item 265 P1: first-fault rows 2 (regs + reset liveness)
static constexpr uint32_t kHangTelemetry3 = 9;    // Item 265 P1: reset outcome + device-lost rows
static constexpr uint32_t kHangTelemetry  = kHangTelemetry1 + kHangTelemetry2 + kHangTelemetry3;   // 33
static constexpr uint32_t kTotalOidRows  =
    kBaseOids + kGateOids + kPowerNotify + kVcnOids + kVcnGpuVmOids + kGfxoffOids + kPmGfxMinOids +
    kPmPowerLimit + kPmThrottlerDiag + kPmSttTelemetry + kHangTelemetry;
static constexpr uint32_t kOidHeadroom   = kMaxSysctlOids - kTotalOidRows;   // 75

static_assert(kBaseOids == 71, "base sysctl table is 71 rows");
static_assert(kTotalOidRows == 181, "172 + 9 Item 267 SMU13 STT telemetry rows = 181");
static_assert(kTotalOidRows <= kMaxSysctlOids, "all PhxBringup v2 tables fit in kMaxSysctlOids");
static_assert(kOidHeadroom >= 64, "at least 64 future OID slots remain as headroom");
static_assert(kOidHeadroom == 75, "Item 267: 256 - 181 = 75 slots of headroom");

static const char *const kGateNames[] = {"phx_surfshare"};

static const char *const kPowerNotifyNames[] = {
    "phx_pm_notify_schema",          "phx_pm_notify_session",
    "phx_pm_notify_total",           "phx_pm_notify_first_tickc",
    "phx_pm_notify_first_ticka",     "phx_pm_willsleep",
    "phx_pm_willsleep_accept",       "phx_pm_willsleep_duplicate",
    "phx_pm_willsleep_drain",        "phx_pm_willsleep_accept_tickc",
    "phx_pm_willsleep_accept_ticka", "phx_pm_didwake",
    "phx_pm_didwake_resume",         "phx_pm_didwake_resume_failed",
    "phx_pm_didwake_duplicate",      "phx_pm_didwake_resume_tickc",
    "phx_pm_didwake_resume_ticka",   "phx_pm_didwake_duplicate_tickc",
    "phx_pm_didwake_duplicate_ticka",
};
static_assert(sizeof(kPowerNotifyNames) / sizeof(kPowerNotifyNames[0]) == kPowerNotify,
              "power-notify table is 19 rows");

static const char *const kVcnNames[] = {
    "phx_vcn_vt",           "phx_vcn_decodes",       "phx_vcn_errors",
    "phx_vcn_ctx_active",   "phx_vcn_power_ref",     "phx_vcn_resets",
    "phx_vcn_bulk_ops",     "phx_vcn_arena_ops",     "phx_vcn_last_step",
    "phx_vcn_copy_us",      "phx_vcn_auto_recover",  "phx_vcn_encodes",
    "phx_vcn_arena_source", "phx_vcn_copy_mode",     "phx_vcn_powerdown_mode",
};
static_assert(sizeof(kVcnNames) / sizeof(kVcnNames[0]) == kVcnOids, "VCN table is 15 rows");

static const char *const kVcnGpuVmNames[] = {
    "phx_vcn_gpuvm", "phx_vcn_gpuvm_bos", "phx_vcn_gpuvm_bytes", "phx_vcn_gpuvm_faults",
};
static_assert(sizeof(kVcnGpuVmNames) / sizeof(kVcnGpuVmNames[0]) == kVcnGpuVmOids,
              "VCN-GPUVM table is 4 rows");

static const char *const kGfxoffNames[] = {
    "phx_gfxoff",             "phx_gfxoff_ms",           "phx_gfxoff_state",
    "phx_gfxoff_refcount",    "phx_gfxoff_entries",      "phx_gfxoff_errors",
    "phx_gfxoff_sdma_ok",     "phx_gfxoff_wakes",        "phx_gfxoff_reason",
    "phx_gfxoff_entry_us",    "phx_gfxoff_sdma_f32",     "phx_gfxoff_sdma_cntl",
    "phx_gfxoff_sdma_cgcg",   "phx_gfxoff_sdma_status",  "phx_gfxoff_sdma_rb_cntl",
    "phx_gfxoff_sdma_unhalt",
};
static_assert(sizeof(kGfxoffNames) / sizeof(kGfxoffNames[0]) == kGfxoffOids, "GFXOFF table is 16 rows");

static const char *const kPmGfxMinNames[] = {"phx_pm_gfx_min"};

// KI-11: the 7 rows the 128-slot cap dropped whole.
static const char *const kPmPowerLimitNames[] = {
    "phx_pm_power_limit_mw",
    "phx_pm_power_limit_hold",
    "phx_pm_power_limit_applied",
    "phx_pm_power_limit_errors",
    "phx_pm_power_limit_rejected",
    "phx_pm_stapm_opn_mw",
    "phx_pm_stapm_cur_mw",
};
static_assert(sizeof(kPmPowerLimitNames) / sizeof(kPmPowerLimitNames[0]) == kPmPowerLimit,
              "PM power-limit/STAPM table is 7 rows");

// Wave 9A W9-GFXOFF: SMU13 ThrottlerStatus transient-vs-sustained diagnostics (read-only additive rows).
static const char *const kPmThrottlerDiagNames[] = {
    "phx_pm_throttler_mask_seen",
    "phx_pm_edc_gfx_count",
    "phx_pm_edc_gfx_consec",
    "phx_pm_edc_gfx_max_consec",
    "phx_pm_throttler_hard_count",
};
static_assert(sizeof(kPmThrottlerDiagNames) / sizeof(kPmThrottlerDiagNames[0]) == kPmThrottlerDiag,
              "PM throttler diagnostics table is 5 rows");

// Item 267: the 9 additive read-only SMU13 STT / power telemetry rows (SmuMetrics_t DriverIf 8).
static const char *const kPmSttTelemetryNames[] = {
    "phx_pm_skin_temp",
    "phx_pm_cur_temp",
    "phx_pm_device_state",
    "phx_pm_filter_alpha",
    "phx_pm_avg_socket_mw",
    "phx_pm_vdd_tdc",
    "phx_pm_soc_tdc",
    "phx_pm_vdd_edc",
    "phx_pm_soc_edc",
};
static_assert(sizeof(kPmSttTelemetryNames) / sizeof(kPmSttTelemetryNames[0]) == kPmSttTelemetry,
              "PM STT telemetry table is 9 rows");

// Item 265 P1: the 33 additive read-only hang / soft-reset / device-lost rows (three registration tables).
static const char *const kHangTelemetryNames[] = {
    "phx_hang_last_reason", "phx_hang_last_stage", "phx_hang_last_queue", "phx_hang_last_generation",
    "phx_hang_last_vmid", "phx_hang_last_pid", "phx_hang_last_ctx", "phx_hang_last_ib_dw",
    "phx_hang_last_wptr", "phx_hang_last_rptr", "phx_hang_last_seq", "phx_hang_last_fence",
    "phx_hang_last_ib_va", "phx_hang_last_vm_fault_addr", "phx_hang_last_grbm_status",
    "phx_hang_last_grbm_status2", "phx_hang_last_cp_stat", "phx_hang_last_rlc_stat",
    "phx_hang_last_vm_fault_status", "phx_hang_last_later_events", "phx_hang_last_resets",
    "phx_soft_reset_attempts", "phx_soft_reset_probe_ok", "phx_soft_reset_probe_fail",
    "phx_soft_reset_fail", "phx_soft_reset_last_ms", "phx_soft_reset_last_status",
    "phx_soft_reset_mes_ok", "phx_soft_reset_grbm_used", "phx_soft_reset_tlb_fail",
    "phx_soft_reset_retry_cap", "phx_device_lost", "phx_device_lost_reason",
};
static_assert(sizeof(kHangTelemetryNames) / sizeof(kHangTelemetryNames[0]) == kHangTelemetry,
              "Item 265 hang telemetry table is 33 rows");

static std::string repoFile(const char *rel) {
    std::string f(__FILE__);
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

static void testSourcesMatchMirror() {
    // backend_iokit.cpp: the capacity constant, the array, the whole-table refusal + loud overflow log and the
    // 75% high-water diagnostic must all be present; the old 128-slot array and cap must be gone.
    const std::string b = repoFile("src/phxbringup/core/backend_iokit.cpp");
    CHECK(!b.empty());
    CHECK(has(b, "static constexpr uint32_t kMaxSysctlOids = 256;"));
    CHECK(has(b, "static_assert(kMaxSysctlOids == 256, \"KI-11: per-context sysctl OID capacity is 256\");"));
    CHECK(has(b, "struct sysctl_oid  *oids[kMaxSysctlOids];"));
    CHECK(!has(b, "oids[128]"));
    CHECK(has(b, "static_assert(kMaxOids == kMaxSysctlOids, \"oids[] capacity must match kMaxSysctlOids\");"));
    CHECK(has(b, "count > kMaxOids || c->nOids + count > kMaxOids"));
    CHECK(has(b, "sysctl OID table rejected: have %u, adding %u, max %u"));
    CHECK(has(b, "sysctl OID high-water %u/%u registered"));
    CHECK(has(b, "kSysctlOidsWarnWater = (kMaxSysctlOids * 3u) / 4u"));

    // The simulator backend carries the same 256-slot bound so offline registration measures the kext's cap.
    const std::string sim = repoFile("src/phxbringup/core/backend_sim.cpp");
    CHECK(!sim.empty());
    CHECK(has(sim, "constexpr uint32_t kSysctlCap    = 256;"));
    CHECK(!has(sim, "constexpr uint32_t kSysctlCap    = 128;"));

    // PhxBringupService.cpp: every table-size literal and every registration call the mirror counts.
    const std::string svc = repoFile("src/phxbringup/v2/PhxBringupService.cpp");
    CHECK(!svc.empty());
    CHECK(has(svc, "phx_os_sysctl_register(os_, sysctlDefs_, kSysctlCount)"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, &gate, 1)"));
    CHECK(has(svc, "struct phx_os_sysctl_def pn[19];"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, pn, 19)"));
    CHECK(has(svc, "struct phx_os_sysctl_def vn[15];"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, vn, 15)"));
    CHECK(has(svc, "struct phx_os_sysctl_def gv[4];"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, gv, 4)"));
    CHECK(has(svc, "struct phx_os_sysctl_def gf[16];"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, gf, 16)"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, &row, 1)"));
    CHECK(has(svc, "struct phx_os_sysctl_def pl[7];"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, pl, 7)"));
    CHECK(has(svc, "struct phx_os_sysctl_def td[5];"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, td, 5)"));
    // Item 267: the additive read-only SMU13 STT / power telemetry table (9 rows, free function).
    CHECK(has(svc, "struct phx_os_sysctl_def st[9];"));
    CHECK(has(svc, "phx_os_sysctl_register(os_, st, 9)"));
    CHECK(has(svc, "registerPmSttTelemetrySysctls(os_)"));
    // Item 265 P1: the three additive hang telemetry tables (12 + 12 + 9 = 33 rows).
    CHECK_EQ(svc.find("struct phx_os_sysctl_def d[12];") != std::string::npos, true);
    CHECK_EQ(svc.find("struct phx_os_sysctl_def d[9];") != std::string::npos, true);
    CHECK_EQ(svc.find("phx_os_sysctl_register(os_, d, 12)") != std::string::npos, true);
    CHECK_EQ(svc.find("phx_os_sysctl_register(os_, d, 9)") != std::string::npos, true);
    for (const char *name : kPmPowerLimitNames) {
        CHECK(has(svc, name));
    }
    for (const char *name : kPmThrottlerDiagNames) {
        CHECK(has(svc, name));
    }
    for (const char *name : kPmSttTelemetryNames) {
        CHECK(has(svc, name));
    }
    for (const char *name : kHangTelemetryNames) {
        CHECK(has(svc, name));
    }
    // Exactly the 13 registration calls above (9 + 3 Item 265 tables + 1 Item 267 STT table). A new table added
    // without updating this mirror fails here.
    size_t calls = 0;
    for (size_t p = svc.find("phx_os_sysctl_register("); p != std::string::npos;
         p = svc.find("phx_os_sysctl_register(", p + 1))
        calls++;
    CHECK_EQ(calls, 13u);
    // the three new registration calls name the 12/12/9 literals: count them individually
    size_t calls12 = 0;
    for (size_t p = svc.find("phx_os_sysctl_register(os_, d, 12)"); p != std::string::npos;
         p = svc.find("phx_os_sysctl_register(os_, d, 12)", p + 1))
        calls12++;
    CHECK_EQ(calls12, 2u);
}

static int registerTable(phx_os_ctx *os, const char *const *names, uint32_t count, int64_t *var,
                         uint32_t *registered) {
    phx_os_sysctl_def defs[32];
    CHECK(count <= 32u);
    memset(defs, 0, sizeof(defs));
    for (uint32_t i = 0; i < count; i++) {
        defs[i].name = names[i];
        defs[i].type = PHX_OS_SYSCTL_TYPE_INT;
        defs[i].var = var;
        defs[i].desc = "oid-capacity-test";
        defs[i].flags = PHX_OS_SYSCTL_RD;
    }
    const int r = phx_os_sysctl_register(os, defs, count);
    if (r == 0) *registered += count;
    return r;
}

static void testAllPhxBringupTablesFit() {
    struct phx_os_pci_info info{};
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    int64_t var = 0;
    uint32_t registered = 0;

    // Base table: all 71 rows from PhxV2Tables.h, with their real types/flags.
    phx_os_sysctl_def base[kSysctlCount];
    memset(base, 0, sizeof(base));
    for (uint32_t i = 0; i < kSysctlCount; i++) {
        base[i].name = kSysctls[i].name;
        base[i].type = kSysctls[i].type == 'q' ? PHX_OS_SYSCTL_TYPE_QUAD : PHX_OS_SYSCTL_TYPE_INT;
        base[i].var = &var;
        base[i].desc = "PhxBringup v2";
        base[i].flags = kSysctls[i].rd ? PHX_OS_SYSCTL_RD : 0u;
    }
    CHECK_EQ((int)phx_os_sysctl_register(os, base, kSysctlCount), 0);
    registered = kSysctlCount;
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 71u);

    // The 7 additive registration calls from registerSysctlsOnce() / helpers, in exact source order.
    CHECK_EQ(registerTable(os, kGateNames, kGateOids, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 72u);

    CHECK_EQ(registerTable(os, kPowerNotifyNames, kPowerNotify, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 91u);

    CHECK_EQ(registerTable(os, kVcnNames, kVcnOids, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 106u);

    CHECK_EQ(registerTable(os, kVcnGpuVmNames, kVcnGpuVmOids, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 110u);

    CHECK_EQ(registerTable(os, kGfxoffNames, kGfxoffOids, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 126u);

    CHECK_EQ(registerTable(os, kPmGfxMinNames, kPmGfxMinOids, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 127u);

    // KI-11's exact casualty: this 7-row table overflowed the old 128-slot cap and was dropped whole.
    CHECK_EQ(registerTable(os, kPmPowerLimitNames, kPmPowerLimit, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 134u);

    // Wave 9A: the 5 SMU13 throttler diagnostic rows still fit comfortably inside the 256-slot cap.
    CHECK_EQ(registerTable(os, kPmThrottlerDiagNames, kPmThrottlerDiag, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 139u);
    // Item 265 P1: the 33 additive hang / soft-reset / device-lost rows in three tables (12 + 12 + 9).
    CHECK_EQ(registerTable(os, kHangTelemetryNames, kHangTelemetry1, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 151u);
    CHECK_EQ(registerTable(os, kHangTelemetryNames + kHangTelemetry1, kHangTelemetry2, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 163u);
    CHECK_EQ(registerTable(os, kHangTelemetryNames + kHangTelemetry1 + kHangTelemetry2, kHangTelemetry3, &var,
                           &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 172u);
    // Item 267: the 9 read-only SMU13 STT / power telemetry rows.
    CHECK_EQ(registerTable(os, kPmSttTelemetryNames, kPmSttTelemetry, &var, &registered), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), registered);
    CHECK_EQ(registered, 181u);
    CHECK_EQ(registered, kTotalOidRows);
    CHECK_EQ((int)kKextBuild, 36);
    CHECK(registered + kOidHeadroom == kMaxSysctlOids);

    // Use the exact remaining headroom (75 slots) in one call on the same context, then prove the next row is
    // refused whole and leaves the registry untouched (256 total).
    char extraNames[kOidHeadroom][16];
    phx_os_sysctl_def extra[kOidHeadroom];
    memset(extra, 0, sizeof(extra));
    for (uint32_t i = 0; i < kOidHeadroom; i++) {
        snprintf(extraNames[i], sizeof(extraNames[i]), "phx_fill_%u", i);
        extra[i].name = extraNames[i];
        extra[i].type = PHX_OS_SYSCTL_TYPE_INT;
        extra[i].var = &var;
        extra[i].desc = "headroom";
        extra[i].flags = PHX_OS_SYSCTL_RD;
    }
    CHECK_EQ((int)phx_os_sysctl_register(os, extra, kOidHeadroom), 0);
    CHECK_EQ(phx_os_sim_sysctl_count(os), kMaxSysctlOids);
    phx_os_sysctl_def overflow[1];
    memset(overflow, 0, sizeof(overflow));
    overflow[0].name = "phx_one_too_many";
    overflow[0].type = PHX_OS_SYSCTL_TYPE_INT;
    overflow[0].var = &var;
    overflow[0].desc = "overflow";
    overflow[0].flags = PHX_OS_SYSCTL_RD;
    CHECK_EQ((int)phx_os_sysctl_register(os, overflow, 1), 1);
    CHECK_EQ(phx_os_sim_sysctl_count(os), kMaxSysctlOids);   // whole-table refusal: nothing added
    phx_os_ctx_destroy(os);

    // A single table larger than the whole capacity is refused whole on a fresh context.
    os = phx_os_ctx_create(&info);
    CHECK(os);
    char bigNames[kMaxSysctlOids + 1][16];
    phx_os_sysctl_def big[kMaxSysctlOids + 1];
    memset(big, 0, sizeof(big));
    for (uint32_t i = 0; i <= kMaxSysctlOids; i++) {
        snprintf(bigNames[i], sizeof(bigNames[i]), "phx_big_%u", i);
        big[i].name = bigNames[i];
        big[i].type = PHX_OS_SYSCTL_TYPE_INT;
        big[i].var = &var;
        big[i].desc = "too big";
        big[i].flags = PHX_OS_SYSCTL_RD;
    }
    CHECK_EQ((int)phx_os_sysctl_register(os, big, kMaxSysctlOids + 1), 1);
    CHECK_EQ(phx_os_sim_sysctl_count(os), 0u);
    phx_os_ctx_destroy(os);
}

int main() {
    testSourcesMatchMirror();
    testAllPhxBringupTablesFit();
    printf("test_sysctl_oid_capacity: OK (%u/%u rows, headroom=%u, kKextBuild=%u, "
           "7 PM power-limit/STAPM + 5 SMU13 throttler-diag + 9 STT telemetry OIDs present, zero dropped tables)\n",
           (unsigned)kTotalOidRows, (unsigned)kMaxSysctlOids, (unsigned)kOidHeadroom,
           (unsigned)kKextBuild);
    return 0;
}
