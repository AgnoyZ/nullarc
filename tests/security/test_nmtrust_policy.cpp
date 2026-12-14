/*
 * test_nmtrust_policy.cpp -- host regression tests for src/nmtrust/nmtrust_policy.h.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * CPU only, ASan + UBSan. The policy is the whole authorization decision AMFI delegates
 * to NMTrust for one mapping, so every accept/reject path is pinned here:
 *   * the three driver-folder roots, including the resolved CoreTypes/PhxGPU prefix;
 *   * prefix boundaries ("/Library/GPUBundlesX" is not "/Library/GPUBundles/");
 *   * ".." traversal anywhere in an otherwise-matching path;
 *   * /tmp, /Users, relative and empty paths;
 *   * 20-byte cdhash membership, mismatch and malformed entries.
 */
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "nmtrust_policy.h"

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

void testAcceptsDriverFolders() {
    CHECK(nmtrust::inDriverFolder("/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"));
    CHECK(nmtrust::inDriverFolder("/Library/GPUBundles/nvmtl/libphxvcnvt.dylib"));
    CHECK(nmtrust::inDriverFolder(
        "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/"
        "NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib"));
    CHECK(nmtrust::inDriverFolder(
        "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libvulkan_radeon.dylib"));
    CHECK(nmtrust::inDriverFolder(
        "/System/Volumes/Preboot/2A53BE6D-D84B-4CD4-A21A-01CB3927029C/Library/GPUBundles/"
        "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"));
}

void testRejectsPrefixBoundaries() {
    CHECK(!nmtrust::inDriverFolder("/Library/GPUBundles"));          // the prefix itself, no file
    CHECK(!nmtrust::inDriverFolder("/Library/GPUBundlesX/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("/Library/GPUBundle/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder(
        "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPUX/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder(
        "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"));
}

void testRejectsTraversal() {
    CHECK(!nmtrust::inDriverFolder("/Library/GPUBundles/../tmp/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("/Library/GPUBundles/Sub/../../tmp/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("/Library/GPUBundles/.."));
    CHECK(!nmtrust::inDriverFolder("/.."));
    CHECK(!nmtrust::inDriverFolder(
        "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/../../../../../../../tmp/x"));
    CHECK(!nmtrust::inDriverFolder(
        "/System/Volumes/Preboot/2A53BE6D-D84B-4CD4-A21A-01CB3927029C/Library/GPUBundles/../../tmp/x"));
}

void testRejectsOtherLocations() {
    CHECK(!nmtrust::inDriverFolder(nullptr));
    CHECK(!nmtrust::inDriverFolder(""));
    CHECK(!nmtrust::inDriverFolder("/tmp/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("/Users/alice/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("Library/GPUBundles/lib.dylib"));      // relative
    CHECK(!nmtrust::inDriverFolder("./lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("/Library/Extensions/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("/System/Library/Extensions/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("/System/Volumes/Preboot/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder("/System/Volumes/Preboot/2A53BE6D-D84B-4CD4-A21A-01CB3927029C/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder(
        "/System/Volumes/Preboot/2A53BE6D-D84B-4CD4-A21A-01CB3927029C/Library/GPUBundlesX/lib.dylib"));
    CHECK(!nmtrust::inDriverFolder(
        "/System/Volumes/Preboot//Library/GPUBundles/lib.dylib"));       // empty Preboot component
}

void testCdhashList() {
    uint8_t list[nmtrust::kMaxHashes][nmtrust::kHashLen] = {};
    uint8_t h1[nmtrust::kHashLen], h2[nmtrust::kHashLen], h3[nmtrust::kHashLen];
    std::memset(h1, 0x11, sizeof h1);
    std::memset(h2, 0x22, sizeof h2);
    std::memset(h3, 0x33, sizeof h3);

    int n = nmtrust::appendHash(list, 0, h1, sizeof h1);
    n = nmtrust::appendHash(list, n, h2, sizeof h2);
    CHECK(n == 2);
    CHECK(nmtrust::hashListed(list, static_cast<size_t>(n), h1));
    CHECK(nmtrust::hashListed(list, static_cast<size_t>(n), h2));
    CHECK(!nmtrust::hashListed(list, static_cast<size_t>(n), h3));
    // A one-bit change anywhere is a different hash (all 160 bits matter).
    uint8_t tampered[nmtrust::kHashLen];
    for (int bit = 0; bit < 160; bit++) {
        std::memcpy(tampered, h1, sizeof tampered);
        tampered[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
        CHECK(!nmtrust::hashListed(list, static_cast<size_t>(n), tampered));
    }
    CHECK(!nmtrust::hashListed(nullptr, static_cast<size_t>(n), h1));
    CHECK(!nmtrust::hashListed(list, static_cast<size_t>(n), nullptr));
}

void testMalformedEntriesAreSkipped() {
    uint8_t list[nmtrust::kMaxHashes][nmtrust::kHashLen] = {};
    uint8_t good[nmtrust::kHashLen];
    std::memset(good, 0xAB, sizeof good);
    uint8_t shortBlob[19] = {};
    uint8_t longBlob[21] = {};
    int n = 0;
    n = nmtrust::appendHash(list, n, shortBlob, sizeof shortBlob);
    n = nmtrust::appendHash(list, n, longBlob, sizeof longBlob);
    CHECK(n == 0);                                      // neither malformed entry was stored
    n = nmtrust::appendHash(list, n, good, sizeof good);
    CHECK(n == 1);
    CHECK(nmtrust::hashListed(list, 1, good));
    // Full table: appends stop at kMaxHashes and never run off the end.
    uint8_t list2[nmtrust::kMaxHashes][nmtrust::kHashLen] = {};
    int m = 0;
    for (size_t i = 0; i < nmtrust::kMaxHashes + 4; i++)
        m = nmtrust::appendHash(list2, m, good, sizeof good);
    CHECK(m == static_cast<int>(nmtrust::kMaxHashes));
}

void testConstantTimeCompare() {
    uint8_t a[nmtrust::kHashLen], b[nmtrust::kHashLen];
    std::memset(a, 0x5A, sizeof a);
    std::memcpy(b, a, sizeof b);
    CHECK(nmtrust::ctEqualBytes(a, b, sizeof a));
    // Differ at every position; the predicate is correct and never early-returns in the source.
    for (size_t i = 0; i < nmtrust::kHashLen; i++) {
        b[i] ^= 0xFF;
        CHECK(!nmtrust::ctEqualBytes(a, b, sizeof a));
        b[i] ^= 0xFF;
    }
}

} // namespace

int main() {
    testAcceptsDriverFolders();
    testRejectsPrefixBoundaries();
    testRejectsTraversal();
    testRejectsOtherLocations();
    testCdhashList();
    testMalformedEntriesAreSkipped();
    testConstantTimeCompare();

    std::printf("nmtrust policy: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}