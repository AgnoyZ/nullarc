// SPDX-License-Identifier: MIT
// tests/test_phx_pmf_core.cpp -- offline ASan/UBSan unit tests for src/phxcppc/PhxPmfCore.{h,cpp}
// (Item 245 runtime native ACPI PMF guard). No IOKit, no hardware, no sysctl.
#include "PhxPmfCore.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace phxpmf;

static int fails = 0;
#define CHECK(c, msg)                                                        \
    do {                                                                     \
        if (c) {                                                             \
            std::printf("[PASS] %s\n", msg);                                 \
        } else {                                                             \
            std::printf("[FAIL] %s (%s:%d)\n", msg, __FILE__, __LINE__);     \
            fails++;                                                         \
        }                                                                    \
    } while (0)

struct Fake {
    uint64_t now = 1000;
    bool dytcOk = true;
    bool alibOk = true;
    bool failOnCmd = false;
    uint32_t failCmd = 0;
    int failAfter = -1;  // >=0: fail the Nth call (0-based) on that method
    int dytcCalls = 0;
    int alibCalls = 0;
    uint32_t lastCmd = 0;
    uint32_t cmds[8] = {};
    uint32_t queryResult = 0x50340100u;  // DYTC(0) QUERY: rev 5, subrev 0x034, enabled 1
    uint32_t statusResult = 0x0021F501u; // CB-01 DYTC(2) GET: function 5 (DUAP), mode 0xF (BALANCE)
    uint32_t alibFunc = 0;
    uint32_t alibLen = 0;
    uint8_t alibPacket[32] = {};
};

static bool fakeDytc(void *ctx, uint32_t cmd, uint32_t *result) {
    Fake *f = static_cast<Fake *>(ctx);
    const int n = f->dytcCalls++;
    if (n < 8)
        f->cmds[n] = cmd;
    f->lastCmd = cmd;
    if (!f->dytcOk)
        return false;
    if (f->failOnCmd && cmd == f->failCmd)
        return false;
    if (f->failAfter >= 0 && n == f->failAfter)
        return false;
    if (result) {
        if (cmd == kDytcCmdQuery)
            *result = f->queryResult;
        else if (cmd == kDytcCmdGet)
            *result = f->statusResult;
        else
            *result = 0;
    }
    return true;
}

static bool fakeAlib(void *ctx, uint32_t func, const uint8_t *packet, uint32_t len) {
    Fake *f = static_cast<Fake *>(ctx);
    const int n = f->alibCalls++;
    f->alibFunc = func;
    f->alibLen = len;
    if (len <= sizeof(f->alibPacket))
        std::memcpy(f->alibPacket, packet, len);
    if (!f->alibOk)
        return false;
    if (f->failAfter >= 0 && n == f->failAfter)
        return false;
    return true;
}

static uint64_t fakeNow(void *ctx) {
    return static_cast<Fake *>(ctx)->now;
}

static Backend backendFor(Fake *f) {
    Backend b;
    b.ctx = f;
    b.dytc = fakeDytc;
    b.alib = fakeAlib;
    b.nowMs = fakeNow;
    return b;
}

static void testAlibPacketEncoding() {
    uint8_t p[kAlibPacketBytes];
    CHECK(encodeAlibPacket(45000, p), "encode 45000 mW succeeds");
    const uint8_t want45[kAlibPacketBytes] = {0x11, 0x00, 0x05, 0xC8, 0xAF, 0x00, 0x00, 0x06,
                                              0xC8, 0xAF, 0x00, 0x00, 0x07, 0xC8, 0xAF, 0x00, 0x00};
    CHECK(std::memcmp(p, want45, kAlibPacketBytes) == 0, "ALIB(0x0C) 45000 mW exact 17-byte LE packet");
    CHECK(encodeAlibPacket(32000, p), "encode 32000 mW succeeds");
    const uint8_t want32[kAlibPacketBytes] = {0x11, 0x00, 0x05, 0x00, 0x7D, 0x00, 0x00, 0x06,
                                              0x00, 0x7D, 0x00, 0x00, 0x07, 0x00, 0x7D, 0x00, 0x00};
    CHECK(std::memcmp(p, want32, kAlibPacketBytes) == 0, "ALIB(0x0C) 32000 mW exact 17-byte LE packet");
    CHECK(encodeAlibPacket(15000, p), "encode 15000 mW succeeds");
    const uint8_t want15[kAlibPacketBytes] = {0x11, 0x00, 0x05, 0x98, 0x3A, 0x00, 0x00, 0x06,
                                              0x98, 0x3A, 0x00, 0x00, 0x07, 0x98, 0x3A, 0x00, 0x00};
    CHECK(std::memcmp(p, want15, kAlibPacketBytes) == 0, "ALIB(0x0C) 15000 mW exact 17-byte LE packet");
    CHECK(encodeAlibPacket(50000, p), "encode 50000 mW succeeds");
    const uint8_t want50[kAlibPacketBytes] = {0x11, 0x00, 0x05, 0x50, 0xC3, 0x00, 0x00, 0x06,
                                              0x50, 0xC3, 0x00, 0x00, 0x07, 0x50, 0xC3, 0x00, 0x00};
    CHECK(std::memcmp(p, want50, kAlibPacketBytes) == 0, "ALIB(0x0C) 50000 mW exact 17-byte LE packet");
    CHECK(!encodeAlibPacket(0, p), "encode 0 (disabled) builds no packet");
    CHECK(!encodeAlibPacket(14999, p), "encode below floor builds no packet");
    CHECK(!encodeAlibPacket(50001, p), "encode above ceiling builds no packet");
    CHECK(!encodeAlibPacket(45000, nullptr), "encode null output refused");

    CHECK(isValidAlibMw(0), "0 mW = disabled is valid");
    CHECK(isValidAlibMw(15000), "15000 mW boundary accepted");
    CHECK(isValidAlibMw(50000), "50000 mW boundary accepted");
    CHECK(!isValidAlibMw(14999), "14999 mW rejected");
    CHECK(!isValidAlibMw(50001), "50001 mW rejected");
    CHECK(!isValidAlibMw(0xFFFFFFFFu), "0xFFFFFFFF mW rejected");
}

