/*
 * PhxSecurityLimits.h -- overflow-safe arithmetic and quota predicates for the
 * PhxBringup user client.
 *
 * SPDX-License-Identifier: MIT
 *
 * Every user-supplied size, offset and length that reaches an allocation, a
 * page-table mapping or a quota check goes through these helpers first. They
 * are deliberately header-only, pure integer code with no IOKit dependency, so
 * the same expressions that run in the kext are exercised by
 * tests/security/test_security_hardening.cpp on the host.
 */
#ifndef PHX_SECURITY_LIMITS_H
#define PHX_SECURITY_LIMITS_H

#include <stdint.h>

namespace phx {

constexpr uint64_t kPhxPageSize = 4096;

/* a + b without wrap. Returns true on overflow (out is then untouched). */
static inline bool addOverflow(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > UINT64_MAX - b)
        return true;
    if (out)
        *out = a + b;
    return false;
}

/* Round a non-zero byte count up to a page without wrapping (0 input is invalid). */
static inline bool roundUpPage(uint64_t in, uint64_t *out) {
    if (in == 0 || in > UINT64_MAX - (kPhxPageSize - 1))
        return false;
    const uint64_t rounded = (in + (kPhxPageSize - 1)) & ~(kPhxPageSize - 1);
    if (rounded == 0)
        return false;
    if (out)
        *out = rounded;
    return true;
}

/* off + len <= limit, evaluated so it cannot wrap. */
static inline bool rangeWithin(uint64_t off, uint64_t len, uint64_t limit) {
    return off <= limit && len <= limit - off;
}

/* used + add <= cap, evaluated so it cannot wrap. */
static inline bool quotaAllows(uint64_t used, uint64_t add, uint64_t cap) {
    return used <= cap && add <= cap - used;
}

/* used - sub without underflow. Returns false instead of wrapping. */
static inline bool subtractNoUnderflow(uint64_t used, uint64_t sub, uint64_t *out) {
    if (sub > used)
        return false;
    if (out)
        *out = used - sub;
    return true;
}

/* True when [a, a + alen) and [b, b + blen) overlap. alen/blen are page-rounded
 * and each range is at most 2^48 bytes, so the sums stay far below 2^64; the
 * subtraction form keeps the predicate correct even if a future caller is not
 * so bounded. */
static inline bool rangesOverlap(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen) {
    if (alen == 0 || blen == 0)
        return false;
    return a < b ? (b - a < alen) : (a - b < blen);
}

} // namespace phx

#endif /* PHX_SECURITY_LIMITS_H */