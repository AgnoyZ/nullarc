// Item #38 Stage 1: the eDP backlight user-vs-transient state machine.
//
// The display stack has two very different kinds of brightness request:
//
//   * a persistent user target — the slider, keyboard brightness keys, and the
//     level macOS republishes after a reboot/rebind;
//   * a transient system level — the fade to 0 that AppleBacklightDisplay uses
//     to put the panel to sleep, blank/DPMS, and the level a powered-down
//     connection is left at.
//
// They must not share one variable. The old PhxAMDFB code kept a single
// fBlSaved and captured it by reading the PWM at power-off, so:
//
//   * a transient brightness-0 arriving while the panel was dark overwrote the
//     saved level and the wake restored black;
//   * the saved level was the PWM-quantised value (the 1 % floor reads back as
//     10), not what the user asked for;
//   * an unreadable PWM at power-off aborted the transition entirely.
//
// This header is deliberately free of IOKit, libc and any hardware access so
// the exact production state machine compiles verbatim into host ASan/UBSan
// tests. Callers feed it events and perform the returned Request against their
// own hardware:
//
//   * Action::kWrite     -> program `level` into the panel's PWM;
//   * Action::kWriteZero -> blank the panel (transient dark/sleep level);
//   * Action::kNone      -> nothing to do (state was stored or is unchanged).
//
// Invariants (pinned by tests/test_phx_backlight_power.cpp):
//
//   1. userBrightness survives every transient. Only a non-zero user request
//      changes it. A zero is always the system's transient dim/blank level and
//      is never adopted as the persistent target.
//   2. Power-off leaves userBrightness untouched; power-on restores it exactly.
//      Nothing is captured from the hardware on the way down.
//   3. A mode-set / controller rebind re-programs userBrightness even when the
//      power state did not change.
//   4. A brightness request while the panel is powered off is remembered, not
//      written, so it cannot light the panel during sleep.
//   5. Initial hardware adoption clamps into [minLevel, maxLevel] and falls
//      back to a safe, non-zero default when the PWM reads 0 or cannot be read.
#pragma once

#include <stdint.h>