static void testDytcDecodeAndWhitelist() {
    // Real ThinkBook CB-01 DYTC(2) GET replies (Item 267): DYTC v5 function bits [11:8], mode
    // bits [15:12] (Linux drivers/platform/x86/ideapad-laptop.c); low nibble 1/2 is vendor status.
    const DytcStatus s1 = decodeDytcStatus(0x0021F501u);
    CHECK(s1.raw == 0x0021F501u, "DYTC status raw word preserved verbatim");
    CHECK(s1.function == 5u, "CB-01 0x0021F501 function bits [11:8] = 5 (DUAP)");
    CHECK(s1.mode == 0xFu, "CB-01 0x0021F501 mode bits [15:12] = 0xF (BALANCE)");
    CHECK(dytcModePacked(s1) == 0x0000F500u, "CB-01 status packs function[11:8]/mode[15:12] = 0xF500");
    CHECK((dytcModePacked(s1) & ~(kDytcFunctionMask | kDytcModeMask)) == 0u,
          "packed status only carries DYTC v5 function/mode bits");
    const DytcStatus s2 = decodeDytcStatus(0x0021F502u);
    CHECK(s2.function == 5u && s2.mode == 0xFu, "CB-01 0x0021F502 same function 5 / mode 0xF");
    CHECK(s2.raw == 0x0021F502u, "0x0021F502 raw kept (low nibble is vendor status, not function)");
    CHECK(s1.function != 1u, "function is not raw[3:0] (old buggy 0x0F mask)");
    const DytcStatus vendor = decodeDytcStatus(0x0020F000u);
    CHECK(vendor.function == 0u && vendor.mode == 0xFu, "function/mode masks [11:8]/[15:12] independent");

    // Item 267: CB-01 SSDT-1 VPC0.DYTC GET replies for the three whitelisted OEM modes.
    // DUAP 0x0021F501: ITSM=5 (function 5), mode nibble 0xF, ITSV=0x21 (bit0 valid, bit5 DUAP).
    const DytcStatus duap = decodeDytcStatus(0x0021F501u);
    CHECK(duap.raw == 0x0021F501u && duap.function == 5u && duap.mode == 0xFu,
          "DUAP 0x0021F501 decodes function=5 mode=0xF");
    CHECK(((duap.raw >> kDytcItsvShift) & kDytcItsvMmcMask) == 0u,
          "DUAP ITSV bit11 (MMC override) clear");
    // DUPF 0x08212B01: ITSM=0x15 (function 0xB), mode 2, ITSV=0x0821 (bit11 MMC override set).
    const DytcStatus dupf = decodeDytcStatus(0x08212B01u);
    CHECK(dupf.raw == 0x08212B01u && dupf.function == 0xBu && dupf.mode == 2u,
          "DUPF 0x08212B01 decodes function=0xB mode=2");
    CHECK(dytcModePacked(dupf) == 0x00002B00u, "DUPF packs function[11:8]/mode[15:12] = 0x2B00");
    CHECK(((dupf.raw >> kDytcItsvShift) & kDytcItsvMmcMask) == kDytcItsvMmcMask,
          "DUPF ITSV bit11 (0x800) MMC override set");
    // DUBT 0x08213B01: ITSM=0x19 (function 0xB), mode 3, ITSV=0x0821 (bit11 MMC override set).
    const DytcStatus dubt = decodeDytcStatus(0x08213B01u);
    CHECK(dubt.raw == 0x08213B01u && dubt.function == 0xBu && dubt.mode == 3u,
          "DUBT 0x08213B01 decodes function=0xB mode=3");
    CHECK(dytcModePacked(dubt) == 0x00003B00u, "DUBT packs function[11:8]/mode[15:12] = 0x3B00");
    CHECK(((dubt.raw >> kDytcItsvShift) & kDytcItsvMmcMask) == kDytcItsvMmcMask,
          "DUBT ITSV bit11 (0x800) MMC override set");

    // DYTC v5 command words: opcode bits[3:0] (0 QUERY, 1 SET, 2 GET, 0x1FF RESET); a SET word
    // carries function bits[15:12], mode bits[19:16], valid bit[20].
    CHECK(kDytcCmdQuery == 0u, "DYTC_CMD_QUERY is 0 (read-only)");
    CHECK(kDytcCmdQuery != kDytcCmdSet, "query word is not DYTC_CMD_SET (old 0x1 bug)");
    CHECK(kDytcCmdGet == 2u, "DYTC_CMD_GET is 2 (read-only)");
    CHECK(kDytcCmdReset == 0x1FFu, "DYTC_CMD_RESET is 0x1FF (never sent)");
    struct CmdVec {
        uint32_t word, fn, mode, valid;
        const char *what;
    };
    const CmdVec vecs[] = {
        {0x000FB001u, 11u, 0xFu, 0u, "0x000FB001 clear MMC override: SET fn 11 mode 0xF valid 0"},
        {0x00105001u, 5u, 0u, 1u, "0x00105001 DUAP: SET fn 5 mode 0 valid 1"},
        {0x0012B001u, 11u, 2u, 1u, "0x0012B001 DUPF: SET fn 11 mode 2 (PERFORM) valid 1"},
        {0x0013B001u, 11u, 3u, 1u, "0x0013B001 DUBT: SET fn 11 mode 3 (LOW_POWER) valid 1"},
    };
    for (const CmdVec &v : vecs) {
        CHECK((v.word & kDytcOpcodeMask) == kDytcCmdSet, v.what);
        CHECK(((v.word & kDytcSetFunctionMask) >> kDytcSetFunctionShift) == v.fn, v.what);
        CHECK(((v.word & kDytcSetModeMask) >> kDytcSetModeShift) == v.mode, v.what);
        CHECK(((v.word & kDytcSetValidMask) >> kDytcSetValidShift) == v.valid, v.what);
    }

    // DYTC(0) QUERY reply: revision [31:28], subrevision [27:16], enabled [8]. The old probe's
    // DYTC(1) reply 0x0021F502 has revision 0 and must decode as unknown, never as raw & 0xFF.
    const DytcVersion unknown = decodeDytcVersionInfo(0x0021F502u);
    CHECK(unknown.revision == 0u && unknown.subrevision == 0u && unknown.enabled == 0u,
          "0x0021F502 is not a DYTC v5 version word (rev nibble 0 -> fields 0)");
    CHECK(decodeDytcVersion(0x0021F502u) == 0u, "non-version reply decodes to 0 (unknown), not 2");
    CHECK(decodeDytcVersion(0x00000000u) == 0u, "zero version word decodes to 0");
    const DytcVersion v5 = decodeDytcVersionInfo(0x50340100u);
    CHECK(v5.raw == 0x50340100u, "QUERY raw preserved");
    CHECK(v5.revision == 5u, "QUERY revision bits [31:28]");
    CHECK(v5.subrevision == 0x034u, "QUERY subrevision bits [27:16]");
    CHECK(v5.enabled == 1u, "QUERY enabled bit [8]");
    CHECK(decodeDytcVersion(0x50340100u) == 0x5034u, "packed version (revision<<12)|subrevision");

    CHECK(kDytcCmdDupf == 0x0012B001u, "DUPF SET word is 0x0012B001");
    CHECK(kDytcCmdDubt == 0x0013B001u, "DUBT SET word is 0x0013B001");

    uint32_t cmds[2] = {0xDEADBEEFu, 0xDEADBEEFu};
    CHECK(kReassertNoop == 0u && kReassertDuap == 1u && kReassertDupf == 2u && kReassertDubt == 3u,
          "reassert enum is {0=noop, 1=DUAP, 2=DUPF, 3=DUBT}");
    CHECK(isAllowedReassertMode(0), "reassert mode 0 noop whitelisted");
    CHECK(isAllowedReassertMode(1), "reassert mode 1 DUAP whitelisted");
    CHECK(isAllowedReassertMode(2), "reassert mode 2 DUPF whitelisted");
    CHECK(isAllowedReassertMode(3), "reassert mode 3 DUBT whitelisted");
    CHECK(!isAllowedReassertMode(4), "reassert mode 4 rejected");
    CHECK(!isAllowedReassertMode(0xFFFFFFFFu), "0xFFFFFFFF mode rejected");
    CHECK(!isAllowedReassertMode(kDytcCmdClearMmcOverride), "raw clear-MMC word rejected as mode");
    CHECK(!isAllowedReassertMode(kDytcCmdDupf), "raw DUPF word rejected as mode");
    CHECK(!isAllowedReassertMode(kDytcCmdDubt), "raw DUBT word rejected as mode");
    CHECK(!isAllowedReassertMode(kDytcCmdReset), "DYTC_CMD_RESET rejected as mode");
    CHECK(reassertCommands(0, cmds) == 0u, "noop yields zero commands");
    CHECK(reassertCommands(1, cmds) == 2u, "DUAP yields two commands");
    CHECK(cmds[0] == 0x000FB001u && cmds[1] == 0x00105001u, "DUAP exact command sequence (clear MMC then DUAP)");
    CHECK(reassertCommands(2, cmds) == 1u, "DUPF yields one command");
    CHECK(cmds[0] == 0x0012B001u && cmds[1] == 0u, "DUPF exact command word 0x0012B001");
    CHECK(reassertCommands(3, cmds) == 1u, "DUBT yields one command");
    CHECK(cmds[0] == 0x0013B001u && cmds[1] == 0u, "DUBT exact command word 0x0013B001");
    CHECK(reassertCommands(4, cmds) == 0u, "out-of-range mode yields no commands");
    CHECK(reassertCommands(1, nullptr) == 0u, "null command output refused");
}

