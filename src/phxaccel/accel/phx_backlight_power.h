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
    return p;
}

} // namespace backlight
} // namespace phx
