// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "phx_cppc_policy.h"

#include <stddef.h>


namespace {

bool isSpace(unsigned char value) {
    return value == ' ' || (value >= '\t' && value <= '\r');
}

bool tokenEquals(const char *token, size_t length, const char *value) {
    size_t index = 0;
    while (value[index] != '\0' && index < length && token[index] == value[index])
        ++index;
    return index == length && value[index] == '\0';
}

bool tokenStartsWith(const char *token, const char *prefix, size_t length) {
    for (size_t index = 0; index < length; ++index) {
        if (token[index] != prefix[index])
            return false;
    }
    return true;
}

} // namespace

namespace phx {
RescueOptions RescueOptions::parse(const char *args) {
    RescueOptions result;
    if (args == nullptr)
        return result;

    const char *cursor = args;
    while (*cursor != '\0') {
        while (isSpace(static_cast<unsigned char>(*cursor)))
            ++cursor;
        const char *start = cursor;
        while (*cursor != '\0' && !isSpace(static_cast<unsigned char>(*cursor)))
            ++cursor;
        const size_t length = static_cast<size_t>(cursor - start);
        if (tokenEquals(start, length, "-phxoff")) {
            result.phxOff = true;
            continue;
        }
        if (tokenEquals(start, length, "-phxpm_off")) {
            result.pmOff = true;
            continue;
        }
        if (tokenEquals(start, length, "-phxselfstart_off")) {
            result.selfStartOff = true;
            continue;
        }
        if (tokenEquals(start, length, "-phxpmf_off")) {
            result.pmfOff = true;
            continue;
        }
        constexpr char prefix[] = "-phxdytc=";
        constexpr size_t prefixLength = sizeof(prefix) - 1;
        if (length > prefixLength && tokenStartsWith(start, prefix, prefixLength)) {
            const char *value = start + prefixLength;
            const size_t valueLength = length - prefixLength;
            result.dytcRequested = true;
            if (tokenEquals(value, valueLength, "duap"))
                result.dytc = DytcMode::Duap;
            else if (tokenEquals(value, valueLength, "dupf"))
                result.dytc = DytcMode::Dupf;
            else if (tokenEquals(value, valueLength, "dubt"))
                result.dytc = DytcMode::Dubt;
            else if (tokenEquals(value, valueLength, "keep"))
                result.dytc = DytcMode::Keep;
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
    (void)dytcSupported_;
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
    if (booted_)
        return PolicyAction{};
    booted_ = true;
    if (options_.phxOff || options_.pmOff || options_.selfStartOff)
        return PolicyAction{};
    PolicyAction action = baseAction();
    action.applyCppc = config_.cppcEnable;
    action.applyBoost = config_.boost;
    if (options_.pmfOff)
        action.dytc = DytcMode::Keep;
    else if (options_.dytcRequested)
        action.dytc = options_.dytc;
    else
        action.dytc = config_.defaultDytc;
    action.applyDytc = action.dytc != DytcMode::Keep;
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
