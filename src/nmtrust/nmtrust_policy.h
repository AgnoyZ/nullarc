/*
 * NMTrust for NullArc -- pure allow-list policy shared by the kext and host tests.
 *
 * Portions derived from NullMoth's NMTrust (nullmoth/nvidia-macos-driver, kexts/NMTrust),
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * This header is deliberately free of IOKit, Lilu and libc: the two decisions that
 * decide whether a mapping bypasses AMFI library validation are
 *
 *   1. is the file inside one of the driver's own, root-only folders?
 *   2. is its 20-byte cdhash on the installer's list?
 *
 * Both are pure functions over caller-owned bytes, so tests/security/test_nmtrust_policy.cpp
 * can exercise every accept/reject path under ASan/UBSan on the host. The kext supplies
 * the path from csfg_get_path() and the hash from csfg_get_cdhash().
 */
#ifndef NMTRUST_POLICY_H
#define NMTRUST_POLICY_H

#include <stddef.h>
#include <stdint.h>

namespace nmtrust {

inline constexpr size_t kHashLen = 20;      /* CS_CDHASH_LEN: the form codesign prints */
inline constexpr size_t kMaxHashes = 256;   /* bounded registry storage */

/* The three roots the driver's own code may live in.
 *
 * The CoreTypes/PhxGPU path is the real location on this machine: /Library/GPUBundles/NVMTLDriver.bundle
 * is a symlink into it, so csfg_get_path()/vn_getpath() reports the resolved CoreTypes prefix rather than
 * the /Library/GPUBundles one. It is verified live with F_GETPATH on this host. */
inline constexpr const char kGPUBundles[] = "/Library/GPUBundles/";
inline constexpr const char kPhxGPU[] =
    "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/";
inline constexpr const char kPreboot[] = "/System/Volumes/Preboot/";
inline constexpr const char kPrebootSuffix[] = "/Library/GPUBundles/";

/* True when `s` begins with `prefix` (both NUL-terminated; prefix includes its trailing '/', so a
 * sibling such as "/Library/GPUBundlesX/..." never matches). */
inline bool startsWith(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (*s++ != *prefix++) return false;
    }
    return true;
}

/* A path with a ".." segment can pass a textual prefix test and still resolve elsewhere
 * ("/Library/GPUBundles/../../tmp/x"). Refuse the segment anywhere, including at the ends. */
inline bool hasDotDotSegment(const char *path) {
    if (!path) return true;
    const char *p = path;
    if (p[0] == '/' ) p++;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\0')) return true;
        while (*p && *p != '/') p++;
        if (*p == '/') p++;
    }
    return false;
}

/* The only paths AMFI is bypassed for: the installer's root-only GPUBundles tree, the resolved
 * CoreTypes/PhxGPU tree it symlinks into, and the Preboot copy the installer keeps for Safari's
 * graphics process (a Preboot UUID segment, then /Library/GPUBundles/). Everything else -- /tmp,
 * /Users, a relative path, a traversal -- is left to AMFI unchanged. */
inline bool inDriverFolder(const char *path) {
    if (!path || path[0] != '/') return false;
    if (hasDotDotSegment(path)) return false;

    if (startsWith(path, kGPUBundles) && path[sizeof(kGPUBundles) - 1] != '\0') return true;
    if (startsWith(path, kPhxGPU) && path[sizeof(kPhxGPU) - 1] != '\0') return true;

    if (startsWith(path, kPreboot)) {
        const char *rest = path + sizeof(kPreboot) - 1;
        /* Require at least one non-empty Preboot component, then the exact GPUBundles suffix. */
        const char *suffix = rest;
        while (*suffix && *suffix != '/') suffix++;
        if (*suffix != '/') return false;
        if (suffix == rest) return false;
        if (!startsWith(suffix, kPrebootSuffix)) return false;
        return suffix[sizeof(kPrebootSuffix) - 1] != '\0';
    }
    return false;
}

/* Constant-time 20-byte comparison: no early exit on the first different byte. */
inline bool ctEqualBytes(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d = static_cast<uint8_t>(d | (a[i] ^ b[i]));
    return d == 0;
}

/* Constant-time membership: every entry is compared; the result is accumulated, never short-circuited. */
inline bool hashListed(const uint8_t (*list)[kHashLen], size_t count, const uint8_t *hash) {
    if (!list || !hash) return false;
    if (count > kMaxHashes) count = kMaxHashes;
    uint8_t found = 0;
    for (size_t i = 0; i < count; i++) found |= ctEqualBytes(list[i], hash, kHashLen) ? 1u : 0u;
    return found != 0;
}

/* Append a property blob only when it is exactly a cdhash. A malformed entry is skipped, never partly used. */
inline int appendHash(uint8_t (*list)[kHashLen], int count, const void *bytes, size_t len) {
    if (!list || !bytes || len != kHashLen || count < 0 || count >= static_cast<int>(kMaxHashes)) return count;
    const uint8_t *src = static_cast<const uint8_t *>(bytes);
    for (size_t i = 0; i < kHashLen; i++) list[count][i] = src[i];
    return count + 1;
}

} // namespace nmtrust

#endif /* NMTRUST_POLICY_H */