static void testProbeAndOptInDefaults() {
    Fake f;
    Core c;
    c.setBackend(backendFor(&f));
    CHECK(c.probe() == kErrENOTSUP, "probe unsupported without VPC0 returns ENOTSUP");
    CHECK(f.dytcCalls == 0 && f.alibCalls == 0, "unsupported core issues zero ACPI calls");

    c.setSupported(true);
    CHECK(c.probe() == 0, "probe succeeds when VPC0/DYTC answers");
    CHECK(f.dytcCalls == 2, "probe issues exactly DYTC query + get (read-only)");
    CHECK(f.cmds[0] == 0x00000000u && f.cmds[1] == 0x00000002u,
          "probe commands are 0x0 DYTC_CMD_QUERY then 0x2 DYTC_CMD_GET");
    CHECK(f.alibCalls == 0, "probe never calls ALIB");
    CHECK(c.dytcVerRaw() == 0x50340100u, "probe stores raw DYTC(0) version/caps");
    CHECK(c.dytcStatusRaw() == 0x0021F501u, "probe stores raw DYTC status");
    CHECK(c.dytcMode() == 0x0000F500u, "probe stores decoded status (function 5, mode 0xF)");
    CHECK(c.statusCacheValid() && c.statusCacheFresh(), "probe populates a fresh DYTC status cache");
    CHECK(c.statusFetchedMs() == f.now, "probe records the status fetch timestamp");
    CHECK(c.applies() == 0 && c.errors() == 0 && c.rejected() == 0, "probe performs no write action");
    CHECK(!c.hasWritten() && !c.disarmed(), "probe leaves write state clean");

    // Read-only status refresh failure counts as one error; a success resets the streak.
    f.dytcOk = false;
    CHECK(c.refreshStatus() == kErrEIO, "refreshStatus failure returns EIO");
    CHECK(c.errors() == 1 && c.lastErr() == kErrEIO, "refreshStatus failure counted");
    CHECK(!c.statusCacheValid(), "failed refresh invalidates the status cache");
    f.dytcOk = true;
    CHECK(c.refreshStatus() == 0 && c.errors() == 1 && c.lastErr() == 0, "success clears last_err, keeps error count");
    CHECK(c.consecutiveErrors() == 0, "success resets consecutive failure streak");
}

