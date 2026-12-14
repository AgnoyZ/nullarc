/*
 * PhxSecureToken.h -- fail-closed CSPRNG cookie primitives and constant-time
 * comparison, shared by the kernel surface-share registry design and its host
 * tests.
 *
 * SPDX-License-Identifier: MIT
 *
 * The surface-share cookie must be unpredictable across boots and across
 * processes: possession alone is not authorization (the shell still checks the
 * caller's IOSurface reference), but a predictable cookie lets an unprivileged
 * process name another client's surface and race the shared-version fence.
 *
 * A deterministic seed such as
 *
 *     fbPhys_ ^ (fbSize_ >> 12) ^ 0x50485353ull
 *
 * is derived entirely from framebuffer geometry, which is stable across boots on
 * the same machine and readable by every local process through IORegistry. It
 * must be replaced by kernel entropy (read_random / phx_os_random_bytes).
 *
 * This header keeps the policy testable: `secureU64` accepts an entropy
 * callback, so tests can inject a failing source (fail-closed) and two different
 * "boots" (unpredictability / cross-boot entropy) without touching live
 * entropy.
 */
#ifndef PHX_SECURE_TOKEN_H
#define PHX_SECURE_TOKEN_H

#include <stddef.h>
#include <stdint.h>

namespace phx {

/* Entropy callback: return true only after filling all `len` bytes. A source
 * that returns true but writes zeros is treated as a failure by secureU64. */
typedef bool (*EntropyFn)(void *ctx, void *buf, size_t len);

/* Draw one 64-bit cookie. Fails closed: on a null/failing source, or an all-zero
 * draw, returns false and leaves *out == 0. A zero cookie is never valid. */
static inline bool secureU64(EntropyFn fill, void *ctx, uint64_t *out) {
    if (!out)
        return false;
    *out = 0;
    if (!fill)
        return false;
    uint64_t v = 0;
    if (!fill(ctx, &v, sizeof v))
        return false;
    if (v == 0)
        return false;
    *out = v;
    return true;
}

/* Branch-free 64-bit equality mask: all ones when equal, zero when different.
 * No data-dependent branch or early return on the operands. */
static inline uint64_t ctEqMaskU64(uint64_t a, uint64_t b) {
    uint64_t x = a ^ b;
    x = (x | (uint64_t)(0 - x)) >> 63; /* 1 when different, 0 when equal */
    return x - 1;                      /* 0xFFFF... when equal, 0 when different */
}

static inline bool ctEqualU64(uint64_t a, uint64_t b) {
    return ctEqMaskU64(a, b) != 0;
}

/* SplitMix64 finalizer: a bijective mixer used to derive a per-(surface, plane,
 * epoch) cookie from the boot secret. It does not replace entropy; it only makes
 * the derived cookies independent of each other. */
static inline uint64_t mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

/* Derive the cookie a registry entry carries. `secret` must come from
 * secureU64(); `epoch` moves on every GPU soft reset / power cycle so all old
 * cookies stop validating in one step. */
static inline uint64_t deriveCookie(uint64_t secret, uint32_t surfaceID, uint32_t plane, uint64_t epoch) {
    uint64_t h = mix64(secret ^ 0x50485353ull);
    h = mix64(h ^ (((uint64_t)surfaceID << 32) | plane));
    return mix64(h ^ epoch);
}

} // namespace phx

#endif /* PHX_SECURE_TOKEN_H */