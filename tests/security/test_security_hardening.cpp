/*
 * test_security_hardening.cpp -- offline (CPU only) regression tests for the
 * Item #48 kernel-side hardening.
 *
 * SPDX-License-Identifier: MIT
 *
 * The kext itself needs IOKit headers and a kernel SDK, so the auditability
 * rule here is: every predicate that guards a user-controlled size/offset is a
 * pure function in PhxSecurityLimits.h / PhxSecureToken.h, and this test calls
 * exactly the same header the kext compiles. No device is opened, nothing is
 * written outside a temporary std::string.
 *
 * Coverage:
 *   - bo_size rounding near UINT64_MAX (the old wrap-to-zero)
 *   - offset_in_bo + map_size wrap (the old "inside the BO" bypass)
 *   - quota arithmetic overflow and device-wide ceiling behaviour
 *   - CSPRNG fail-closed, cross-boot entropy, derived-cookie separation
 *   - constant-time equality correctness
 *   - the deterministic v2 seed (fbPhys ^ fbSize>>12 ^ 0x50485353) is shown to
 *     be stable across "boots" with the same geometry, and the CSPRNG
 *     replacement is shown not to be.
 */
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>

#include "PhxSecurityLimits.h"
#include "PhxSecureToken.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        ++g_failures; \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