static void testStatusCacheTtlAndPostApplyRefresh() {
    Fake f;
    Core c;
    c.setBackend(backendFor(&f));
    c.setSupported(true);
    CHECK(!c.statusCacheValid() && !c.statusCacheFresh(), "status cache empty before probe");
    CHECK(c.refreshStatusIfStale() == 0, "first stale refresh populates the cache");
    CHECK(f.dytcCalls == 1 && f.cmds[0] == kDytcCmdGet, "first stale refresh issues one DYTC(2) get");
    CHECK(c.statusCacheFresh() && c.dytcStatusRaw() == 0x0021F501u, "cache fresh after first refresh");
    CHECK(!c.statusRefreshDue(), "fresh cache needs no refresh");
    CHECK(c.refreshStatusIfStale() == 0 && f.dytcCalls == 1, "fresh cache serves reads with zero ACPI calls");
    f.now += kStatusCacheTtlMs - 1;
    CHECK(c.statusCacheFresh() && c.refreshStatusIfStale() == 0 && f.dytcCalls == 1,
          "cache remains fresh just below the 5000 ms TTL");
    f.now += 1;
    CHECK(!c.statusCacheFresh(), "cache expires exactly at the TTL boundary");
    CHECK(c.statusRefreshDue(), "expired cache is due for refresh at the TTL boundary");
    f.statusResult = 0x00020001u;
    CHECK(c.refreshStatusIfStale() == 0 && f.dytcCalls == 2, "expired cache refreshes once");
    CHECK(c.dytcStatusRaw() == 0x00020001u, "expired refresh updates raw status");
    CHECK(c.dytcMode() == dytcModePacked(decodeDytcStatus(0x00020001u)), "expired refresh updates decoded mode");
    CHECK(c.statusFetchedMs() == f.now, "expired refresh updates the fetch timestamp");
    CHECK(!c.statusRefreshDue(), "refreshed cache is no longer due");

    // Explicit refresh bypasses a fresh cache.
    f.statusResult = 0x00030002u;
    CHECK(c.refreshStatus() == 0 && f.dytcCalls == 3, "explicit refresh bypasses the fresh cache");
    CHECK(c.dytcStatusRaw() == 0x00030002u && c.statusFetchedMs() == f.now, "explicit refresh updates the cache");

    // Successful DYTC apply refreshes the cached status and timestamp (two writes + one DYTC(2) get).
    f.now += 100;
    f.statusResult = 0x00010012u;
    int before = f.dytcCalls;
    CHECK(c.reassertDytc(1) == 0, "DUAP apply succeeds");
    CHECK(f.dytcCalls == before + 3, "DUAP sends two write commands plus one post-apply status refresh");
    CHECK(f.cmds[before] == kDytcCmdClearMmcOverride && f.cmds[before + 1] == kDytcCmdDuap &&
              f.cmds[before + 2] == kDytcCmdGet,
          "post-apply order is clear-MMC, DUAP, then DYTC(2) status refresh");
    CHECK(c.dytcStatusRaw() == 0x00010012u && c.statusFetchedMs() == f.now, "post-apply refresh updates the cache");
    CHECK(c.applies() == 1 && c.errors() == 0 && !c.disarmed(), "post-apply refresh keeps apply state clean");

    // A failed post-apply refresh must not turn a completed apply into a write failure.
    Fake f2;
    Core c2;
    c2.setBackend(backendFor(&f2));
    c2.setSupported(true);
    CHECK(c2.probe() == 0 && c2.statusCacheFresh(), "probe populates the cache for the failure case");
    f2.failAfter = f2.dytcCalls + 2;   // calls 2/3 = DUAP writes, call 4 = post-apply DYTC(2)
    CHECK(c2.reassertDytc(1) == 0, "apply still succeeds when post-apply status refresh fails");
    CHECK(c2.applies() == 1 && c2.errors() == 0 && !c2.disarmed(), "post-apply refresh failure is not counted as apply failure");
    CHECK(!c2.statusCacheValid() && !c2.statusCacheFresh(), "post-apply refresh failure invalidates the cache");
    CHECK(!c2.statusRefreshDue(), "failed post-apply refresh is throttled for one TTL");
    f2.now += kStatusCacheTtlMs;
    CHECK(c2.statusRefreshDue(), "failed post-apply refresh becomes due after the TTL");

    // A stale refresh failure is counted as an ACPI failure, invalidates the cache and is
    // throttled so repeated reads cannot hammer the slow ACPI call within the TTL.
    Fake f3;
    Core c3;
    c3.setBackend(backendFor(&f3));
    c3.setSupported(true);
    CHECK(c3.probe() == 0, "probe succeeds for the stale-failure case");
    f3.now += kStatusCacheTtlMs;
    f3.dytcOk = false;
    CHECK(c3.refreshStatusIfStale() == kErrEIO, "stale refresh failure returns EIO");
    CHECK(c3.errors() == 1 && c3.lastErr() == kErrEIO, "stale refresh failure is counted");
    CHECK(!c3.statusCacheValid() && !c3.statusCacheFresh(), "stale refresh failure invalidates the cache");
    CHECK(!c3.statusRefreshDue(), "failed stale refresh is not retried inside the TTL");
    f3.now += kStatusCacheTtlMs - 1;
    CHECK(!c3.statusRefreshDue(), "failed refresh remains throttled just below the TTL");
    f3.now += 1;
    CHECK(c3.statusRefreshDue(), "failed refresh becomes due again at the TTL boundary");
}

