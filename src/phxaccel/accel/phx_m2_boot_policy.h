#pragma once

namespace phx::fb {

enum class M2BootMode { M2Default, M1Rescue, LegacyNvramArm };
struct M2BootPolicy {
    bool startFramebuffer;
    bool consumeNvramArming;
    M2BootMode mode;
};

M2BootPolicy resolveM2BootPolicy(const char *bootArgs);

} // namespace phx::fb