namespace {

// --- deterministic entropy sources for the CSPRNG tests -------------------

struct XorShift {
    uint64_t state;
};

bool xs_fill(void *ctx, void *buf, size_t len) {
    XorShift *s = static_cast<XorShift *>(ctx);
    if (!s || !buf || len == 0)
        return false;
    uint8_t *p = static_cast<uint8_t *>(buf);
    for (size_t i = 0; i < len; i++) {
        s->state ^= s->state << 13;
        s->state ^= s->state >> 7;
        s->state ^= s->state << 17;
        p[i] = static_cast<uint8_t>(s->state >> 24);
    }
    return true;
}

bool fail_fill(void *, void *, size_t) { return false; }

bool zero_fill(void *ctx, void *buf, size_t len) {
    (void)ctx;
    std::memset(buf, 0, len);
    return true;
}

// --- tests ----------------------------------------------------------------

void testRoundUpPage() {
    uint64_t out = 0;
    CHECK(phx::roundUpPage(1, &out) && out == 4096);
    CHECK(phx::roundUpPage(4096, &out) && out == 4096);
    CHECK(phx::roundUpPage(4097, &out) && out == 8192);
    CHECK(!phx::roundUpPage(0, &out));
    CHECK(!phx::roundUpPage(UINT64_MAX, &out));
    CHECK(!phx::roundUpPage(UINT64_MAX - (phx::kPhxPageSize - 2), &out));
    // The old expression "(size + 4095) & ~4095ull" wrapped UINT64_MAX to 0.
    const uint64_t old = (UINT64_MAX + 4095ull) & ~4095ull;
    CHECK(old == 0);
}

void testQuotaAllows() {
    CHECK(phx::quotaAllows(0, 4096, 8192));
    CHECK(phx::quotaAllows(4096, 4096, 8192));
    CHECK(phx::quotaAllows(8192, 0, 8192));
    CHECK(!phx::quotaAllows(4097, 4096, 8192));
    CHECK(phx::quotaAllows(0, UINT64_MAX, UINT64_MAX));
    CHECK(!phx::quotaAllows(1, UINT64_MAX, UINT64_MAX));
    CHECK(!phx::quotaAllows(UINT64_MAX, 1, UINT64_MAX));
}

void testRangeWithin() {
    CHECK(phx::rangeWithin(0, 16, 16));
    CHECK(!phx::rangeWithin(1, 16, 16));
    CHECK(phx::rangeWithin(16, 0, 16));
    CHECK(!phx::rangeWithin(UINT64_MAX, 1, UINT64_MAX));
    CHECK(phx::rangeWithin(UINT64_MAX - 1, 1, UINT64_MAX));
}

void testSubtract() {
    uint64_t out = 0;
    CHECK(phx::subtractNoUnderflow(10, 4, &out) && out == 6);
    CHECK(phx::subtractNoUnderflow(10, 10, &out) && out == 0);
    CHECK(!phx::subtractNoUnderflow(10, 11, &out));
}

void testRangesOverlap() {
    CHECK(phx::rangesOverlap(0, 4096, 4095, 4096));
    CHECK(phx::rangesOverlap(4095, 4096, 0, 4096));
    CHECK(!phx::rangesOverlap(0, 4096, 4096, 4096));
    CHECK(!phx::rangesOverlap(4096, 4096, 0, 4096));
    CHECK(!phx::rangesOverlap(0, 0, 0, 4096));
}

// The old doGemVa check: "offset_in_bo + map_size > b->size". With offset near
// UINT64_MAX the sum wraps and the check passes, letting a client name an
// out-of-range BO offset.
void testBoOffsetWrap() {
    const uint64_t offset = UINT64_MAX - 4095;
    const uint64_t map_size = 4096;
    const uint64_t bo_size = 4096;
    const bool old_passes = !(offset + map_size > bo_size);
    CHECK(old_passes);                              // vulnerable expression
    const bool new_rejects = offset > bo_size || map_size > bo_size - offset;
    CHECK(new_rejects);                             // hardened expression
}

// The per-client budgets used to be compared only with the per-client counter.
// With N connections each can commit its own budget; the device-wide ceiling
// must stop the aggregate.
void testGlobalPinQuota() {
    const uint64_t per_client = 4096ull << 20;   // kHostCap
    const uint64_t global = 6ull << 30;          // kHostPinGlobalCap
    uint64_t used = 0;
    int admitted = 0;
    for (int i = 0; i < 8; i++) {
        if (phx::quotaAllows(used, per_client, global)) {
            used += per_client;
            admitted++;
        }
    }
    CHECK(admitted == 1);            // 4 GiB admitted; the second would exceed 6 GiB
    CHECK(used == 4ull << 30);
    CHECK(phx::quotaAllows(used, 2ull << 30, global));   // remainder still usable
    CHECK(!phx::quotaAllows(used, (2ull << 30) + 1, global));
}

void testCsprngFailClosed() {
    uint64_t out = 0xDEADBEEFCAFEF00Dull;
    CHECK(!phx::secureU64(nullptr, nullptr, &out));
    CHECK(out == 0);
    CHECK(!phx::secureU64(fail_fill, nullptr, &out));
    CHECK(out == 0);
    CHECK(!phx::secureU64(zero_fill, nullptr, &out));   // all-zero draw is not a token
    CHECK(out == 0);
}

void testCsprngCrossBoot() {
    XorShift bootA{0x123456789ABCDEF0ull}, bootB{0x0FEDCBA987654321ull};
    uint64_t cookieA = 0, cookieB = 0;
    CHECK(phx::secureU64(xs_fill, &bootA, &cookieA));
    CHECK(phx::secureU64(xs_fill, &bootB, &cookieB));
    CHECK(cookieA != 0 && cookieB != 0);
    CHECK(cookieA != cookieB);   // different boot entropy -> different secret

    const uint64_t seedA = cookieA, seedB = cookieB;
    // Same surface, same plane, same epoch: different boot secrets must not
    // validate each other's cookie.
    CHECK(phx::deriveCookie(seedA, 7, 0, 1) != phx::deriveCookie(seedB, 7, 0, 1));
    // A cookie derived under boot A is rejected against boot B.
    CHECK(!phx::ctEqualU64(phx::deriveCookie(seedA, 7, 0, 1), phx::deriveCookie(seedB, 7, 0, 1)));
}

void testCookieDerivation() {
    const uint64_t secret = 0xA5A5A5A55A5A5A5Aull;
    // Deterministic derivation: the same key reproduces.
    CHECK(phx::deriveCookie(secret, 7, 0, 1) == phx::deriveCookie(secret, 7, 0, 1));
    // Distinct (surface, plane, epoch) -> distinct cookies (spot check + bulk).
    CHECK(phx::deriveCookie(secret, 7, 0, 1) != phx::deriveCookie(secret, 8, 0, 1));
    CHECK(phx::deriveCookie(secret, 7, 0, 1) != phx::deriveCookie(secret, 7, 1, 1));
    CHECK(phx::deriveCookie(secret, 7, 0, 1) != phx::deriveCookie(secret, 7, 0, 2));

    std::set<uint64_t> seen;
    for (uint32_t s = 0; s < 4096; s++) {
        const uint64_t c = phx::deriveCookie(secret, s, 0, 1);
        CHECK(c != 0);
        CHECK(seen.insert(c).second);   // no collision in 4096 derivations
    }
}

void testConstantTimeEquality() {
    CHECK(phx::ctEqualU64(0, 0));
    CHECK(phx::ctEqualU64(0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull));
    CHECK(!phx::ctEqualU64(0, 1));
    CHECK(!phx::ctEqualU64(1, 0));
    CHECK(!phx::ctEqualU64(0x8000000000000000ull, 0));
    CHECK(phx::ctEqMaskU64(42, 42) == UINT64_MAX);
    CHECK(phx::ctEqMaskU64(42, 43) == 0);
    // Every single-bit difference in a 64-bit word is detected.
    for (int bit = 0; bit < 64; bit++)
        CHECK(!phx::ctEqualU64(0, 1ull << bit));
}

// The v2 shell's seed at PhxBringupService.cpp:308. It depends only on
// framebuffer geometry, which is identical across boots of the same machine and
// visible to unprivileged processes through IORegistry. Two "boots" that differ
// only in entropy therefore produce the same cookie, which is the vulnerability.
void testDeterministicV2SeedIsPredictable() {
    const uint64_t fbPhys = 0xE0000000ull;
    const uint64_t fbSize = 0x18000000ull;   // 384 MiB
    const uint64_t boot1 = fbPhys ^ (fbSize >> 12) ^ 0x50485353ull;
    const uint64_t boot2 = fbPhys ^ (fbSize >> 12) ^ 0x50485353ull;
    CHECK(boot1 == boot2);          // deterministic across boots: the bug
    CHECK(boot1 != 0);

    // A different machine geometry changes it, but still predictably.
    const uint64_t other = fbPhys ^ ((fbSize + 0x1000000ull) >> 12) ^ 0x50485353ull;
    CHECK(other != boot1);

    // The CSPRNG replacement separates two boots that start with the same
    // geometry because the entropy draw, not the geometry, is the secret.
    XorShift a{0x1111111111111111ull}, b{0x2222222222222222ull};
    uint64_t sa = 0, sb = 0;
    CHECK(phx::secureU64(xs_fill, &a, &sa));
    CHECK(phx::secureU64(xs_fill, &b, &sb));
    CHECK(sa != sb);
    CHECK(phx::deriveCookie(sa, 1, 0, 1) != phx::deriveCookie(sb, 1, 0, 1));
}

} // namespace

int main() {
    testRoundUpPage();
    testQuotaAllows();
    testRangeWithin();
    testSubtract();
    testRangesOverlap();
    testBoOffsetWrap();
    testGlobalPinQuota();
    testCsprngFailClosed();
    testCsprngCrossBoot();
    testCookieDerivation();
    testConstantTimeEquality();
    testDeterministicV2SeedIsPredictable();

    std::printf("security hardening: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}