static void testAlibRangeAndValidation() {
    Fake f;
    Core c;
    c.setBackend(backendFor(&f));
    c.setSupported(true);

    const uint32_t bad[] = {1u, 14999u, 50001u, 100000u, 0xFFFFFFFFu, 0x80000000u};
    for (uint32_t v : bad) {
        const int rc = c.applyAlibMw(v);
        CHECK(rc == kErrEINVAL, "out-of-range ALIB mW returns EINVAL");
        CHECK(rc != 35, "refusal is never EAGAIN");
    }
    CHECK(f.alibCalls == 0, "out-of-range ALIB never reaches firmware");
    CHECK(c.rejected() == sizeof(bad) / sizeof(bad[0]), "every out-of-range write counted in rejected");
    CHECK(c.errors() == 0 && !c.disarmed(), "validation rejection is not an ACPI failure");

    CHECK(c.applyAlibMw(0) == 0, "ALIB mW 0 disables with success");
    CHECK(f.alibCalls == 0, "ALIB 0 issues no ACPI call");
    CHECK(c.alibMw() == 0, "ALIB 0 clears stored limit");

    CHECK(c.applyAlibMw(45000) == 0, "valid 45000 mW accepted");
    CHECK(f.alibCalls == 1 && f.alibFunc == 0x0Cu && f.alibLen == 17u, "ALIB called once with func 0x0C and 17 bytes");
    const uint8_t want45[kAlibPacketBytes] = {0x11, 0x00, 0x05, 0xC8, 0xAF, 0x00, 0x00, 0x06,
                                              0xC8, 0xAF, 0x00, 0x00, 0x07, 0xC8, 0xAF, 0x00, 0x00};
    CHECK(std::memcmp(f.alibPacket, want45, kAlibPacketBytes) == 0, "core sends exact 17-byte 45000 mW packet");
    CHECK(c.applies() == 1 && c.alibMw() == 45000, "apply counted and stored");
}

