// SPDX-License-Identifier: MIT
// test_vcn_stage5a.cpp — Stage 5A source-level invariants for the four offline kernel fixes:
//   1. VcnHw::dpgStop() must force the whole VCPU/LMI teardown without `ok = ok && ...` short-circuiting.
//   2. VcnHw::powerUp()'s post-boot ringtest must be relative to the live RPTR, never a hardcoded rptr==64 poll.
//   3. VcnHw::programMmhubVmid() must release ENG0_SEM (0x1A751) with wrRaw (zero readback).
//   4. VcnHw::initMmhubOnce() must program the full Linux mmhub_v3_0_1_gart_enable register set.
// These are text assertions on the shipped shell because VcnHw is nested in the IOKit service and cannot be
// instantiated in a host test; the numeric register contracts are covered by test_vcn_ring.
#include <cstdio>
#include <string>

#include "os_sim_harness.h"

static std::string sourcePath(const char *rel) {
    const std::string file = __FILE__;
    const size_t slash = file.find_last_of('/');
    const std::string dir = slash == std::string::npos ? std::string(".") : file.substr(0, slash);
    return dir + "/../../" + rel;
}

static std::string readAll(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        fprintf(stderr, "test_vcn_stage5a: cannot open %s\n", path.c_str());
        return std::string();
    }
    std::string s;
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

static bool has(const std::string &s, const char *needle) { return s.find(needle) != std::string::npos; }

// The brace-balanced body of the first function whose signature contains `sig`.
static std::string bodyOf(const std::string &src, const char *sig) {
    const size_t at = src.find(sig);
    if (at == std::string::npos) return std::string();
    const size_t open = src.find('{', at);
    if (open == std::string::npos) return std::string();
    int depth = 0;
    for (size_t i = open; i < src.size(); i++) {
        if (src[i] == '{') depth++;
        else if (src[i] == '}' && --depth == 0) return src.substr(open, i - open + 1);
    }
    return std::string();
}

int main() {
    const std::string src = readAll(sourcePath("src/phxbringup/v2/PhxBringupService.cpp"));
    CHECK(!src.empty());

    // Fix 1: dpgStop forces teardown unconditionally; the log line is always emitted.
    const std::string stop = bodyOf(src, "PhxBringup::VcnHw::dpgStop");
    CHECK(!stop.empty());
    CHECK(!has(stop, "ok = ok &&"));            // the wedge bug: no short-circuit chain
    CHECK(!has(stop, "ok && "));
    CHECK(has(stop, "if (!cleanIdle)"));        // forced branch exists
    CHECK(has(stop, "pwr & ~0x105u"));          // DPG selection bits cleared
    CHECK(has(stop, "pollReg(phx_vcn40::reg1(phx_vcn40::kUvdLmiStatus)"));
    CHECK(has(stop, "phx_vcn40::kSoftResetLmiUmc"));
    CHECK(has(stop, "phx_vcn40::kSoftResetLmi)"));
    CHECK(has(stop, "dpgStop clean=%d rptr=%u wptr=%u status=0x%08x pwr=0x%08x"));

    // Fix 2: the ringtest is relative to the live RPTR; no hardcoded 64-dword poll target.
    const std::string up = bodyOf(src, "PhxBringup::VcnHw::powerUp");
    CHECK(!up.empty());
    CHECK(has(up, "const uint32_t target = (start + 64u) & mask;"));
    CHECK(has(up, "const uint32_t start = rptr0 & mask;"));
    // DPG mode power-gates the VCN core tile until wptrReg = target wakes it, so a pre-kick UVD_VCPU_CNTL read of
    // 0xFFFFFFFF is EXPECTED on a healthy boot. Only RPTR validity may fail the boot before the kick; the relative
    // ringtest is the authoritative VCPU liveness proof and vcpuCntl is logged as diagnostics only.
    CHECK(has(up, "if (rptr0 >= ringDwords_)"));
    CHECK(!has(up, "vcpuCntl == 0xFFFFFFFFu"));
    CHECK(has(up, "vcpu=0x%08x"));              // still logged, before and after the ringtest
    CHECK(has(up, "bootWptr_ = target;"));
    CHECK(!has(up, ", 64u, 1000000u"));         // the stale-rptr false positive
    CHECK(has(up, "initMmhubOnce()"));          // Fix 4 is wired into the power-up path

    // Fix 3: ENG0_SEM is acquired by polling and released only with wrRaw (zero readback).
    const std::string prog = bodyOf(src, "PhxBringup::VcnHw::programMmhubVmid");
    CHECK(!prog.empty());
    CHECK(has(prog, "pollReg(kMmhubInvEng0Sem, 1u, 1u, 10000u, &last)"));
    CHECK(has(prog, "wrRaw(kMmhubInvEng0Sem, 0)"));
    CHECK(!has(prog, "wr(kMmhubInvEng0Sem"));   // any readback write would re-acquire the semaphore

    // Fix 4: initMmhubOnce programs the complete Linux mmhub_v3_0_1_gart_enable set.
    const std::string init = bodyOf(src, "PhxBringup::VcnHw::initMmhubOnce");
    CHECK(!init.empty());
    static const char *const kRegs[] = {
        "kMmhubAgpBase",       "kMmhubAgpTop",          "kMmhubAgpBot",         "kMmhubSysAperLow",
        "kMmhubSysAperHigh",   "kMmhubInvEng0RangeLo",  "kMmhubInvEng0RangeHi", "kMmhubIdentAperLowLo",
        "kMmhubIdentAperLowHi", "kMmhubIdentAperHighLo", "kMmhubIdentAperHighHi", "kMmhubIdentAperPhysLo",
        "kMmhubIdentAperPhysHi", "kMmhubMxL1TlbCntl",    "kMmhubL2Cntl",         "kMmhubL2Cntl2",
    };
    for (const char *reg : kRegs) CHECK(has(init, reg));
    CHECK(has(init, "wrRaw(kMmhubInvEng0Sem, 0)"));
    CHECK(has(init, "mmhubInited_"));
    CHECK(!has(init, "kMmhubInvEng16"));        // never touches the display zero-copy engine
    // MMHUB survives a normal VCN idle power-down: keep the flag, but still release ENG0_SEM on every powerUp().
    CHECK(has(init, "if (mmhubInited_) return wrRaw(kMmhubInvEng0Sem, 0);"));
    const std::string down = bodyOf(src, "PhxBringup::VcnHw::powerDown");
    CHECK(!down.empty());
    CHECK(!has(down, "mmhubInited_ = false"));
    CHECK(has(src, "vcnHw_.onSystemSuspend();"));   // only the system suspend path re-arms the full init

    // Device::wait() calls logTimeoutDiag before recover(), and the Backend hook exists.
    const std::string dev = readAll(sourcePath("src/phxbringup/core/vcn/vcn_device.cpp"));
    CHECK(!dev.empty());
    const size_t diag = dev.find("backend_->logTimeoutDiag(");
    const size_t rec = dev.find("recover();", diag == std::string::npos ? 0 : diag);
    CHECK(diag != std::string::npos);
    CHECK(rec != std::string::npos && diag < rec);

    printf("test_vcn_stage5a: OK\n");
    return 0;
}
