// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

namespace phx { namespace pm {

struct PolicyArgs {
    bool bringupOff;
    bool pmOff;
    bool cgOff;
    bool modePresent;
    bool gfxMinPresent;
    bool invalid;
    int mode;
    int gfxMin;
};

struct PolicyConfig {
    bool enabled;
    int cg;
    int mode;
    int gfxMin;
};

struct PolicySnapshot {
    bool enabled;
    bool ready;
    bool applied;
    bool failed;
    uint32_t writes;
    PolicyConfig config;
};

class SmuPmPolicy {
public:
    static PolicyArgs parseArgs(const char *args);
    static PolicyConfig resolve(const PolicyArgs &args);
    void initialize(const PolicyConfig &config);
    bool begin(bool smuReady);
    void cancelAttempt();
    void complete(bool success);
    PolicySnapshot snapshot() const;
private:
    PolicySnapshot state_{};
};

}} // namespace phx::pm