static void testReassertWhitelistAndSequence() {
    Fake f;
    Core c;
    c.setBackend(backendFor(&f));
    c.setSupported(true);

    CHECK(c.reassertDytc(0) == 0, "reassert mode 0 is noop");
    CHECK(f.dytcCalls == 0, "noop sends no command");
    const uint32_t badModes[] = {4u, 5u, 0x0012B001u, 0x0013B001u, 0x00105001u, 0x000FB001u, 0x01FFu,
                                 static_cast<uint32_t>(-1), 0xFFFFFFFFu};
    for (uint32_t mode : badModes) {
        const int rc = c.reassertDytc(mode);
        CHECK(rc == kErrEINVAL, "non-whitelisted reassert mode returns EINVAL");
        CHECK(rc != 35, "whitelist refusal is never EAGAIN");
    }
    CHECK(f.dytcCalls == 0, "non-whitelisted modes send no command");
    CHECK(c.rejected() == sizeof(badModes) / sizeof(badModes[0]), "whitelist refusals counted in rejected");
    CHECK(c.errors() == 0 && c.applies() == 0 && !c.disarmed(), "validation refusal is not an ACPI failure");

    CHECK(c.reassertDytc(1) == 0, "DUAP reassert accepted");
    CHECK(f.dytcCalls == 3, "DUAP sends two write commands then one DYTC(2) status refresh");
    CHECK(f.cmds[0] == 0x000FB001u && f.cmds[1] == 0x00105001u, "DUAP command order is clear-MMC then DUAP");
    CHECK(f.cmds[2] == kDytcCmdGet, "successful DUAP refreshes the cached DYTC status");
    CHECK(c.applies() == 1, "reassert counted as one applied action");

    // First command failure aborts before the second is sent.
    Fake f2;
    f2.failOnCmd = true;
    f2.failCmd = 0x000FB001u;
    Core c2;
    c2.setBackend(backendFor(&f2));
    c2.setSupported(true);
    CHECK(c2.reassertDytc(1) == kErrEIO, "first DUAP command failure returns EIO");
    CHECK(f2.dytcCalls == 1, "second command not sent after first fails");
    CHECK(c2.errors() == 1 && c2.applies() == 0, "failed reassert increments errors only");

    // Second command failure counts as failure.
    Fake f3;
    f3.failOnCmd = true;
    f3.failCmd = 0x00105001u;
    Core c3;
    c3.setBackend(backendFor(&f3));
    c3.setSupported(true);
    CHECK(c3.reassertDytc(1) == kErrEIO, "second DUAP command failure returns EIO");
    CHECK(f3.dytcCalls == 2, "both commands attempted when second fails");
    CHECK(c3.errors() == 1 && c3.applies() == 0, "second-command failure counted");
}

