#include "phx_m2_boot_policy.h"

#include <string.h>

namespace phx::fb {
namespace {
bool hasArg(const char *args, const char *flag) {
    if (!args || !flag) return false;
    const size_t length = strlen(flag);
    const size_t argsLength = strlen(args);
    for (size_t offset = 0; offset + length <= argsLength; ++offset) {
        const char *at = args + offset;
        size_t i = 0;
        while (i < length && at[i] == flag[i]) ++i;
        if (i == length && (offset == 0 || at[-1] == ' ') &&
            (offset + length == argsLength || at[length] == ' ')) return true;
    }
    return false;
}
}

M2BootPolicy resolveM2BootPolicy(const char *bootArgs) {
    if (hasArg(bootArgs, "-phxoff") || hasArg(bootArgs, "-phxfboff") || hasArg(bootArgs, "-phxfb_m1"))
        return {false, false, M2BootMode::M1Rescue};
    if (hasArg(bootArgs, "-phxfb_nvram_arm")) return {true, true, M2BootMode::LegacyNvramArm};
    return {true, false, M2BootMode::M2Default};
}

} // namespace phx::fb
