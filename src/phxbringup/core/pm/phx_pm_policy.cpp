// SPDX-License-Identifier: MIT
#include "phx_pm_policy.h"
#include <stddef.h>

namespace phx { namespace pm {
namespace {
bool equal(const char *a, size_t n, const char *b) {
    size_t i = 0;
    while (b[i]) { if (i >= n || a[i] != b[i]) return false; ++i; }
    return i == n;
}
bool prefix(const char *a, size_t n, const char *b, size_t prefixLength) {
    if (n < prefixLength) return false;
    for (size_t i = 0; i < prefixLength; ++i) if (a[i] != b[i]) return false;
    return true;
}
bool number(const char *p, size_t length, int maximum, int *out) {
    if (!p || length == 0 || !out) return false;
    int n = 0;
    for (size_t i = 0; i < length; ++i) {
        if (p[i] < '0' || p[i] > '9') return false;
        const int digit = p[i] - '0';
        if (digit > maximum) return false;
        if (n > (maximum - digit) / 10) return false;
        n = n * 10 + digit;
    }
    *out = n;
    return true;
}
}

PolicyArgs SmuPmPolicy::parseArgs(const char *args) {
    PolicyArgs out{};
    if (!args) return out;
    while (*args) {
        while (*args == ' ') ++args;
        const char *token = args;
        while (*args && *args != ' ') ++args;
        const size_t length = static_cast<size_t>(args - token);
        if (length == 0) continue;
        if (equal(token, length, "-phxoff") || equal(token, length, "-phxbringupoff")) out.bringupOff = true;
        else if (equal(token, length, "-phxpm_off")) out.pmOff = true;
        else if (equal(token, length, "-phxpm_cg_off")) out.cgOff = true;
        else if (prefix(token, length, "-phxpm_mode=", 12)) {
            out.modePresent = true;
            int n = 0;
            if (!number(token + 12, length - 12, 2, &n)) out.invalid = true; else out.mode = n;
        } else if (prefix(token, length, "-phxpm_gfx_min=", 15)) {
            out.gfxMinPresent = true;
            int n = 0;
            if (!number(token + 15, length - 15, 4000, &n)) out.invalid = true; else out.gfxMin = n;
        }
    }
    return out;
}

PolicyConfig SmuPmPolicy::resolve(const PolicyArgs &args) {
    PolicyConfig c{};
    c.enabled = !args.bringupOff && !args.pmOff && !args.invalid;
    c.cg = args.cgOff ? 0 : 1;
    c.mode = args.modePresent ? args.mode : 1;
    c.gfxMin = args.gfxMinPresent ? args.gfxMin : 0;
    return c;
}

void SmuPmPolicy::initialize(const PolicyConfig &config) {
    state_ = {};
    state_.enabled = config.enabled;
    state_.config = config;
}

bool SmuPmPolicy::begin(bool smuReady) {
    if (!state_.enabled || state_.failed || state_.applied || !smuReady) return false;
    state_.ready = true;
    return true;
}

void SmuPmPolicy::complete(bool success) {
    if (!state_.ready || state_.failed || state_.applied) return;
    state_.ready = false;
    if (!success) { state_.enabled = false; state_.failed = true; return; }
    state_.applied = true;
    ++state_.writes;
}

void SmuPmPolicy::cancelAttempt() {
    if (!state_.failed && !state_.applied) state_.ready = false;
}

PolicySnapshot SmuPmPolicy::snapshot() const { return state_; }

}} // namespace phx::pm
