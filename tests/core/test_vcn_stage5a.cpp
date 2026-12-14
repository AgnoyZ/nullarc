// SPDX-License-Identifier: MIT
// test_vcn_stage5a.cpp — Stage 5A/5F/5K source-level invariants for the offline kernel fixes:
//   1. VcnHw::dpgStop() must force the whole VCPU/LMI teardown without `ok = ok && ...` short-circuiting.
//   2. VcnHw::powerUp()'s post-boot ringtest must be relative to the live RPTR, never a hardcoded rptr==64 poll.
//   3. Stage 5K safe-MMHUB baseline (revert of Suspects A & B): programMmhubVmid() uses the classic readback-write
//      ENG0_SEM acquire/release; powerUp() performs NO ENG0_SEM write; kMmhubCtxCntlValue is 0x00000007.
//   4. The MMHUB-global init (initMmhubOnce / mmhubInited_) must be GONE: Stage 5F proved those global register
//      writes hard-reset the machine on VCN power-up. Only the per-VMID context program and logTimeoutDiag remain.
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

    // Fix 1 (updated Stage 11B): dpgStop matches Linux vcn_v4_0_stop_dpg_mode() verbatim without short-circuiting.
    // Clears ONLY UVD_PG_MODE (bit 2, 0x4u), preserving bit 0 & UVD_PG_EN (bit 8), and never touches non-DPG
    // soft-reset registers while DPG is active.
    const std::string stop = bodyOf(src, "PhxBringup::VcnHw::dpgStop");
    CHECK(!stop.empty());
    CHECK(!has(stop, "ok = ok &&"));            // no short-circuit chain
    CHECK(!has(stop, "ok && "));
    CHECK(has(stop, "pollReg(pwrReg, 0x3u, 0x1u"));
    CHECK(has(stop, "pwrBefore & ~0x4u"));      // ONLY UVD_PG_MODE_MASK cleared
    CHECK(!has(stop, "pwr & ~0x105u"));         // NEVER wipe bit 0 / UVD_PG_EN
    CHECK(!has(stop, "kSoftResetLmi"));         // NEVER run non-DPG soft-reset RMW on gated DPG tiles
    CHECK(has(stop, "dpgStop clean=%d"));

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
    CHECK(!has(up, "initMmhubOnce"));           // no MMHUB-global init in the power-up path
    CHECK(!has(up, "kMmhubInvEng0Sem"));        // Stage 5K: powerUp() performs no ENG0_SEM write at all

    // Stage 5K (Suspect A revert): the safe baseline acquires/releases ENG0_SEM with the readback write, exactly as
    // 117a83b did. No zero-readback helper exists anywhere in the shipped service.
    const std::string prog = bodyOf(src, "PhxBringup::VcnHw::programMmhubVmid");
    CHECK(!prog.empty());
    CHECK(has(prog, "wr(kMmhubInvEng0Sem, 1)"));
    CHECK(has(prog, "wr(kMmhubInvEng0Req, kMmhubInvReqBase | (1u << vmid))"));
    CHECK(has(prog, "pollReg(kMmhubInvEng0Ack, 1u << vmid, 1u << vmid, 100000u, &last)"));
    CHECK(has(prog, "wr(kMmhubInvEng0Sem, 0)"));
    CHECK(!has(src, "wrRaw"));                  // the raw helper and its callers are gone
    CHECK(!has(src, "writeRegRaw"));

    // Stage 5K (Suspect B revert): the per-VMID CNTL is the never-resetting safe baseline 0x00000007.
    const std::string ring = readAll(sourcePath("src/phxbringup/core/vcn/vcn_ring.h"));
    CHECK(!ring.empty());
    const size_t cntl = ring.find("kMmhubCtxCntlValue");
    CHECK(cntl != std::string::npos);
    const std::string cntlLine = ring.substr(cntl, ring.find(';', cntl) - cntl);
    CHECK(has(cntlLine, "0x00000007u"));
    CHECK(!has(cntlLine, "0x01FFFE07u"));

    // Fix 4 (Stage 5F): the MMHUB-global init is removed completely. Stage 5F proved that writing these registers
    // during VCN power-up hard-resets the platform (3/3 with the Stage 5A candidate, 0/3 on the pre-5A baseline).
    CHECK(!has(src, "initMmhubOnce"));
    CHECK(!has(src, "mmhubInited_"));
    CHECK(!has(src, "onSystemSuspend"));
    static const char *const kGlobalRegs[] = {
        "kMmhubAgpBase",       "kMmhubAgpTop",          "kMmhubAgpBot",         "kMmhubSysAperLow",
        "kMmhubSysAperHigh",   "kMmhubInvEng0RangeLo",  "kMmhubInvEng0RangeHi", "kMmhubIdentAperLowLo",
        "kMmhubIdentAperLowHi", "kMmhubIdentAperHighLo", "kMmhubIdentAperHighHi", "kMmhubIdentAperPhysLo",
        "kMmhubIdentAperPhysHi", "kMmhubMxL1TlbCntl",    "kMmhubL2Cntl",         "kMmhubL2Cntl2",
    };
    for (const char *reg : kGlobalRegs) CHECK(!has(src, reg));   // no global MMHUB register is even named
    // The per-VMID context program stays: kMmhubCtxCntlValue = 0x00000007 is still written for VMIDs 8..15 only.
    CHECK(has(prog, "kMmhubCtxCntlValue"));
    CHECK(!has(prog, "kMmhubInvEng16"));        // never touches the display zero-copy engine
    // Keep the timeout diagnostics hook (Fix 4 of Stage 5A): defined here and called by Device::wait().
    CHECK(has(src, "PhxBringup::VcnHw::logTimeoutDiag"));
    const std::string down = bodyOf(src, "PhxBringup::VcnHw::powerDown");
    CHECK(!down.empty());
    CHECK(has(down, "smuPower(false)"));        // power-down still always reaches the SMU

    // Device::wait() calls logTimeoutDiag before recover(), and the Backend hook exists.
    const std::string dev = readAll(sourcePath("src/phxbringup/core/vcn/vcn_device.cpp"));
    CHECK(!dev.empty());
    const size_t diag = dev.find("backend_->logTimeoutDiag(");
    const size_t rec = dev.find("recover();", diag == std::string::npos ? 0 : diag);
    CHECK(diag != std::string::npos);
    CHECK(rec != std::string::npos && diag < rec);

    // Stage 6E/8B: the default GPUVM path names the IB by the client VA under the client's vmid; the coherent
    // all-MC path is a SEPARATE placement fed from the kernel arena and now runs under the context's PROGRAMMED
    // vmid 8..15 (the kernel identity table maps VA == MC), never the unprogrammed vmid 0. No BoTable resolver.
    CHECK(has(dev, "placeDecodeSubmission(ringKva_, ringDwords_, ringWptr_, c->vmid, c->pageTableBase, in.ib_va,"));
    CHECK(!has(dev, "ibMcAddress"));
    CHECK(has(dev, "placeDecodeSubmissionMc(ringKva_, ringDwords_, ringWptr_, rptr, c->vmid, in.ib_va,"));
    CHECK(has(dev, "c->coherentMc"));
    CHECK(has(dev, "PHXN_VCN_F_COHERENT_MC"));
    const std::string client = readAll(sourcePath("src/phxbringup/v2/PhxNativeClient.cpp"));
    CHECK(!client.empty());
    CHECK(!has(client, "table_.ibMcAddress("));
    CHECK(has(client, "table_.ibCovered("));
    CHECK(has(client, "owner_->vcn().submit(connId_, in, covered, owner_->powerAwake(), &out)"));
    CHECK(has(client, "vcnCoherent_"));
    CHECK(has(client, "PHXN_SEL_VCN_ARENA_IO"));
    // Stage 6F regression: a coherent all-MC create must pass pageTableBase = 0 and must not run the GPUVM
    // ensureVmid/spacePrepare path (pr4-vcn-decode 0604d06f hit the rejection this guards).
    CHECK(has(client, "const bool coherentCtx = (in.flags & PHXN_VCN_F_COHERENT_MC) != 0;"));
    CHECK(has(client, "if (!coherentCtx) {"));
    CHECK(has(client, "info.pageTableBase = 0;"));
    CHECK(has(client, "info.pageTableBase = sp->rootPhys;"));
    const std::string botable = readAll(sourcePath("src/phxbringup/core/mm/bo_table.cpp"));
    CHECK(!botable.empty());
    CHECK(!has(botable, "Status BoTable::ibMcAddress"));
    const std::string ringSrc = readAll(sourcePath("src/phxbringup/core/vcn/vcn_ring.cpp"));
    CHECK(!ringSrc.empty());
    CHECK(has(ringSrc, "bool placeDecodeSubmissionMc"));
    CHECK(has(ringSrc, "uint64_t ibGpuVa, uint32_t ibDwords"));   // default path: client VA, vmid 8..15
    CHECK(has(ringSrc, "uint64_t ibMcAddr, uint32_t ibDwords"));   // coherent path: MC address, vmid 8..15
    CHECK(has(ringSrc, "encoded[cursor++] = clientVmid;"));        // never vmid 0: the programmed identity-table VMID
    CHECK(has(ringSrc, "clientVmid < kClientVmidFirst || clientVmid > kClientVmidLast"));

    printf("test_vcn_stage5a: OK\n");
    return 0;
}