namespace phx {
namespace backlight {

// Matches PhxAMDFB's kBlMax: the parameter/PWM logical full-scale value.
inline constexpr uint32_t kDefaultMaxLevel = 1024;
// A user target is never 0. 0 is reserved for the transient/blank level.
inline constexpr uint32_t kDefaultMinLevel = 1;
// Safe non-zero adoption fallback (50 % of full scale).
inline constexpr uint32_t kDefaultLevel = kDefaultMaxLevel / 2;

// 16.16 fixed-point PWM duty fraction constants (0x10000 = 100 % duty).
inline constexpr uint32_t kDutyFracFull = 0x10000u;
// Anti-flicker minimum PWM duty floor for non-zero brightness levels:
// default 1.0 % (655 / 65536), clamped safely within [0.5 %, 5.0 %].
inline constexpr uint32_t kDefaultMinDutyFrac = kDutyFracFull / 100u;   // 655 (1.0 %)
inline constexpr uint32_t kMinAllowedDutyFrac = kDutyFracFull / 200u;   // 327 (0.5 %)
inline constexpr uint32_t kMaxAllowedDutyFrac = kDutyFracFull / 20u;    // 3276 (5.0 %)

// Backlight brightness-to-PWM mapping mode (runtime knob: debug.phxfb_bl_gamma).
enum class CurveMode : uint8_t {
    kLinear = 0,   // Legacy linear PWM duty (rollback / comparison)
    kGamma22 = 1,  // Perceptual Gamma-2.2 curve with anti-flicker floor (default)
};

// Precomputed 33-entry piece-wise linear LUT for round(65536 * (i / 32)^2.2), i in [0..32].
// Pure integer, zero FPU/SSE instructions; max interpolation error vs true u^2.2 is 0.033 %.
inline constexpr uint32_t kGamma22Lut[33] = {
    0u,     32u,    147u,   359u,   676u,   1104u,  1648u,  2314u,
    3104u,  4022u,  5072u,  6255u,  7574u,  9033u,  10632u, 12375u,
    14263u, 16298u, 18482u, 20817u, 23303u, 25944u, 28740u, 31692u,
    34803u, 38073u, 41504u, 45097u, 48854u, 52775u, 56861u, 61115u,
    65536u,
};

inline uint32_t sanitizeMinDutyFrac(uint32_t minDutyFrac) {
    if (minDutyFrac < kMinAllowedDutyFrac) return kMinAllowedDutyFrac;
    if (minDutyFrac > kMaxAllowedDutyFrac) return kMaxAllowedDutyFrac;
    return minDutyFrac;
}

// Forward perceptual mapping: logical level in [0..maxLevel] -> 16.16 PWM duty fraction [0..0x10000].
// Guaranteed invariants (pure 64-bit integer math, zero FPU):
//   * level == 0         -> 0 (strictly dark / sleep blank preserved)
//   * level >= maxLevel  -> 0x10000 (exact full scale)
//   * level >= 1         -> >= sanitizeMinDutyFrac(minDutyFrac) (anti-flicker floor)
//   * monotonically non-decreasing across all level in [0..maxLevel]
inline uint32_t levelToDutyFrac(uint32_t level, uint32_t maxLevel = kDefaultMaxLevel,
                                CurveMode curve = CurveMode::kGamma22,
                                uint32_t minDutyFrac = kDefaultMinDutyFrac) {
    if (level == 0u) return 0u;
    if (maxLevel == 0u) maxLevel = kDefaultMaxLevel;
    if (level >= maxLevel) return kDutyFracFull;
    const uint32_t floorFrac = sanitizeMinDutyFrac(minDutyFrac);
    if (curve == CurveMode::kLinear) {
        uint64_t frac = (static_cast<uint64_t>(level) * kDutyFracFull) / maxLevel;
        if (frac < floorFrac) frac = floorFrac;
        if (frac > kDutyFracFull) frac = kDutyFracFull;
        return static_cast<uint32_t>(frac);
    }
    // Normalize level onto [0..1024] domain (exact pass-through for standard maxLevel == 1024).
    const uint64_t scaled = (static_cast<uint64_t>(level) * 1024ull + (maxLevel / 2u)) / maxLevel;
    const uint32_t u = scaled >= 1024ull ? 1024u : static_cast<uint32_t>(scaled);
    const uint32_t idx = u >> 5;   // 0..32
    const uint32_t rem = u & 31u;  // 0..31
    const uint32_t curveVal = (idx >= 32u)
        ? kGamma22Lut[32]
        : (kGamma22Lut[idx] + (((kGamma22Lut[idx + 1] - kGamma22Lut[idx]) * rem + 16u) >> 5));
    const uint32_t span = kDutyFracFull - floorFrac;
    uint32_t frac = floorFrac +
        static_cast<uint32_t>((static_cast<uint64_t>(span) * curveVal + 0x8000ull) >> 16);
    if (frac < floorFrac) frac = floorFrac;
    if (frac > kDutyFracFull) frac = kDutyFracFull;
    return frac;
}

// Exact inverse mapping (for boot PWM adoption): 16.16 PWM duty fraction -> logical level [0..maxLevel].
// Uses O(log maxLevel) binary search over levelToDutyFrac() with zero FPU instructions.
inline uint32_t dutyFracToLevel(uint32_t frac, uint32_t maxLevel = kDefaultMaxLevel,
                                CurveMode curve = CurveMode::kGamma22,
                                uint32_t minDutyFrac = kDefaultMinDutyFrac) {
    if (frac == 0u) return 0u;
    if (maxLevel == 0u) maxLevel = kDefaultMaxLevel;
    if (frac >= kDutyFracFull) return maxLevel;
    const uint32_t floorFrac = sanitizeMinDutyFrac(minDutyFrac);
    if (frac <= floorFrac) return 1u;
    if (curve == CurveMode::kLinear) {
        uint64_t lvl = (static_cast<uint64_t>(frac) * maxLevel + (kDutyFracFull / 2u)) / kDutyFracFull;
        if (lvl < 1ull) lvl = 1ull;
        if (lvl > maxLevel) lvl = maxLevel;
        return static_cast<uint32_t>(lvl);
    }
    uint32_t lo = 1u;
    uint32_t hi = maxLevel;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        if (levelToDutyFrac(mid, maxLevel, curve, floorFrac) < frac)
            lo = mid + 1u;
        else
            hi = mid;
    }
    if (lo > 1u) {
        const uint32_t fLo = levelToDutyFrac(lo, maxLevel, curve, floorFrac);
        const uint32_t fPrev = levelToDutyFrac(lo - 1u, maxLevel, curve, floorFrac);
        const uint32_t dLo = fLo >= frac ? (fLo - frac) : (frac - fLo);
        const uint32_t dPrev = frac >= fPrev ? (frac - fPrev) : (fPrev - frac);
        if (dPrev < dLo) return lo - 1u;
    }
    return lo;
}

enum class Action : uint8_t {
    kNone = 0,
    kWrite,        // program Request::level
    kWriteZero,    // blank the panel (transient level)
};

struct Request {
    Action action = Action::kNone;
    uint32_t level = 0;

