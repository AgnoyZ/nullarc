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
    uint32_t queryResult = 0x0503;  // version 3, caps 0x05
    uint32_t statusResult = 0x000100D2u;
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
    const uint32_t raw = (2u & 0xFu) | ((1u & 0x3u) << 4) | ((3u & 0x3u) << 6) | ((1u & 0x3u) << 16);
    const DytcStatus s = decodeDytcStatus(raw);
    CHECK(s.function == 2u, "DYTC status function bits [3:0]");
    CHECK(s.mode == 1u, "DYTC status mode bits [5:4]");
    CHECK(s.lapmode == 3u, "DYTC status lapmode bits [7:6]");
    CHECK(s.mmc == 1u, "DYTC status mmc bits [17:16]");
    CHECK(dytcModePacked(s) == raw, "DYTC decoded packed summary round-trips");
    CHECK(decodeDytcVersion(0x0503) == 0x03u, "DYTC version low byte");
    CHECK(decodeDytcVersion(0x00000000) == 0u, "DYTC version zero");

    uint32_t cmds[2] = {0, 0};
    CHECK(isAllowedReassertMode(0), "reassert mode 0 noop whitelisted");
    CHECK(isAllowedReassertMode(1), "reassert mode 1 DUAP whitelisted");
    CHECK(!isAllowedReassertMode(2), "reassert mode 2 Balanced rejected (no verified CB-01 word)");
    CHECK(!isAllowedReassertMode(3), "reassert mode 3 Quiet rejected (no verified CB-01 word)");
    CHECK(!isAllowedReassertMode(kDytcCmdClearMmcOverride), "raw 32-bit command rejected as mode");
    CHECK(!isAllowedReassertMode(0xFFFFFFFFu), "0xFFFFFFFF mode rejected");
    CHECK(reassertCommands(0, cmds) == 0u, "noop yields zero commands");
    CHECK(reassertCommands(1, cmds) == 2u, "DUAP yields two commands");
    CHECK(cmds[0] == 0x000FB001u && cmds[1] == 0x00105001u, "DUAP exact command sequence (clear MMC then DUAP)");
    CHECK(reassertCommands(2, cmds) == 0u, "unwhitelisted mode yields no commands");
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
    CHECK(f.cmds[0] == 0x00000001u && f.cmds[1] == 0x00000002u, "probe commands are 0x1 query then 0x2 get");
    CHECK(f.alibCalls == 0, "probe never calls ALIB");
    CHECK(c.dytcVerRaw() == 0x0503u, "probe stores raw DYTC version/caps");
    CHECK(c.dytcStatusRaw() == 0x000100D2u, "probe stores raw DYTC status");
    CHECK(c.dytcMode() == 0x000100D2u, "probe stores decoded status");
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
    CHECK(c.statusCacheFresh() && c.dytcStatusRaw() == 0x000100D2u, "cache fresh after first refresh");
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
    for (uint32_t mode : {2u, 3u, 0x000FB001u, 0x00105001u, 0xFFFFFFFFu}) {
        const int rc = c.reassertDytc(mode);
        CHECK(rc == kErrEINVAL, "non-whitelisted reassert mode returns EINVAL");
        CHECK(rc != 35, "whitelist refusal is never EAGAIN");
    }
    CHECK(f.dytcCalls == 0, "non-whitelisted modes send no command");
    CHECK(c.rejected() == 5u, "whitelist refusals counted in rejected");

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

int main() {
    testAlibPacketEncoding();
    testDytcDecodeAndWhitelist();
    testProbeAndOptInDefaults();
    testStatusCacheTtlAndPostApplyRefresh();
    testAlibRangeAndValidation();
    testReassertWhitelistAndSequence();
    testCooldownAndDisarm();
    if (fails != 0) {
        std::printf("FAILED: %d check(s)\n", fails);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
