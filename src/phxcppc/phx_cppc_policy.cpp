// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "phx_cppc_policy.h"

#include <ctype.h>
#include <string.h>

namespace phx {
namespace {

bool tokenEquals(const char *token, size_t length, const char *value) {
    return std::strlen(value) == length && std::strncmp(token, value, length) == 0;
}

} // namespace

RescueOptions RescueOptions::parse(const char *args) {
    RescueOptions result;
    if (args == nullptr)
        return result;

    const char *cursor = args;
    while (*cursor != '\0') {
        while (std::isspace(static_cast<unsigned char>(*cursor)) != 0)
            ++cursor;
        const char *start = cursor;
        while (*cursor != '\0' && std::isspace(static_cast<unsigned char>(*cursor)) == 0)
            ++cursor;
        const size_t length = static_cast<size_t>(cursor - start);
        if (tokenEquals(start, length, "-phxoff")) {
            result.phxOff = true;
            continue;
        }
        if (tokenEquals(start, length, "-phxpmf_off")) {
            result.pmfOff = true;
            continue;
        }
        constexpr char prefix[] = "-phxdytc=";
        constexpr size_t prefixLength = sizeof(prefix) - 1;
        if (length > prefixLength && std::strncmp(start, prefix, prefixLength) == 0) {
            const char *value = start + prefixLength;
            const size_t valueLength = length - prefixLength;
            result.dytcRequested = true;
            if (tokenEquals(value, valueLength, "duap"))
                result.dytc = DytcMode::Duap;
            else if (tokenEquals(value, valueLength, "dupf"))
                result.dytc = DytcMode::Dupf;
            else if (tokenEquals(value, valueLength, "dubt"))
                result.dytc = DytcMode::Dubt;
            else {
                result.dytc = DytcMode::Keep;
                result.dytcRequested = false;
            }
        }
    }
    return result;
}

Policy::Policy(const RescueOptions &options, const PolicyConfig &config, bool dytcSupported)
    : options_(options), config_(config), dytcSupported_(dytcSupported) {
    if (dytcSupported_ && !options_.dytcRequested) {
        options_.dytc = DytcMode::Dupf;
        options_.dytcRequested = true;
    }
}

PolicyAction Policy::baseAction() const {
    PolicyAction action;
    action.source = source_;
    action.dytc = options_.dytc;
    action.epp = config_.epp;
    action.minPerformance = config_.minPerformance;
    action.maxPerformance = config_.maxPerformance;
    return action;
}

PolicyAction Policy::boot(uint64_t) {
    PolicyAction action = baseAction();
    if (booted_)
        return action;
    booted_ = true;
    if (options_.phxOff)
        return action;
    action.applyCppc = config_.cppcEnable;
    action.applyBoost = config_.boost;
    action.applyDytc = options_.dytcRequested;
    action.applyPmf = false;
    return action;
}

PolicyAction Policy::update(uint64_t nowMs, PowerSource source) {
    PolicyAction action = baseAction();
    if (options_.phxOff || asleep_)
        return action;

    // A source transition is committed only after the debounce interval.
    if (source != PowerSource::Unknown && source != source_) {
        if (!pendingTransition_ || pendingSource_ != source) {
            pendingTransition_ = true;
            pendingSource_ = source;
            pendingSinceMs_ = nowMs;
        } else if (nowMs - pendingSinceMs_ >= config_.transitionDebounceMs) {
            source_ = pendingSource_;
            pendingTransition_ = false;
            action = baseAction();
            action.powerTransition = true;
            action.applyCppc = config_.cppcEnable;
            action.applyBoost = config_.boost;
            action.applyDytc = options_.dytcRequested;
        }
    } else if (source == source_) {
        pendingTransition_ = false;
    }

    (void)nowMs;
    return action;
}

PolicyAction Policy::sleep(uint64_t) {
    asleep_ = true;
    pendingTransition_ = false;
    return baseAction();
}

PolicyAction Policy::wake(uint64_t) {
    asleep_ = false;
    pendingTransition_ = false;
    return baseAction();
}

} // namespace phx