    bool any() const { return action != Action::kNone; }
};

// A stable copy for IORegistry publication. Copy this under the caller's lock,
// then format/publish it after the lock is dropped: setProperty() may allocate.
struct Diag {
    uint32_t userBrightness = kDefaultLevel;
    uint32_t activeBrightness = 0;
    uint32_t minLevel = kDefaultMinLevel;
    uint32_t maxLevel = kDefaultMaxLevel;
    bool powered = true;
    bool dimmed = false;
    bool initialized = false;
    uint32_t restoreCount = 0;       // power-on + mode-set/rebind restores
    uint32_t suppressedZeroCount = 0;  // zero requests that did NOT overwrite user
    uint32_t adoptionCount = 0;        // initial hardware adoptions performed
    uint32_t fallbackAdoptionCount = 0;  // adoptions that used the safe default
    CurveMode curveMode = CurveMode::kGamma22;
    uint32_t minDutyFrac = kDefaultMinDutyFrac;
};

class PowerState {
public:
    PowerState() { init(kDefaultMinLevel, kDefaultMaxLevel, kDefaultLevel); }
    PowerState(uint32_t minLevel, uint32_t maxLevel, uint32_t defaultLevel) {
        init(minLevel, maxLevel, defaultLevel);
    }

    // Probe/attach: adopt what the hardware is showing. An unreadable PWM or a
    // reading of 0 (the panel was left blank) adopts the safe non-zero default
    // instead of propagating black to the user target.
    Request adopt(uint32_t hwLevel, bool readable) {
        initialized_ = true;
        ++adoptionCount_;
        Request r;
        uint32_t adopted = defaultLevel_;
        if (!readable || hwLevel == 0) {
            ++fallbackAdoptionCount_;
        } else {
            adopted = clampLevel(hwLevel);
        }
        userBrightness_ = adopted;
        activeBrightness_ = readable ? adopted : 0;
        dimmed_ = activeBrightness_ == 0;
        // A live, readable panel whose PWM differs from the adopted level (it
        // probed dark, or the reading was clamped) is programmed to match so
        // the user target and the panel agree from the first transition.
        if (readable && powered_ && adopted != hwLevel) {
            r.action = Action::kWrite;
            r.level = adopted;
        }
        return r;
    }

    // A brightness parameter from the display stack.
    //
    // Non-zero: a deliberate user target. It updates userBrightness immediately
    //   and is written when the panel is powered (otherwise it waits for wake).
    // Zero: the system's transient dim/blank value (AppleBacklightDisplay puts
    //   the panel to sleep with brightness 0). It dims the panel but NEVER
    //   overwrites the saved user target.
    Request userSet(uint32_t level) {
        initialized_ = true;
        Request r;
        if (level == 0) {
            ++suppressedZeroCount_;
            activeBrightness_ = 0;
            dimmed_ = true;
            if (powered_) {
                r.action = Action::kWriteZero;
                r.level = 0;
            }
            return r;
        }
        const uint32_t target = clampLevel(level);
        userBrightness_ = target;
        if (powered_) {
            activeBrightness_ = target;
            dimmed_ = false;
            r.action = Action::kWrite;
            r.level = target;
        }
        // While powered off the target is remembered only: the panel stays dark
        // and the next power-on restores it. activeBrightness_ remains 0.
        return r;
    }

    // Display/connection power, DPMS, system sleep. Idempotent.
    Request power(bool on) {
        Request r;
        if (on == powered_) return r;   // repeated on/off must not re-save or re-write
        powered_ = on;
        if (!on) {
            // Keep userBrightness_ exactly as the user left it. Do not capture
            // the PWM: that value is quantised and may already be a dim step.
            activeBrightness_ = 0;
            dimmed_ = true;
            r.action = Action::kWriteZero;
            r.level = 0;
            return r;
        }
        activeBrightness_ = userBrightness_;
        dimmed_ = false;
        ++restoreCount_;
        r.action = Action::kWrite;
        r.level = userBrightness_;
        return r;
    }

    // Controller enable, mode-set and display/parameter rebind: re-program the
    // saved user target even though the power state did not change. While the
    // panel is off the request is deferred to the next power-on.
    Request restore() {
        Request r;
        ++restoreCount_;
        if (!powered_) return r;
        activeBrightness_ = userBrightness_;
        dimmed_ = false;
        r.action = Action::kWrite;
        r.level = userBrightness_;
        return r;
    }

    uint32_t userBrightness() const { return userBrightness_; }
    uint32_t activeBrightness() const { return activeBrightness_; }
    bool powered() const { return powered_; }
    bool dimmed() const { return dimmed_; }
    bool initialized() const { return initialized_; }