static void testCooldownAndDisarm() {
    Fake f;
    Core c;
    c.setBackend(backendFor(&f));
    c.setSupported(true);

    CHECK(c.applyAlibMw(45000) == 0, "first write at t=1000 succeeds");
    f.now = 1999;
    int rc = c.applyAlibMw(32000);
    CHECK(rc == kErrEBUSY, "second write within 1000 ms returns EBUSY");
    CHECK(rc != 35, "cooldown refusal is never EAGAIN");
    CHECK(f.alibCalls == 1, "cooldown blocks the firmware call");
    CHECK(c.applies() == 1 && c.errors() == 0, "cooldown is not an error");

    // Cooldown is shared between reassert and ALIB.
    rc = c.reassertDytc(1);
    CHECK(rc == kErrEBUSY, "reassert shares the 1000 ms write cooldown");
    CHECK(f.dytcCalls == 0, "cooldown blocks reassert commands");

    f.now = 2000;
    CHECK(c.reassertDytc(1) == 0, "write at exactly +1000 ms accepted");
    f.now = 2999;
    CHECK(c.applyAlibMw(32000) == kErrEBUSY, "ALIB blocked within 1000 ms of reassert");
    f.now = 3000;
    CHECK(c.applyAlibMw(32000) == 0, "ALIB accepted at +1000 ms");
    CHECK(c.applies() == 3, "three writes applied");

    // Three consecutive failures latch disarmed.
    Fake f2;
    f2.alibOk = false;
    Core c2;
    c2.setBackend(backendFor(&f2));
    c2.setSupported(true);
    for (int i = 0; i < 3; i++) {
        f2.now = static_cast<uint64_t>(1000 + i * 2000);
        const int r = c2.applyAlibMw(45000);
        CHECK(r == kErrEIO, "ACPI failure returns EIO");
        CHECK(r != 35, "ACPI failure is never EAGAIN");
    }
    CHECK(c2.errors() == 3 && c2.consecutiveErrors() == 3, "three consecutive failures counted");
    CHECK(c2.disarmed(), "core disarms after 3 consecutive ACPI failures");
    const int before = f2.alibCalls;
    f2.now = 10000;
    rc = c2.applyAlibMw(45000);
    CHECK(rc == kErrEBUSY, "disarmed core refuses writes with EBUSY");
    CHECK(f2.alibCalls == before, "disarmed core issues no firmware call");
    rc = c2.reassertDytc(1);
    CHECK(rc == kErrEBUSY, "disarmed core refuses reassert with EBUSY");
    CHECK(f2.dytcCalls == 0, "disarmed core issues no DYTC call");

    // Success resets the consecutive streak before the third failure.
    Fake f3;
    Core c3;
    c3.setBackend(backendFor(&f3));
    c3.setSupported(true);
    f3.alibOk = false;
    f3.now = 1000;
    CHECK(c3.applyAlibMw(45000) == kErrEIO, "failure 1");
    f3.now = 2000;
    CHECK(c3.applyAlibMw(45000) == kErrEIO, "failure 2");
    f3.alibOk = true;
    f3.now = 3000;
    CHECK(c3.applyAlibMw(45000) == 0, "success between failures");
    f3.alibOk = false;
    f3.now = 4000;
    CHECK(c3.applyAlibMw(45000) == kErrEIO, "failure 3 after success");
    CHECK(!c3.disarmed(), "success reset the consecutive failure streak");
    f3.now = 5000;
    CHECK(c3.applyAlibMw(45000) == kErrEIO, "failure 4 after success");
    CHECK(!c3.disarmed(), "two consecutive failures after reset do not disarm yet");
    f3.now = 6000;
    CHECK(c3.applyAlibMw(45000) == kErrEIO, "failure 5 after success");
    CHECK(c3.disarmed(), "third consecutive failure after reset disarms");

    // A failing reassert also counts toward disarm.
    Fake f4;
    f4.dytcOk = false;
    Core c4;
    c4.setBackend(backendFor(&f4));
    c4.setSupported(true);
    for (int i = 0; i < 3; i++) {
        f4.now = static_cast<uint64_t>(1000 + i * 2000);
        CHECK(c4.reassertDytc(1) == kErrEIO, "DYTC failure returns EIO");
    }
    CHECK(c4.disarmed(), "three DYTC failures disarm the core");
    CHECK(c4.errors() == 3 && c4.lastErr() == kErrEIO, "DYTC failures tracked");
}

