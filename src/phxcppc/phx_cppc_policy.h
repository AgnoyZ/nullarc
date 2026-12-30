// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <stdint.h>
#ifndef KERNEL
#include <string>
#endif

namespace phx {

enum class DytcMode : uint8_t { Keep = 0, Duap = 1, Dupf = 2, Dubt = 3 };
enum class PowerSource : uint8_t { Unknown, AC, Battery };

struct RescueOptions {
    bool phxOff = false;
    bool pmOff = false;
    bool selfStartOff = false;
    bool pmfOff = false;
    DytcMode dytc = DytcMode::Keep;
    bool dytcRequested = false;

    static RescueOptions parse(const char *args);
#ifndef KERNEL
    static RescueOptions parse(const std::string &args) { return parse(args.c_str()); }
#endif
};

struct PolicyConfig {
    bool cppcEnable = true;
    bool boost = true;
    int epp = 128;
    int minPerformance = -2;
    int maxPerformance = 160;
    bool pmfObservational = true;
    DytcMode defaultDytc = DytcMode::Dupf;
    uint64_t transitionDebounceMs = 500;
};

struct PolicyAction {
    bool applyCppc = false;
    bool applyBoost = false;
    bool applyPmf = false;
    bool applyDytc = false;
    bool powerTransition = false;
    PowerSource source = PowerSource::Unknown;
    DytcMode dytc = DytcMode::Keep;
    int epp = 128;
    int minPerformance = -2;
    int maxPerformance = -2;
};

// Map the policy enum to the strict PMF reassert whitelist. Keep is a no-op.
constexpr int dytcReassertCode(DytcMode mode) {
    switch (mode) {
    case DytcMode::Keep: return 0;
    case DytcMode::Duap: return 1;
    case DytcMode::Dupf: return 2;
    case DytcMode::Dubt: return 3;
    }
    return 0;
}

class Policy {
public:
    explicit Policy(const RescueOptions &options = RescueOptions(), const PolicyConfig &config = PolicyConfig(),
                    bool dytcSupported = false);

    const RescueOptions &options() const { return options_; }
    const PolicyConfig &config() const { return config_; }
    bool asleep() const { return asleep_; }
    PowerSource source() const { return source_; }

    // The first call applies safe defaults. Subsequent calls are idempotent.
    PolicyAction boot(uint64_t nowMs);
    PolicyAction update(uint64_t nowMs, PowerSource source);
    PolicyAction sleep(uint64_t nowMs);
    PolicyAction wake(uint64_t nowMs);

private:
    PolicyAction baseAction() const;
    RescueOptions options_;
    PolicyConfig config_;
    PowerSource source_ = PowerSource::Unknown;
    PowerSource pendingSource_ = PowerSource::Unknown;
    uint64_t pendingSinceMs_ = 0;
    bool pendingTransition_ = false;
    bool booted_ = false;
    bool asleep_ = false;
    bool dytcSupported_ = false;
};

} // namespace phx