    Diag snapshot() const {
        Diag d;
        d.userBrightness = userBrightness_;
        d.activeBrightness = activeBrightness_;
        d.minLevel = minLevel_;
        d.maxLevel = maxLevel_;
        d.powered = powered_;
        d.dimmed = dimmed_;
        d.initialized = initialized_;
        d.restoreCount = restoreCount_;
        d.suppressedZeroCount = suppressedZeroCount_;
        d.adoptionCount = adoptionCount_;
        d.fallbackAdoptionCount = fallbackAdoptionCount_;
        return d;
    }

private:
    uint32_t clampLevel(uint32_t level) const {
        if (level > maxLevel_) return maxLevel_;
        if (level < minLevel_) return minLevel_;
        return level;
    }

    void init(uint32_t minLevel, uint32_t maxLevel, uint32_t defaultLevel) {
        maxLevel_ = maxLevel < 1 ? 1 : maxLevel;
        minLevel_ = minLevel < 1 ? 1 : minLevel;
        if (minLevel_ > maxLevel_) minLevel_ = maxLevel_;
        defaultLevel_ = clampLevel(defaultLevel);
        userBrightness_ = defaultLevel_;
        activeBrightness_ = defaultLevel_;
        powered_ = true;
        dimmed_ = false;
    }

    uint32_t minLevel_ = kDefaultMinLevel;
    uint32_t maxLevel_ = kDefaultMaxLevel;
    uint32_t defaultLevel_ = kDefaultLevel;
    uint32_t userBrightness_ = kDefaultLevel;
    uint32_t activeBrightness_ = kDefaultLevel;
    bool powered_ = true;
    bool dimmed_ = false;
    bool initialized_ = false;
    uint32_t restoreCount_ = 0;
    uint32_t suppressedZeroCount_ = 0;
    uint32_t adoptionCount_ = 0;
    uint32_t fallbackAdoptionCount_ = 0;
};

// ---- diagnostic formatting -------------------------------------------------
//
// Self-contained (no snprintf, no libc) so the header compiles both in the
// kext's -nostdinc translation unit and in the host tests. Callers pass their
// own buffer and length. Always NUL-terminates when cap > 0; returns the number
// of bytes written (excluding the terminator), truncated to cap - 1.

inline unsigned diagAppendStr(char *out, unsigned cap, unsigned pos, const char *s) {
    if (!out || cap == 0) return 0;
    while (*s && pos + 1 < cap) out[pos++] = *s++;
    out[pos] = '\0';
    return pos;
}

inline unsigned diagAppendUint(char *out, unsigned cap, unsigned pos, uint32_t v) {
    if (!out || cap == 0) return 0;
    char tmp[10];
    unsigned n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (v % 10u));
        v /= 10u;
    } while (v && n < sizeof tmp);
    while (n && pos + 1 < cap) out[pos++] = tmp[--n];
    out[pos] = '\0';
    return pos;
}

// The read-only PhxFBBacklightDiag payload. Field names are kept stable for
// Stage 2 live acceptance scripts.
inline unsigned formatDiag(const Diag &d, char *out, unsigned cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    unsigned p = 0;
    p = diagAppendStr(out, cap, p, "user=");
    p = diagAppendUint(out, cap, p, d.userBrightness);
    p = diagAppendStr(out, cap, p, " active=");
    p = diagAppendUint(out, cap, p, d.activeBrightness);
    p = diagAppendStr(out, cap, p, " pwr=");
    p = diagAppendUint(out, cap, p, d.powered ? 1u : 0u);
    p = diagAppendStr(out, cap, p, " dim=");
    p = diagAppendUint(out, cap, p, d.dimmed ? 1u : 0u);
    p = diagAppendStr(out, cap, p, " restores=");
    p = diagAppendUint(out, cap, p, d.restoreCount);
    p = diagAppendStr(out, cap, p, " supzero=");
    p = diagAppendUint(out, cap, p, d.suppressedZeroCount);
    p = diagAppendStr(out, cap, p, " adopt=");
    p = diagAppendUint(out, cap, p, d.adoptionCount);
    p = diagAppendStr(out, cap, p, " fb=");
    p = diagAppendUint(out, cap, p, d.fallbackAdoptionCount);
    p = diagAppendStr(out, cap, p, " range=");
    p = diagAppendUint(out, cap, p, d.minLevel);
    p = diagAppendStr(out, cap, p, "-");
    p = diagAppendUint(out, cap, p, d.maxLevel);
    p = diagAppendStr(out, cap, p, " init=");
    p = diagAppendUint(out, cap, p, d.initialized ? 1u : 0u);
    p = diagAppendStr(out, cap, p, " curve=");
    p = diagAppendUint(out, cap, p, static_cast<uint32_t>(d.curveMode));
    p = diagAppendStr(out, cap, p, " floor=");
    p = diagAppendUint(out, cap, p, d.minDutyFrac);
    return p;
}

} // namespace backlight
} // namespace phx
