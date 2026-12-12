#pragma once

namespace screen_latency {

struct NativeInputIdentity final {
    int deviceId;
    bool fromSystem;
    bool fixtureAssociated;
};

inline NativeInputIdentity applySoftwareSmokeIdentityOverride(
    NativeInputIdentity identity, bool requested) noexcept {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (requested) {
        if (identity.deviceId <= 0) identity.deviceId = 1;
        identity.fromSystem = true;
        identity.fixtureAssociated = true;
    }
#else
    (void)requested;
#endif
    return identity;
}

}  // namespace screen_latency