static void testOemModeSequencesAndRevert() {
    // DUPF: one write (0x0012B001) then one post-apply DYTC(2) status refresh.
    Fake f;
    f.statusResult = 0x08212B01u;
    Core c;
    c.setBackend(backendFor(&f));
    c.setSupported(true);
    CHECK(c.reassertDytc(2) == 0, "DUPF reassert accepted");
    CHECK(f.dytcCalls == 2, "DUPF sends one write command then one DYTC(2) status refresh");
    CHECK(f.cmds[0] == 0x0012B001u && f.cmds[1] == kDytcCmdGet,
          "DUPF command order is 0x0012B001 then DYTC(2)");
    CHECK(c.dytcStatusRaw() == 0x08212B01u, "DUPF post-apply status refresh stores DUPF raw status");
    CHECK(c.dytcMode() == 0x00002B00u, "DUPF status decodes function 0xB mode 2");
    CHECK(c.applies() == 1 && c.errors() == 0 && c.rejected() == 0 && !c.disarmed(),
          "DUPF apply state clean");

    // DUBT: one write (0x0013B001) then one post-apply DYTC(2) status refresh.
    Fake fb;
    fb.statusResult = 0x08213B01u;
    Core cb;
    cb.setBackend(backendFor(&fb));
    cb.setSupported(true);
    CHECK(cb.reassertDytc(3) == 0, "DUBT reassert accepted");
    CHECK(fb.dytcCalls == 2, "DUBT sends one write command then one DYTC(2) status refresh");
    CHECK(fb.cmds[0] == 0x0013B001u && fb.cmds[1] == kDytcCmdGet,
          "DUBT command order is 0x0013B001 then DYTC(2)");
    CHECK(cb.dytcStatusRaw() == 0x08213B01u, "DUBT post-apply status refresh stores DUBT raw status");
    CHECK(cb.dytcMode() == 0x00003B00u, "DUBT status decodes function 0xB mode 3");
    CHECK(cb.applies() == 1 && cb.errors() == 0 && cb.rejected() == 0 && !cb.disarmed(),
          "DUBT apply state clean");

    // DUPF -> DUAP clean revert: clear MMC (0x000FB001) must precede DUAP (0x00105001).
    f.now += kMinWriteCooldownMs;
    f.statusResult = 0x0021F501u;
    int before = f.dytcCalls;
    CHECK(c.reassertDytc(1) == 0, "DUPF to DUAP revert accepted");
    CHECK(f.dytcCalls == before + 3, "revert sends clear-MMC, DUAP, then status refresh");
    CHECK(f.cmds[before] == 0x000FB001u && f.cmds[before + 1] == 0x00105001u && f.cmds[before + 2] == kDytcCmdGet,
          "DUPF revert sequence is 0x000FB001 then 0x00105001 then DYTC(2)");
    CHECK(c.dytcStatusRaw() == 0x0021F501u && c.dytcMode() == 0x0000F500u,
          "revert status refresh decodes back to DUAP function 5 mode 0xF");
    CHECK(c.applies() == 2 && c.errors() == 0 && !c.disarmed(), "revert counted as a second apply");

    // DUBT -> DUAP clean revert.
    fb.now += kMinWriteCooldownMs;
    fb.statusResult = 0x0021F501u;
    before = fb.dytcCalls;
    CHECK(cb.reassertDytc(1) == 0, "DUBT to DUAP revert accepted");
    CHECK(fb.dytcCalls == before + 3, "DUBT revert sends clear-MMC, DUAP, then status refresh");
    CHECK(fb.cmds[before] == 0x000FB001u && fb.cmds[before + 1] == 0x00105001u && fb.cmds[before + 2] == kDytcCmdGet,
          "DUBT revert sequence is 0x000FB001 then 0x00105001 then DYTC(2)");
    CHECK(cb.applies() == 2 && cb.errors() == 0 && !cb.disarmed(), "DUBT revert counted as a second apply");

    // A failed DUPF write counts one error and never refreshes status.
    Fake ff;
    ff.failOnCmd = true;
    ff.failCmd = 0x0012B001u;
    Core cf;
    cf.setBackend(backendFor(&ff));
    cf.setSupported(true);
    CHECK(cf.reassertDytc(2) == kErrEIO, "DUPF command failure returns EIO");
    CHECK(ff.dytcCalls == 1 && cf.errors() == 1 && cf.applies() == 0 && !cf.disarmed(),
          "failed DUPF write counted, no status refresh sent");

    // Cooldown applies to DUPF/DUBT and is shared with DUAP/ALIB.
    Fake fc;
    Core cc;
    cc.setBackend(backendFor(&fc));
    cc.setSupported(true);
    CHECK(cc.reassertDytc(2) == 0, "DUPF at t=1000 succeeds");
    fc.now = 1999;
    CHECK(cc.reassertDytc(3) == kErrEBUSY, "DUBT within 1000 ms of DUPF returns EBUSY");
    CHECK(fc.dytcCalls == 2, "cooldown blocks DUBT write and status refresh");
    CHECK(cc.applies() == 1 && cc.errors() == 0, "cooldown refusal is not an error");
    fc.now = 2000;
    CHECK(cc.reassertDytc(3) == 0, "DUBT at exactly +1000 ms accepted");
    CHECK(fc.cmds[2] == 0x0013B001u && fc.cmds[3] == kDytcCmdGet, "DUBT sequence after cooldown");

    // Three consecutive DUBT failures disarm the core.
    Fake fd;
    fd.failOnCmd = true;
    fd.failCmd = 0x0013B001u;
    Core cd;
    cd.setBackend(backendFor(&fd));
    cd.setSupported(true);
    for (int i = 0; i < 3; i++) {
        fd.now = static_cast<uint64_t>(1000 + i * 2000);
        CHECK(cd.reassertDytc(3) == kErrEIO, "DUBT ACPI failure returns EIO");
    }
    CHECK(cd.errors() == 3 && cd.consecutiveErrors() == 3 && cd.disarmed(),
          "three DUBT failures disarm the core");
    const int callsBefore = fd.dytcCalls;
    fd.now = 10000;
    CHECK(cd.reassertDytc(2) == kErrEBUSY, "disarmed core refuses DUPF with EBUSY");
    CHECK(fd.dytcCalls == callsBefore, "disarmed core issues no DYTC call");
}

int main() {
    testAlibPacketEncoding();
    testDytcDecodeAndWhitelist();
    testProbeAndOptInDefaults();
    testStatusCacheTtlAndPostApplyRefresh();
    testAlibRangeAndValidation();
    testReassertWhitelistAndSequence();
    testOemModeSequencesAndRevert();
    testCooldownAndDisarm();
    if (fails != 0) {
        std::printf("FAILED: %d check(s)\n", fails);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
