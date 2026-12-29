// SPDX-License-Identifier: MIT
#include "phx_pm_policy.h"
#include <cassert>

int main() {
    using namespace phx::pm;
    PolicyConfig c = SmuPmPolicy::resolve(SmuPmPolicy::parseArgs(""));
    assert(c.enabled && c.cg == 1 && c.mode == 1 && c.gfxMin == 0);
    SmuPmPolicy policy;
    policy.initialize(c);
    assert(!policy.begin(false));
    assert(policy.begin(true));
    policy.complete(true);
    assert(!policy.begin(true));
    assert(policy.snapshot().writes == 1);

    c = SmuPmPolicy::resolve(SmuPmPolicy::parseArgs("-phxpm_cg_off -phxpm_mode=2 -phxpm_gfx_min=900"));
    assert(c.enabled && c.cg == 0 && c.mode == 2 && c.gfxMin == 900);
    const char *suppressedArgs[] = {"-phxoff", "-phxbringupoff", "-phxpm_off", "-phxpm_mode=3", "-phxpm_gfx_min=4001"};
    for (const char *arg : suppressedArgs) {
        const PolicyConfig suppressed = SmuPmPolicy::resolve(SmuPmPolicy::parseArgs(arg));
        assert(!suppressed.enabled);
        policy.initialize(suppressed);
        assert(!policy.begin(true));
        assert(policy.snapshot().writes == 0);
    }
    policy.initialize(c);
    assert(policy.begin(true));
    policy.complete(false);
    assert(policy.snapshot().failed && !policy.snapshot().enabled);
    assert(!policy.begin(true));
}
